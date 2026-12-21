// SPDX-FileCopyrightText: 2026 ARMSX2 Contributors
// SPDX-License-Identifier: GPL-3.0+

// Conformance tests for the EE cached interpreter block path and its hoisted
// R5900 issue-model cycle accounting. Every test runs the same program through
// step-by-step intCpu.Step() (oracle) and through intEeExecuteCachedForTest()
// (cold build + warm reuse), requiring identical architectural state (DiffEe),
// identical cpuRegs.cycle, and identical CP0.Count.

#include "harness/MipsEncode.h"
#include "harness/RecompilerTestEnvironment.h"
#include "harness/StateSnapshot.h"
#include "harness/VuEncode.h"

#include "Cache.h"
#include "Config.h"
#include "Counters.h"
#include "EECycleRate.h"
#include "Hw.h"
#include "IopThread/IopThreadMode.h"
#include "Memory.h"
#include "R3000A.h"
#include "R5900.h"
#include "VMManager.h"
#include "VU.h"
#include "VUmicro.h"
#include "common/FPControl.h"
#include "ee_divtrace.h"
#include "no-jit-improvements.h"
#include "vtlb.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <sstream>
#include <vector>

extern s32 psxNextDeltaCounter;
extern u64 psxNextStartCounter;
extern s32 nextDeltaCounter;
extern u64 nextStartCounter;

namespace
{

using namespace recompiler_tests;
using namespace mips;
using namespace mips::ee;

constexpr u32 kProgPc = RecompilerTestEnvironment::kProgramPc;
constexpr u32 kScratch = RecompilerTestEnvironment::kScratchAddr;
constexpr u32 kParkingPc = RecompilerTestEnvironment::kParkingPc;
constexpr u32 kTlbVector = 0x80000000;
constexpr u32 kCommonVector = 0x80000180;
constexpr u32 kUnmapped = 0x40000000;

constexpr u32 kCp0Count = 9;
constexpr u32 kCp0Cause = 13;
constexpr u32 kCp0Epc = 14;
constexpr u32 kCp0Config = 16;

constexpr u32 kStatusCu0 = 1u << 28;
constexpr u32 kStatusCu1 = 1u << 29;
constexpr u32 kStatusCu2 = 1u << 30;
constexpr u32 kConfigBase = 0x440u;
constexpr u32 kConfigDie = 1u << 18;

s16 Off(u32 from, u32 to)
{
	return static_cast<s16>(static_cast<s32>(to) - static_cast<s32>(from) - 1);
}

constexpr u32 BC1FL(s16 off)
{
	return (0x11u << 26) | (0x08u << 21) | (0x02u << 16) | static_cast<u16>(off);
}

constexpr u32 BC1TL(s16 off)
{
	return (0x11u << 26) | (0x08u << 21) | (0x03u << 16) | static_cast<u16>(off);
}

constexpr u32 PREF(u32 hint, s16 off, u32 base)
{
	return IType(0x33u, base, hint, static_cast<u16>(off));
}

struct ScopedInterpCacheEnv
{
	bool enable_ee;
	bool enable_cache;
	bool wait_loop;
	s8 cycle_rate;
	R5900cpu* saved_cpu;
	FPControlRegister saved_fpcr;
	bool saved_divtrace;

	ScopedInterpCacheEnv()
		: enable_ee(EmuConfig.Cpu.Recompiler.EnableEE)
		, enable_cache(EmuConfig.Cpu.Recompiler.EnableEECache)
		, wait_loop(EmuConfig.Speedhacks.WaitLoop)
		, cycle_rate(EmuConfig.Speedhacks.EECycleRate)
		, saved_cpu(Cpu)
		, saved_fpcr(FPControlRegister::GetCurrent())
		, saved_divtrace(ee_divtrace::g_enabled.load(std::memory_order_relaxed))
	{
		EmuConfig.Cpu.Recompiler.EnableEE = false;
		EmuConfig.Cpu.Recompiler.EnableEECache = false;
		EmuConfig.Speedhacks.WaitLoop = false;
		EmuConfig.Speedhacks.EECycleRate = 0;
		EECycleRate::SyncToConfigured();
		Cpu = &intCpu;
		FPControlRegister::SetCurrent(EmuConfig.Cpu.FPUFPCR);
		ee_divtrace::g_enabled.store(false, std::memory_order_relaxed);
	}

	~ScopedInterpCacheEnv()
	{
		ee_divtrace::g_enabled.store(saved_divtrace, std::memory_order_relaxed);
		ee_divtrace::Reset();
		FPControlRegister::SetCurrent(saved_fpcr);
		Cpu = saved_cpu;
		EmuConfig.Speedhacks.EECycleRate = cycle_rate;
		EECycleRate::SyncToConfigured();
		EmuConfig.Speedhacks.WaitLoop = wait_loop;
		EmuConfig.Cpu.Recompiler.EnableEECache = enable_cache;
		EmuConfig.Cpu.Recompiler.EnableEE = enable_ee;
		nextStartCounter = 0;
		nextDeltaCounter = 0x7FFFFFFF;
		psxNextStartCounter = 0;
		psxNextDeltaCounter = 0x7FFFFFFF;
	}
};

class ScopedVectorHandler
{
public:
	ScopedVectorHandler(u32 vector_addr, const std::vector<u32>& words)
		: vector_addr_(vector_addr)
		, size_(words.size())
	{
		for (size_t i = 0; i < words.size(); ++i)
			memWrite32(vector_addr_ + static_cast<u32>(i * 4), words[i]);
	}

	~ScopedVectorHandler()
	{
		memWrite32(vector_addr_ + 0, JR(reg::ra));
		memWrite32(vector_addr_ + 4, NOP);
		for (size_t i = 2; i < size_; ++i)
			memWrite32(vector_addr_ + static_cast<u32>(i * 4), NOP);
	}

private:
	u32 vector_addr_;
	size_t size_;
};

// Probes whether the EE block cache gate is actually active (cannot silently
// pass by falling back to execI()).
bool IsBlockCacheActive(u32 probe_pc)
{
	return NoJITImprovements::IsCacheEnabledForTest() &&
		NoJITImprovements::LookupOrBuildEEBlock(probe_pc) != nullptr;
}

void LoadWords(u32 base_pc, const std::vector<u32>& words)
{
	for (size_t i = 0; i < words.size(); ++i)
		memWrite32(base_pc + static_cast<u32>(i * 4), words[i]);
}

struct RunResult
{
	EeSnapshot oracle;
	EeSnapshot cached_cold;
	EeSnapshot cached_warm;
	u64 oracle_steps = 0;
};

void ResetAndSeedBase(u32 entry_pc)
{
	std::memset(&cpuRegs, 0, sizeof(cpuRegs));
	std::memset(&fpuRegs, 0, sizeof(fpuRegs));
	fpuRegs.fprc[0] = 0x00002e30;
	cpuRegs.CP0.n.Status.val = kStatusCu0 | kStatusCu1 | kStatusCu2;
	cpuRegs.CP0.n.Config = kConfigBase | kConfigDie;
	cpuRegs.GPR.n.ra.UD[0] = static_cast<s64>(static_cast<s32>(kParkingPc));
	cpuRegs.pc = entry_pc;
	cpuRegs.branch = 0;
	psxRegs.pc = kParkingPc;
	nextStartCounter = 0;
	nextDeltaCounter = 0x7FFFFFFF;
	psxNextStartCounter = 0;
	psxNextDeltaCounter = 0x7FFFFFFF;
	eeFprSyncSlotFormat();
}

// At rate 0, because rates 2 and 3 keep up to 24 of the counter back and would hand it to the next pass.
void DrainBlockCycles()
{
	const s8 rate = EmuConfig.Speedhacks.EECycleRate;
	EmuConfig.Speedhacks.EECycleRate = 0;
	EECycleRate::SyncToConfigured();
	intUpdateCPUCycles();
	EmuConfig.Speedhacks.EECycleRate = rate;
	EECycleRate::SyncToConfigured();
}

void AssertSnapshotsEqual(const char* label, const EeSnapshot& got, const EeSnapshot& want)
{
	EXPECT_EQ(got.regs.pc, kParkingPc) << label << ": failed to park";
	const auto diffs = DiffEe(got, want);
	if (!diffs.empty())
	{
		std::ostringstream ss;
		ss << label << " architectural divergence (" << diffs.size() << "):\n";
		for (const auto& d : diffs)
			ss << "  " << d << "\n";
		ADD_FAILURE() << ss.str();
	}
	EXPECT_EQ(got.regs.cycle, want.regs.cycle) << label << ": cpuRegs.cycle mismatch";
	EXPECT_EQ(got.regs.CP0.n.Count, want.regs.CP0.n.Count) << label << ": CP0.Count mismatch";
}

RunResult RunAndCompare(u32 entry_pc,
	const std::vector<u32>& prog,
	const std::function<void()>& seed_fn = {},
	const std::function<void()>& per_pass_fn = {},
	const std::vector<MemWindow>& mem_windows = {},
	u32 max_iters = 8192)
{
	LoadWords(entry_pc, prog);
	intCpu.Reset();

	EXPECT_TRUE(IsBlockCacheActive(entry_pc))
		<< "EE block cache must be enabled under PCSX2_RECOMPILER_TESTS when ee_divtrace::g_enabled == false";

	ResetAndSeedBase(entry_pc);
	if (seed_fn)
		seed_fn();
	const EeSnapshot pre = EeSnapshot::Capture(mem_windows);

	RunResult res{};

	// 1. Step-by-step oracle pass (intCpu.Step).
	intCpu.Reset();
	DrainBlockCycles();
	pre.Restore();
	if (per_pass_fn)
		per_pass_fn();
	while (cpuRegs.pc != kParkingPc && res.oracle_steps < max_iters)
	{
		intCpu.Step();
		++res.oracle_steps;
	}
	EXPECT_EQ(cpuRegs.pc, kParkingPc) << "oracle failed to park";
	res.oracle = EeSnapshot::Capture(mem_windows);

	// 2. Cold cached interpreter pass (builds blocks).
	intCpu.Reset();
	DrainBlockCycles();
	pre.Restore();
	if (per_pass_fn)
		per_pass_fn();
	const u64 cold_iters = intEeExecuteCachedForTest(kParkingPc, max_iters);
	EXPECT_LT(cold_iters, max_iters) << "cold cached pass hit iteration cap";
	res.cached_cold = EeSnapshot::Capture(mem_windows);

	// 3. Warm cached interpreter pass (reuses populated block cache).
	DrainBlockCycles();
	pre.Restore();
	if (per_pass_fn)
		per_pass_fn();
	const u64 warm_iters = intEeExecuteCachedForTest(kParkingPc, max_iters);
	EXPECT_LT(warm_iters, max_iters) << "warm cached pass hit iteration cap";
	res.cached_warm = EeSnapshot::Capture(mem_windows);

	AssertSnapshotsEqual("cold cached vs oracle", res.cached_cold, res.oracle);
	AssertSnapshotsEqual("warm cached vs oracle", res.cached_warm, res.oracle);
	return res;
}

} // namespace

TEST(EeInterpBlockCache, StraightLineAndTakenBranchCycleExact)
{
	const ScopedInterpCacheEnv env;
	auto At = [](u32 idx) { return kProgPc + 4 * idx; };

	const std::vector<u32> prog = {
		MFC0(reg::t0, kCp0Count),                  // 0
		ADDIU(reg::s0, reg::zero, 4),              // 1: loop count
		LUI(reg::a0, kScratch >> 16),              // 2
		ADDIU(reg::t2, reg::zero, 17),             // 3
		ADDIU(reg::t3, reg::zero, 5),              // 4
		// Loop head (5): ALU + load + unfinished DIV tail before taken BNE.
		LW(reg::t4, 0, reg::a0),                   // 5
		ADDU(reg::t5, reg::t4, reg::t2),           // 6
		DIV(reg::t2, reg::t3),                     // 7: unfinished tail charged at branch exit
		ADDIU(reg::s0, reg::s0, -1),               // 8
		BNE(reg::s0, reg::zero, Off(9, 5)),        // 9: taken 3x, not-taken 1x
		ADDIU(reg::t2, reg::t2, 1),                // 10: delay slot
		// Taken BEQ + J + JAL + LW->JALR (+5) + JR.
		BEQ(reg::zero, reg::zero, Off(11, 14)),    // 11
		ADDIU(reg::t6, reg::zero, 11),             // 12
		ADDIU(reg::s7, reg::zero, 0x77),           // 13 (skipped)
		J(At(17)),                                 // 14
		ADDIU(reg::t6, reg::t6, 1),                // 15
		ADDIU(reg::s7, reg::zero, 0x77),           // 16 (skipped)
		JAL(At(20)),                               // 17
		ADDIU(reg::t6, reg::t6, 2),                // 18
		ADDIU(reg::s7, reg::zero, 0x77),           // 19 (skipped)
		LW(reg::t9, 4, reg::a0),                   // 20: load target for JALR (+5 penalty)
		JALR(reg::t8, reg::t9),                    // 21
		ADDIU(reg::t6, reg::t6, 3),                // 22
		ADDIU(reg::s7, reg::zero, 0x77),           // 23 (skipped)
		LUI(reg::t9, At(28) >> 16),                // 24 (JALR target)
		ORI(reg::t9, reg::t9, At(28) & 0xFFFF),    // 25
		JR(reg::t9),                               // 26: normal +2 JR
		NOP,                                       // 27
		MFC0(reg::t1, kCp0Count),                  // 28
		LUI(reg::ra, kParkingPc >> 16),            // 29
		JR(reg::ra),                               // 30
		NOP,                                       // 31
	};

	memWrite32(kScratch + 0, 0x1234);
	memWrite32(kScratch + 4, At(24));

	const RunResult res = RunAndCompare(kProgPc, prog);
	EXPECT_GT(res.cached_cold.regs.cycle, 0u);
	EXPECT_GT(res.cached_cold.regs.GPR.n.t1.UL[0] - res.cached_cold.regs.GPR.n.t0.UL[0], 0u);
}

TEST(EeInterpBlockCache, NotTakenAndLikelyBranchCycleExact)
{
	const ScopedInterpCacheEnv env;
	const u32 saved_vpu_stat = vuRegs[0].VI[REG_VPU_STAT].UL;

	const std::vector<u32> prog = {
		MFC0(reg::t0, kCp0Count),                  // 0
		ADDIU(reg::t2, reg::zero, 1),              // 1
		// Non-likely BEQ not-taken (normal offset).
		BEQ(reg::t2, reg::zero, Off(2, 6)),        // 2: not taken
		ADDIU(reg::t3, reg::t2, 5),                // 3: delay slot runs
		// Non-likely BEQ not-taken with self-fallthrough offset=+1 (Target == FallThrough).
		BEQ(reg::t2, reg::zero, 1),                // 4: not taken, +1 Exit::Taken cost
		ADDIU(reg::t4, reg::t3, 2),                // 5: delay slot runs
		// Taken BEQ targeting its own delay slot (offset=0): taken once when t5==0, then falls through.
		ADDIU(reg::t5, reg::zero, 0),              // 6
		BEQ(reg::t5, reg::zero, 0),                // 7: taken to 8, executes 8 as delay, then executes 8 again
		ADDIU(reg::t5, reg::t5, 1),                // 8: delay slot & branch target
		// BEQL not-taken (nullifies delay slot, +3) and BEQL taken.
		BEQL(reg::t2, reg::zero, Off(9, 12)),      // 9: not taken
		ADDIU(reg::s7, reg::zero, 0x77),           // 10: nullified
		BEQL(reg::t2, reg::t2, Off(11, 14)),       // 11: taken
		ADDIU(reg::t6, reg::zero, 10),             // 12: delay slot runs
		ADDIU(reg::s7, reg::zero, 0x77),           // 13: skipped
		// BNEL not-taken and BNEL taken.
		BNEL(reg::t2, reg::t2, Off(14, 17)),       // 14: not taken
		ADDIU(reg::s7, reg::zero, 0x77),           // 15: nullified
		BNEL(reg::t2, reg::zero, Off(16, 19)),     // 16: taken
		ADDIU(reg::t6, reg::t6, 20),               // 17: delay slot runs
		ADDIU(reg::s7, reg::zero, 0x77),           // 18: skipped
		// BC1T not-taken (FCR31 cond clear), then C.EQ.S sets cond, BC1T taken.
		BC1T(Off(19, 22)),                         // 19: not taken
		ADDIU(reg::t6, reg::t6, 1),                // 20
		C_EQ_S(0, 0),                              // 21: sets FPU cond
		BC1T(Off(22, 25)),                         // 22: taken
		ADDIU(reg::t6, reg::t6, 2),                // 23
		ADDIU(reg::s7, reg::zero, 0x77),           // 24: skipped
		// BC2F and BC2FL: behavior switches with VPU_STAT bit 8 across the two passes below.
		BC2F(Off(25, 28)),                         // 25
		ADDIU(reg::t6, reg::t6, 4),                // 26
		ADDIU(reg::t7, reg::zero, 1),              // 27: only when BC2F not taken
		BC2FL(Off(28, 31)),                        // 28
		ADDIU(reg::t6, reg::t6, 8),                // 29: nullified when BC2FL not taken
		ADDIU(reg::t7, reg::t7, 2),                // 30: only when BC2FL not taken
		MFC0(reg::t1, kCp0Count),                  // 31
		JR(reg::ra),                               // 32
		NOP,                                       // 33
	};

	for (const u32 vpu_stat : {0u, 0x100u})
	{
		RunAndCompare(
			kProgPc, prog,
			[]() {
				fpuRegs.fpr[0].SetWord(0x3f800000u); // 1.0f
				fpuRegs.fprc[31] = 0;
			},
			[vpu_stat]() {
				vuRegs[0].VI[REG_VPU_STAT].UL = vpu_stat;
			});
	}

	vuRegs[0].VI[REG_VPU_STAT].UL = saved_vpu_stat;
}

TEST(EeInterpBlockCache, MidBlockExceptionAndSyscallEretCycleExact)
{
	const ScopedInterpCacheEnv env;

	// Common exception vector (TEQ, ADD overflow, SYSCALL): advance EPC by 4 and ERET.
	const std::vector<u32> common_handler = {
		MFC0(reg::k0, kCp0Epc),
		ADDIU(reg::k0, reg::k0, 4),
		MTC0(reg::k0, kCp0Epc),
		ADDIU(reg::s1, reg::s1, 1),
		ERET,
	};
	// TLB refill vector: if Cause.BD (bit 31) is set, skip branch+delay (+8), else skip load (+4).
	const std::vector<u32> tlb_handler = {
		MFC0(reg::k0, kCp0Epc),
		MFC0(reg::k1, kCp0Cause),
		BLTZ(reg::k1, Off(2, 6)),     // 2: BD set -> +8
		ADDIU(reg::k0, reg::k0, 4),   // 3: delay slot (+4 in both arms)
		J(kTlbVector + 4 * 7),        // 4
		NOP,                          // 5
		ADDIU(reg::k0, reg::k0, 4),   // 6: extra +4 when BD set
		MTC0(reg::k0, kCp0Epc),       // 7
		ADDIU(reg::s2, reg::s2, 1),   // 8
		ERET,                         // 9
	};

	const ScopedVectorHandler common_guard(kCommonVector, common_handler);
	const ScopedVectorHandler tlb_guard(kTlbVector, tlb_handler);

	const std::vector<u32> prog = {
		MFC0(reg::t0, kCp0Count),                  // 0
		ADDIU(reg::t2, reg::zero, 19),             // 1
		ADDIU(reg::t3, reg::zero, 3),              // 2
		// Mid-block DIV + TEQ trap.
		DIV(reg::t2, reg::t3),                     // 3
		ADDIU(reg::t4, reg::zero, 1),              // 4
		TEQ(reg::zero, reg::zero),                 // 5: traps -> common_handler -> ERET to 6
		// Mid-block ADD overflow (0x7FFFFFFF + 1).
		LUI(reg::t5, 0x7FFF),                      // 6
		ORI(reg::t5, reg::t5, 0xFFFF),             // 7
		ADD(reg::t6, reg::t5, reg::t4),            // 8: overflows mid-block -> common_handler -> ERET to 9
		ADDIU(reg::t7, reg::zero, 42),             // 9
		// SYSCALL -> handler -> ERET.
		SYSCALL_(0),                               // 10 -> common_handler -> ERET to 11
		// LW TLB miss in body.
		LUI(reg::a0, kUnmapped >> 16),             // 11
		ADDIU(reg::t8, reg::zero, 7),              // 12
		LW(reg::v1, 0, reg::a0),                   // 13: TLB miss -> tlb_handler (+4) -> ERET to 14
		// LW TLB miss in taken-branch delay slot.
		BEQ(reg::zero, reg::zero, Off(14, 17)),    // 14
		LW(reg::v1, 0, reg::a0),                   // 15: delay slot TLB miss -> tlb_handler (+8) -> ERET to 16
		ADDIU(reg::t8, reg::t8, 100),              // 16: runs after BD skip
		MFC0(reg::t1, kCp0Count),                  // 17
		JR(reg::ra),                               // 18
		NOP,                                       // 19
	};

	const RunResult res = RunAndCompare(kProgPc, prog);
	EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 3u) << "TEQ + ADD overflow + SYSCALL count";
	EXPECT_EQ(res.cached_cold.regs.GPR.n.s2.UL[0], 2u) << "body + delay-slot TLB miss count";
	EXPECT_EQ(res.cached_cold.regs.GPR.n.t8.UL[0], 107u);
}

TEST(EeInterpBlockCache, TapeSubOfTheSignedMinimumTrapsAsTheInterpreter)
{
	const ScopedInterpCacheEnv env;

	// Overflow vector: advance EPC by 4, count the trap and ERET.
	const std::vector<u32> common_handler = {
		MFC0(reg::k0, kCp0Epc),
		ADDIU(reg::k0, reg::k0, 4),
		MTC0(reg::k0, kCp0Epc),
		ADDIU(reg::s1, reg::s1, 1),
		ERET,
	};
	const ScopedVectorHandler common_guard(kCommonVector, common_handler);

	const std::vector<u32> prog = {
		LUI(reg::t5, 0x8000),           // 0: t5 = 0x80000000
		ADDIU(reg::t4, reg::zero, 0),   // 1
		ADDIU(reg::t3, reg::zero, -1),  // 2
		ADDIU(reg::t6, reg::zero, 42),  // 3
		SUB(reg::t6, reg::t4, reg::t5), // 4: 0 - 0x80000000 overflows -> trap, t6 kept
		SUB(reg::t7, reg::t5, reg::t5), // 5: 0
		SUB(reg::t8, reg::t3, reg::t5), // 6: -1 - 0x80000000 = 0x7FFFFFFF
		SUB(reg::t9, reg::t5, reg::t4), // 7: 0x80000000
		JR(reg::ra),                    // 8
		NOP,                            // 9
	};

	const RunResult res = RunAndCompare(kProgPc, prog);
	EXPECT_EQ(res.oracle.regs.GPR.n.s1.UL[0], 1u) << "interpreter traps once";
	EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 1u) << "tape traps once";
	EXPECT_EQ(res.cached_cold.regs.GPR.n.t6.UD[0], 42u);
	EXPECT_EQ(res.cached_cold.regs.GPR.n.t7.UD[0], 0u);
	EXPECT_EQ(res.cached_cold.regs.GPR.n.t8.UD[0], 0x7FFFFFFFu);
	EXPECT_EQ(res.cached_cold.regs.GPR.n.t9.UD[0], 0xFFFFFFFF80000000ull);
}

TEST(EeInterpBlockCache, ConfigDieToggleAndCop0BoundaryCycleExact)
{
	const ScopedInterpCacheEnv env;
	auto At = [](u32 idx) { return kProgPc + 4 * idx; };

	const std::vector<u32> prog = {
		MFC0(reg::t0, kCp0Count),                  // 0: starts with DIE=1
		ADDIU(reg::t2, reg::zero, 1),              // 1
		ADDIU(reg::t3, reg::zero, 2),              // 2
		BEQ(reg::zero, reg::zero, Off(3, 5)),      // 3: DIE=1 deferred block
		ADDU(reg::t4, reg::t2, reg::t3),           // 4
		// Flip Config.DIE 1 -> 0.
		ORI(reg::a0, reg::zero, kConfigBase),      // 5: DIE=0
		MTC0(reg::a0, kCp0Config),                 // 6: flips DIE 1->0
		ADDIU(reg::t5, reg::zero, 10),             // 7: runs under DIE=0
		ADDIU(reg::t6, reg::zero, 20),             // 8
		BEQ(reg::zero, reg::zero, Off(9, 11)),     // 9
		ADDU(reg::t7, reg::t5, reg::t6),           // 10
		// Fresh deferred block while DIE=0.
		ADDIU(reg::t5, reg::t5, 1),                // 11
		ADDIU(reg::t6, reg::t6, 2),                // 12
		BEQ(reg::zero, reg::zero, Off(13, 15)),    // 13: DIE=0 deferred block
		ADDU(reg::t7, reg::t7, reg::t5),           // 14
		// Flip Config.DIE 0 -> 1.
		LUI(reg::a1, kConfigDie >> 16),            // 15
		ORI(reg::a1, reg::a1, kConfigBase),        // 16: DIE=1
		MTC0(reg::a1, kCp0Config),                 // 17: flips DIE 0->1
		// MFC0 -> JR across COP0 block boundary (+5 jr_after_load penalty!).
		MFC0(reg::t9, kCp0Epc),                    // 18: ends block at COP0, sets prev_load_dst=t9
		JR(reg::t9),                               // 19: next block must see prev_load_dst=t9 (+5)
		NOP,                                       // 20
		ADDIU(reg::s7, reg::zero, 0x77),           // 21: skipped
		MFC0(reg::t1, kCp0Count),                  // 22: EPC jump target
		JR(reg::ra),                               // 23
		NOP,                                       // 24
	};

	const RunResult res = RunAndCompare(
		kProgPc, prog,
		[&At]() {
			cpuRegs.CP0.n.EPC = At(22);
		});
	EXPECT_EQ(res.cached_cold.regs.CP0.n.Config & kConfigDie, kConfigDie);
}

TEST(EeInterpBlockCache, EeCounterReadMidBlockAndPageEdgeCycleExact)
{
	const ScopedInterpCacheEnv env;

	// Part A: Mid-block and delay-slot LW from 0x10000000 (T0_COUNT -> intUpdateCPUCycles).
	{
		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Count),                  // 0
			LUI(reg::a0, 0x1000),                      // 1: 0x10000000 = RCNT0_COUNT
			ADDIU(reg::t2, reg::zero, 99),             // 2
			ADDIU(reg::t3, reg::zero, 7),              // 3
			DIV(reg::t2, reg::t3),                     // 4
			LW(reg::t4, 0, reg::a0),                   // 5: mid-block EE counter read -> intUpdateCPUCycles()
			ADDIU(reg::t5, reg::t2, 1),                // 6
			BEQ(reg::zero, reg::zero, Off(7, 10)),     // 7
			LW(reg::t6, 0, reg::a0),                   // 8: delay-slot EE counter read -> intUpdateCPUCycles()
			ADDIU(reg::s7, reg::zero, 0x77),           // 9: skipped
			MFC0(reg::t1, kCp0Count),                  // 10
			JR(reg::ra),                               // 11
			NOP,                                       // 12
		};

		auto reset_timer0 = []() {
			rcntInit();
			mem32_t v = 0;
			rcntWrite32<0x00>(RCNT0_COUNT, v);
			v = 0x81; // CLKS=bus/16, CUE=1
			rcntWrite32<0x00>(RCNT0_MODE, v);
			nextStartCounter = 0;
			nextDeltaCounter = 0x7FFFFFFF;
		};

		RunAndCompare(kProgPc, prog, {}, reset_timer0);
	}

	// Part B: Straight-line and branch-at-0x...FFC crossing 4 KB page boundaries.
	{
		constexpr u32 kPageBase = 0x00010FE0; // 8 words before 0x00011000
		std::vector<u32> prog;
		// 0..7 -> 0x10FE0..0x10FFC (straight-line crossing into 0x11000).
		prog.push_back(MFC0(reg::t0, kCp0Count));              // 0: 0x10FE0
		prog.push_back(ADDIU(reg::t2, reg::zero, 1));          // 1: 0x10FE4
		prog.push_back(ADDIU(reg::t3, reg::zero, 2));          // 2: 0x10FE8
		prog.push_back(ADDIU(reg::t4, reg::zero, 3));          // 3: 0x10FEC
		prog.push_back(DIV(reg::t4, reg::t3));                 // 4: 0x10FF0 (unfinished tail ends at page edge!)
		prog.push_back(ADDU(reg::t5, reg::t2, reg::t3));       // 5: 0x10FF4
		prog.push_back(ADDU(reg::t6, reg::t5, reg::t4));       // 6: 0x10FF8
		prog.push_back(ADDIU(reg::t7, reg::zero, 9));          // 7: 0x10FFC (last word of page)
		// 8 -> 0x11000 (first word of next page): jump to 0x11FF0 to test branches at 0x11FFC.
		prog.push_back(J(0x00011FF0));                         // 8: 0x11000
		prog.push_back(NOP);                                   // 9: 0x11004
		LoadWords(kPageBase, prog);

		// At 0x11FF0..0x12010:
		// First pass: t8 == 0 -> BEQ at 0x11FFC NOT taken (delay at 0x12000 runs), loops back with t8=1.
		// Second pass: t8 == 1 -> BEQ at 0x11FFC TAKEN to 0x1200C (delay at 0x12000 runs), then jumps to 0x12FF8.
		const std::vector<u32> page_edge_branch = {
			ADDIU(reg::s0, reg::s0, 1),                        // 0: 0x11FF0
			ADDIU(reg::s1, reg::zero, 1),                      // 1: 0x11FF4
			ADDU(reg::s2, reg::s0, reg::s1),                   // 2: 0x11FF8
			BEQ(reg::t8, reg::s1, Off(3, 7)),                  // 3: 0x11FFC (branch at page edge!)
			ADDIU(reg::t8, reg::t8, 1),                        // 4: 0x12000 (delay slot on next page)
			J(0x00011FF0),                                     // 5: 0x12004 (second pass takes BEQ)
			NOP,                                               // 6: 0x12008
			// 7: 0x1200C (taken target): also test BEQL not-taken at 0x12FFC.
			J(0x00012FF8),                                     // 7: 0x1200C
			NOP,                                               // 8: 0x12010
		};
		LoadWords(0x00011FF0, page_edge_branch);

		const std::vector<u32> page_edge_likely = {
			ADDIU(reg::s3, reg::zero, 5),                      // 0: 0x12FF8
			BEQL(reg::s3, reg::zero, Off(1, 4)),               // 1: 0x12FFC (likely not-taken at page edge!)
			ADDIU(reg::s7, reg::zero, 0x77),                   // 2: 0x13000 (nullified on next page)
			MFC0(reg::t1, kCp0Count),                          // 3: 0x13004
			JR(reg::ra),                                       // 4: 0x13008
			NOP,                                               // 5: 0x1300C
		};
		LoadWords(0x00012FF8, page_edge_likely);

		const RunResult res = RunAndCompare(kPageBase, prog);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 2u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t8.UL[0], 2u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s7.UL[0], 0u);
	}

	// Part C: ee_divtrace::g_enabled=true bypasses cache and captures dense samples.
	{
		const std::vector<u32> prog = {
			ADDIU(reg::t2, reg::zero, 1),
			ADDIU(reg::t3, reg::zero, 2),
			ADDU(reg::t4, reg::t2, reg::t3),
			JR(reg::ra),
			NOP,
		};
		LoadWords(kProgPc, prog);
		intCpu.Reset();

		ee_divtrace::Reset();
		ee_divtrace::g_enabled.store(true, std::memory_order_relaxed);
		EXPECT_FALSE(IsBlockCacheActive(kProgPc))
			<< "block cache must be disabled while ee_divtrace::g_enabled is true";

		ResetAndSeedBase(kProgPc);
		intEeExecuteCachedForTest(kParkingPc, 128);
		ee_divtrace::g_enabled.store(false, std::memory_order_relaxed);

		// 3 ALU + JR (execI for delay NOP + JR itself) = 5 dense retired-instruction samples.
		EXPECT_EQ(cpuRegs.pc, kParkingPc);
		EXPECT_EQ(ee_divtrace::g_stream.size(), 5u);
		ee_divtrace::Reset();
	}
}

TEST(EeInterpBlockCache, SmcIntraBlockSwPatchesAheadAndDelaySlot)
{
	const ScopedInterpCacheEnv env;

	// Part A: >20-insn block spanning SW that patches an instruction 2 words ahead.
	{
		const u32 orig_ahead = ADDIU(reg::t6, reg::zero, 1);
		const u32 patched_ahead = ADDIU(reg::t6, reg::zero, 100);

		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Count),                      // 0
			LUI(reg::a0, kProgPc >> 16),                   // 1: block start (21 insns -> 21)
			ADDIU(reg::s0, reg::zero, 1),                  // 2
			ADDIU(reg::s1, reg::zero, 2),                  // 3
			ADDU(reg::s2, reg::s0, reg::s1),               // 4
			ADDU(reg::s3, reg::s2, reg::s0),               // 5
			ADDU(reg::s4, reg::s3, reg::s1),               // 6
			ADDU(reg::s5, reg::s4, reg::s2),               // 7
			LUI(reg::t2, patched_ahead >> 16),             // 8
			ORI(reg::t2, reg::t2, patched_ahead & 0xFFFF), // 9
			SW(reg::t2, 12 * 4, reg::a0),                  // 10: patches insn 12 (2 words ahead)
			ADDIU(reg::s6, reg::s5, 1),                    // 11
			orig_ahead,                                    // 12: overwritten mid-block
			ADDIU(reg::s0, reg::s0, 1),                    // 13
			ADDIU(reg::s1, reg::s1, 1),                    // 14
			ADDU(reg::s2, reg::s2, reg::s0),               // 15
			ADDU(reg::s3, reg::s3, reg::s1),               // 16
			ADDU(reg::s4, reg::s4, reg::s2),               // 17
			ADDU(reg::s5, reg::s5, reg::s3),               // 18
			ADDU(reg::s6, reg::s6, reg::s4),               // 19
			ADDU(reg::t3, reg::t6, reg::s6),               // 20
			BEQ(reg::zero, reg::zero, Off(21, 23)),        // 21: ends 21-insn block
			ADDIU(reg::t4, reg::zero, 5),                  // 22: delay slot
			MFC0(reg::t1, kCp0Count),                      // 23
			JR(reg::ra),                                   // 24
			NOP,                                           // 25
		};

		LoadWords(kProgPc, prog);
		intCpu.Reset();
		const auto* const blk = NoJITImprovements::LookupOrBuildEEBlock(kProgPc + 4);
		ASSERT_NE(blk, nullptr);
		EXPECT_EQ(blk->instruction_count, 21u) << "block must span SW and exceed 16-insn cap";

		const RunResult res = RunAndCompare(
			kProgPc, prog, {},
			[]() { memWrite32(kProgPc + 12 * 4, orig_ahead); });
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t6.UL[0], 100u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.t6.UL[0], 100u);
	}

	// Part B: SW patches taken and not-taken branches' own delay slots.
	{
		const u32 orig_taken_ds = ADDIU(reg::t7, reg::zero, 1);
		const u32 patched_taken_ds = ADDIU(reg::t7, reg::zero, 77);
		const u32 orig_nt_ds = ADDIU(reg::t8, reg::zero, 2);
		const u32 patched_nt_ds = ADDIU(reg::t8, reg::zero, 88);

		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Count),                         // 0
			LUI(reg::a0, kProgPc >> 16),                      // 1
			LUI(reg::t2, patched_taken_ds >> 16),             // 2
			ORI(reg::t2, reg::t2, patched_taken_ds & 0xFFFF), // 3
			SW(reg::t2, 6 * 4, reg::a0),                      // 4: patches taken BEQ delay slot
			BEQ(reg::zero, reg::zero, Off(5, 8)),             // 5
			orig_taken_ds,                                    // 6: delay slot
			ADDIU(reg::s7, reg::zero, 0x77),                  // 7: skipped
			LUI(reg::t3, patched_nt_ds >> 16),                // 8
			ORI(reg::t3, reg::t3, patched_nt_ds & 0xFFFF),    // 9
			SW(reg::t3, 12 * 4, reg::a0),                     // 10: patches not-taken BNE delay slot
			BNE(reg::zero, reg::zero, Off(11, 14)),           // 11
			orig_nt_ds,                                       // 12: delay slot
			MFC0(reg::t1, kCp0Count),                         // 13
			JR(reg::ra),                                      // 14
			NOP,                                              // 15
		};

		const RunResult res = RunAndCompare(
			kProgPc, prog, {},
			[]() {
				memWrite32(kProgPc + 6 * 4, orig_taken_ds);
				memWrite32(kProgPc + 12 * 4, orig_nt_ds);
			});
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t7.UL[0], 77u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t8.UL[0], 88u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s7.UL[0], 0u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.t7.UL[0], 77u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.t8.UL[0], 88u);
	}
}

TEST(EeInterpBlockCache, SmcUncachedAliasInvalidatesCachedBlock)
{
	const ScopedInterpCacheEnv env;

	// Headless test env has no BIOS TLB setup, so map the 0x20000000 uncached mirror explicitly.
	struct ScopedUncachedMirror
	{
		ScopedUncachedMirror() { vtlb_VMap(0x20000000u | kProgPc, kProgPc, 0x1000); }
		~ScopedUncachedMirror() { vtlb_VMapUnmap(0x20000000u | kProgPc, 0x1000); }
	} mirror_guard;

	auto run_cached = [](u32 entry_pc) -> u32 {
		DrainBlockCycles();
		ResetAndSeedBase(entry_pc);
		const u64 iters = intEeExecuteCachedForTest(kParkingPc, 128);
		EXPECT_LT(iters, 128u);
		EXPECT_EQ(cpuRegs.pc, kParkingPc);
		return cpuRegs.GPR.n.v0.UL[0];
	};

	const std::vector<u32> base_prog = {
		ADDIU(reg::v0, reg::zero, 1),
		JR(reg::ra),
		NOP,
	};

	u32 val = 10;
	for (const u32 alias : {0x20000000u, 0x80000000u, 0xA0000000u})
	{
		LoadWords(kProgPc, base_prog);
		intCpu.Reset();
		EXPECT_EQ(run_cached(kProgPc), 1u);

		// Patch through physical alias without resetting cache.
		++val;
		memWrite32(alias | kProgPc, ADDIU(reg::v0, reg::zero, static_cast<s16>(val)));
		EXPECT_EQ(run_cached(kProgPc), val) << "alias=0x" << std::hex << alias;
	}

	// Guest SW through KSEG1 alias (0xA0010000) patching cached 0x00010000.
	const u32 kPatcherPc = 0x00011000;
	const u32 patched_word = ADDIU(reg::v0, reg::zero, 99);
	const std::vector<u32> patcher = {
		LUI(reg::a0, (0xA0000000u | kProgPc) >> 16),
		LUI(reg::t0, patched_word >> 16),
		ORI(reg::t0, reg::t0, patched_word & 0xFFFF),
		SW(reg::t0, 0, reg::a0),
		J(kProgPc),
		NOP,
	};
	LoadWords(kProgPc, base_prog);
	LoadWords(kPatcherPc, patcher);
	intCpu.Reset();
	EXPECT_EQ(run_cached(kProgPc), 1u);
	EXPECT_EQ(run_cached(kPatcherPc), 99u);
}

TEST(EeInterpBlockCache, SmcDmaInvalidateHostRangeClearsCachedBlock)
{
	const ScopedInterpCacheEnv env;

	auto run_cached = []() -> u32 {
		DrainBlockCycles();
		ResetAndSeedBase(kProgPc);
		const u64 iters = intEeExecuteCachedForTest(kParkingPc, 128);
		EXPECT_LT(iters, 128u);
		EXPECT_EQ(cpuRegs.pc, kParkingPc);
		return cpuRegs.GPR.n.v0.UL[0];
	};

	const std::vector<u32> base_prog = {
		ADDIU(reg::v0, reg::zero, 10),
		JR(reg::ra),
		NOP,
	};
	LoadWords(kProgPc, base_prog);
	intCpu.Reset();
	EXPECT_EQ(run_cached(), 10u);

	// 1. Direct eeMem->Main write + InvalidateHostRange (DMA path).
	const u32 word20 = ADDIU(reg::v0, reg::zero, 20);
	std::memcpy(&eeMem->Main[kProgPc], &word20, sizeof(word20));
	NoJITImprovements::InvalidateHostRange(&eeMem->Main[kProgPc], sizeof(word20));
	EXPECT_EQ(run_cached(), 20u);

	// 2. vtlb_ramWrite path.
	const u32 word30 = ADDIU(reg::v0, reg::zero, 30);
	EXPECT_TRUE(vtlb_ramWrite<mem32_t>(kProgPc, word30));
	EXPECT_EQ(run_cached(), 30u);

	// 3. vtlb_memSafeWriteBytes path.
	const u32 word40 = ADDIU(reg::v0, reg::zero, 40);
	EXPECT_TRUE(vtlb_memSafeWriteBytes(kProgPc, &word40, sizeof(word40)));
	EXPECT_EQ(run_cached(), 40u);
}

TEST(EeInterpBlockCache, TlbRemapInvalidatesVirtualBlock)
{
	const ScopedInterpCacheEnv env;

	constexpr u32 kVirtPage = 0x00080000;
	constexpr u32 kPhysA = 0x00080000;
	constexpr u32 kPhysB = 0x00081000;
	constexpr u32 kPhysC = 0x00082000;

	struct ScopedVMapRestore
	{
		~ScopedVMapRestore() { vtlb_VMap(kVirtPage, kVirtPage, 0x1000); }
	} vmap_guard;

	auto write_prog = [](u32 phys_addr, s16 imm) {
		const u32 words[3] = {ADDIU(reg::v0, reg::zero, imm), JR(reg::ra), NOP};
		std::memcpy(&eeMem->Main[phys_addr], words, sizeof(words));
	};
	write_prog(kPhysA, 0x1111);
	write_prog(kPhysB, 0x2222);
	write_prog(kPhysC, 0x3333);

	auto run_cached = []() -> u32 {
		DrainBlockCycles();
		ResetAndSeedBase(kVirtPage);
		const u64 iters = intEeExecuteCachedForTest(kParkingPc, 128);
		EXPECT_LT(iters, 128u);
		EXPECT_EQ(cpuRegs.pc, kParkingPc);
		return cpuRegs.GPR.n.v0.UL[0];
	};

	vtlb_VMap(kVirtPage, kPhysA, 0x1000);
	intCpu.Reset();
	EXPECT_EQ(run_cached(), 0x1111u);

	vtlb_VMap(kVirtPage, kPhysB, 0x1000);
	EXPECT_EQ(run_cached(), 0x2222u);

	vtlb_VMapBuffer(kVirtPage, &eeMem->Main[kPhysC], 0x1000);
	EXPECT_EQ(run_cached(), 0x3333u);
}

TEST(EeInterpBlockCache, MixedCodeDataPageRepeatedStoresAndPoolWrap)
{
	const ScopedInterpCacheEnv env;

	// Part A: 10,000 stores to a data word inside the same 4 KB page as the loop.
	{
		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Count),              // 0
			LUI(reg::a0, kProgPc >> 16),           // 1
			ADDIU(reg::s0, reg::zero, 10000),      // 2
			ADDIU(reg::t2, reg::zero, 0),          // 3
			ADDIU(reg::t2, reg::t2, 1),            // 4: loop head
			SW(reg::t2, 0x0F00, reg::a0),          // 5: same 4 KB page as loop code
			ADDIU(reg::s0, reg::s0, -1),           // 6
			BNE(reg::s0, reg::zero, Off(7, 4)),    // 7
			NOP,                                   // 8
			LW(reg::t3, 0x0F00, reg::a0),          // 9
			MFC0(reg::t1, kCp0Count),              // 10
			JR(reg::ra),                           // 11
			NOP,                                   // 12
		};

		const RunResult res = RunAndCompare(
			kProgPc, prog, {},
			[]() { memWrite32(kProgPc + 0x0F00, 0); },
			{}, 100000);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t3.UL[0], 10000u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.t3.UL[0], 10000u);
	}

	// Part B: >16-insn block spanning multiple SWs to scratch page.
	{
		const std::vector<u32> prog = {
			LUI(reg::a0, kScratch >> 16),          // 0
			ADDIU(reg::t0, reg::zero, 1),          // 1
			ADDIU(reg::t1, reg::zero, 2),          // 2
			ADDIU(reg::t2, reg::zero, 3),          // 3
			SW(reg::t0, 0, reg::a0),               // 4
			ADDU(reg::t3, reg::t0, reg::t1),       // 5
			ADDU(reg::t4, reg::t3, reg::t2),       // 6
			ADDU(reg::t5, reg::t4, reg::t0),       // 7
			SW(reg::t5, 4, reg::a0),               // 8
			ADDU(reg::t6, reg::t5, reg::t1),       // 9
			ADDU(reg::t7, reg::t6, reg::t2),       // 10
			ADDU(reg::s0, reg::t7, reg::t3),       // 11
			ADDU(reg::s1, reg::s0, reg::t4),       // 12
			SW(reg::s1, 8, reg::a0),               // 13
			ADDU(reg::s2, reg::s1, reg::t5),       // 14
			ADDU(reg::s3, reg::s2, reg::t6),       // 15
			ADDU(reg::s4, reg::s3, reg::t7),       // 16
			ADDU(reg::s5, reg::s4, reg::s0),       // 17
			ADDU(reg::s6, reg::s5, reg::s1),       // 18
			LW(reg::v0, 0, reg::a0),               // 19
			LW(reg::v1, 4, reg::a0),               // 20
			LW(reg::a1, 8, reg::a0),               // 21
			ADDU(reg::v0, reg::v0, reg::v1),       // 22
			ADDU(reg::v0, reg::v0, reg::a1),       // 23
			JR(reg::ra),                           // 24
			NOP,                                   // 25
		};

		LoadWords(kProgPc, prog);
		intCpu.Reset();
		const auto* const blk = NoJITImprovements::LookupOrBuildEEBlock(kProgPc);
		ASSERT_NE(blk, nullptr);
		EXPECT_EQ(blk->instruction_count, 25u) << "block must span all 3 stores (>16 insns)";

		RunAndCompare(kProgPc, prog);
	}

	// Part C: Pool wraparound stress (>512K pool entries) resets cleanly.
	{
		std::vector<u32> prog;
		prog.reserve(40);
		for (u32 i = 0; i < 38; ++i)
			prog.push_back(ADDIU(reg::v0, reg::v0, 1));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		LoadWords(kProgPc, prog);
		intCpu.Reset();

		// 15,000 * 40 slots = 600,000 > 524,288 forces pool wraparound. Each pass changes the first word, so the
		// block cannot be kept and every lookup builds.
		for (u32 iter = 0; iter < 15000; ++iter)
		{
			memWrite32(kProgPc, ADDIU(reg::v0, reg::v0, static_cast<s16>(1 + (iter & 1))));
			NoJITImprovements::InvalidateHostRange(&eeMem->Main[kProgPc], sizeof(u32));
			const u64 builds = NoJITImprovements::GetBlockBuildCountForTest();
			const auto* const blk = NoJITImprovements::LookupOrBuildEEBlock(kProgPc);
			ASSERT_NE(blk, nullptr);
			ASSERT_EQ(blk->instruction_count, 39u);
			ASSERT_EQ(NoJITImprovements::GetBlockBuildCountForTest(), builds + 1);
		}
		memWrite32(kProgPc, prog[0]);

		DrainBlockCycles();
		ResetAndSeedBase(kProgPc);
		const u64 iters = intEeExecuteCachedForTest(kParkingPc, 128);
		EXPECT_LT(iters, 128u);
		EXPECT_EQ(cpuRegs.pc, kParkingPc);
		EXPECT_EQ(cpuRegs.GPR.n.v0.UL[0], 38u);
	}
}

TEST(EeInterpBlockCache, DataStoreOnACodePageKeepsTheBlock)
{
	const ScopedInterpCacheEnv env;
	static_assert((kProgPc & 0xFFFu) == 0);
	const u32 data = kProgPc + 0x0F00;
	const std::vector<u32> prog = {
		ADDIU(reg::v0, reg::v0, 1),
		JR(reg::ra),
		NOP,
	};
	LoadWords(kProgPc, prog);
	intCpu.Reset();

	const auto* const blk = NoJITImprovements::LookupOrBuildEEBlock(kProgPc);
	ASSERT_NE(blk, nullptr);
	const u64 builds = NoJITImprovements::GetBlockBuildCountForTest();

	// Two stores, so the second one lands after the page is watched again.
	for (u32 value : {0x12345678u, 0x9ABCDEF0u})
	{
		memWrite32(data, value);
		EXPECT_EQ(NoJITImprovements::LookupOrBuildEEBlock(kProgPc), blk);
		EXPECT_EQ(NoJITImprovements::GetBlockBuildCountForTest(), builds) << "a data store rebuilt the block";
	}

	// A store to an instruction word still rebuilds, and the new code runs.
	const std::vector<u32> patched = {ADDIU(reg::v0, reg::v0, 5), JR(reg::ra), NOP};
	memWrite32(kProgPc, patched[0]);
	const auto* const rebuilt = NoJITImprovements::LookupOrBuildEEBlock(kProgPc);
	ASSERT_NE(rebuilt, nullptr);
	EXPECT_EQ(NoJITImprovements::GetBlockBuildCountForTest(), builds + 1);
	EXPECT_EQ(NoJITImprovements::g_ee_pool_code[rebuilt->pool_offset], patched[0]);
	const RunResult res = RunAndCompare(kProgPc, patched);
	EXPECT_EQ(res.cached_warm.regs.GPR.n.v0.UL[0], 5u);
}

TEST(EeInterpBlockCache, VtlbFastpathRespectsCacheEmulation)
{
	const ScopedInterpCacheEnv env;
	EmuConfig.Cpu.Recompiler.EnableEECache = true;

	struct ScopedCacheState
	{
		cachedTlbs_t saved_tlbs;
		u32 saved_config;
		ScopedCacheState()
			: saved_tlbs(cachedTlbs)
			, saved_config(cpuRegs.CP0.n.Config)
		{
			resetCache();
		}
		~ScopedCacheState()
		{
			resetCache();
			cachedTlbs = saved_tlbs;
			cpuRegs.CP0.n.Config = saved_config;
		}
	} cache_guard;

	// Enable D-cache in CP0.Config (DCE bit 16) and register a cached TLB range covering kScratch.
	cpuRegs.CP0.n.Config |= 0x10000u;
	std::memset(&cachedTlbs, 0, sizeof(cachedTlbs));
	cachedTlbs.count = 1;
	cachedTlbs.PFN0s[0] = kScratch;
	cachedTlbs.PFN1s[0] = kScratch + 0x1000u;
	cachedTlbs.PageMasks[0] = 0xFFFu;
	cachedTlbs.CacheEnabled0[0] = ~0u;
	cachedTlbs.CacheEnabled1[0] = 0u;

	const u32 init32 = 0x11223344u;
	alignas(16) u128 init128 = {};
	init128._u64[0] = 0x0102030405060708ULL;
	init128._u64[1] = 0x090A0B0C0D0E0F10ULL;
	const u64 init64 = 0x1020304050607080ULL;
	std::memcpy(&eeMem->Main[kScratch + 0x00], &init32, sizeof(init32));
	std::memcpy(&eeMem->Main[kScratch + 0x10], &init128, sizeof(init128));
	std::memcpy(&eeMem->Main[kScratch + 0x20], &init64, sizeof(init64));
	resetCache();

	// 32-bit write/read must go through Cache.cpp (write-back), leaving backing RAM untouched.
	memWrite32(kScratch + 0x00, 0xCAFEBABEu);
	u32 backing32 = 0;
	std::memcpy(&backing32, &eeMem->Main[kScratch + 0x00], sizeof(backing32));
	EXPECT_EQ(backing32, init32) << "memWrite32 bypassed CHECK_CACHE into backing RAM";
	EXPECT_EQ(memRead32(kScratch + 0x00), 0xCAFEBABEu);

	// 128-bit write/read must likewise stay in D-cache until writeback.
	alignas(16) u128 qval = {};
	qval._u64[0] = 0x13579BDFDEADBEEFULL;
	qval._u64[1] = 0xFEEDFACE2468ACE0ULL;
	memWrite128(kScratch + 0x10, qval);
	alignas(16) u128 backing128 = {};
	std::memcpy(&backing128, &eeMem->Main[kScratch + 0x10], sizeof(backing128));
	EXPECT_EQ(backing128._u64[0], init128._u64[0]) << "memWrite128 bypassed CHECK_CACHE into backing RAM";
	EXPECT_EQ(backing128._u64[1], init128._u64[1]) << "memWrite128 bypassed CHECK_CACHE into backing RAM";

	alignas(16) u128 qout = {};
	memRead128(kScratch + 0x10, &qout);
	EXPECT_EQ(qout._u64[0], qval._u64[0]);
	EXPECT_EQ(qout._u64[1], qval._u64[1]);

	// 8/16/64-bit widths also route to Cache.cpp.
	memWrite64(kScratch + 0x20, 0xAABBCCDDEEFF0011ULL);
	memWrite16(kScratch + 0x20, 0x4455u);
	memWrite8(kScratch + 0x20, 0x99u);
	u64 backing64 = 0;
	std::memcpy(&backing64, &eeMem->Main[kScratch + 0x20], sizeof(backing64));
	EXPECT_EQ(backing64, init64) << "memWrite8/16/64 bypassed CHECK_CACHE into backing RAM";
	EXPECT_EQ(memRead8(kScratch + 0x20), 0x99u);
	EXPECT_EQ(memRead16(kScratch + 0x20), 0x4499u);
	EXPECT_EQ(memRead64(kScratch + 0x20), 0xAABBCCDDEEFF4499ULL);

	// Mutating backing RAM behind the cache must not be visible through cached memRead32/128.
	const u32 clobber32 = 0x55555555u;
	alignas(16) u128 clobber128 = {};
	clobber128._u64[0] = 0x7777777777777777ULL;
	clobber128._u64[1] = 0x8888888888888888ULL;
	std::memcpy(&eeMem->Main[kScratch + 0x00], &clobber32, sizeof(clobber32));
	std::memcpy(&eeMem->Main[kScratch + 0x10], &clobber128, sizeof(clobber128));
	EXPECT_EQ(memRead32(kScratch + 0x00), 0xCAFEBABEu) << "memRead32 bypassed CHECK_CACHE";
	memRead128(kScratch + 0x10, &qout);
	EXPECT_EQ(qout._u64[0], qval._u64[0]) << "memRead128 bypassed CHECK_CACHE";
	EXPECT_EQ(qout._u64[1], qval._u64[1]) << "memRead128 bypassed CHECK_CACHE";

	// Explicit writeback flushes the dirty cache lines into backing RAM.
	writebackCache();
	std::memcpy(&backing32, &eeMem->Main[kScratch + 0x00], sizeof(backing32));
	std::memcpy(&backing128, &eeMem->Main[kScratch + 0x10], sizeof(backing128));
	EXPECT_EQ(backing32, 0xCAFEBABEu);
	EXPECT_EQ(backing128._u64[0], qval._u64[0]);
	EXPECT_EQ(backing128._u64[1], qval._u64[1]);

	// With EnableEECache disabled, writes take the direct-RAM fastpath immediately.
	resetCache();
	EmuConfig.Cpu.Recompiler.EnableEECache = false;
	memWrite32(kScratch + 0x00, 0x12345678u);
	std::memcpy(&backing32, &eeMem->Main[kScratch + 0x00], sizeof(backing32));
	EXPECT_EQ(backing32, 0x12345678u);
	EXPECT_EQ(memRead32(kScratch + 0x00), 0x12345678u);
}

TEST(EeInterpBlockCache, VtlbFastpathHandlerAndTlbMissSlowpath)
{
	const ScopedInterpCacheEnv env;

	// Part A: MMIO handler page (Timer 0 RCNT0_COUNT / RCNT0_MODE at 0x10000000).
	ASSERT_TRUE(vtlb_private::vtlbdata.vmap[RCNT0_COUNT >> vtlb_private::VTLB_PAGE_BITS].isHandler(RCNT0_COUNT));
	rcntInit();
	psHu32(INTC_STAT) = 0;
	cpuRegs.cycle = 0;

	// CLKS=bus/16 (32 EE cycles/tick), CUE=1, OVFE=1.
	memWrite32(RCNT0_COUNT, 0u);
	memWrite32(RCNT0_MODE, 0x281u);
	cpuRegs.cycle += 32u * 0x123u;

	EXPECT_EQ(memRead32(RCNT0_COUNT), 0x123u);
	EXPECT_EQ(memRead16(RCNT0_COUNT), 0x123u);
	EXPECT_EQ(memRead8(RCNT0_COUNT), 0x23u);
	EXPECT_EQ(memRead64(RCNT0_COUNT), 0x123ULL);
	alignas(16) u128 qcnt = {};
	memRead128(RCNT0_COUNT, &qcnt);
	EXPECT_EQ(qcnt._u32[0], 0x123u);

	memWrite32(RCNT0_COUNT, 0x456u);
	EXPECT_EQ(memRead32(RCNT0_COUNT), 0x456u);

	// Part B: Unmapped page (kUnmapped) must route to vtlb_Miss across every width.
	ASSERT_TRUE(vtlb_private::vtlbdata.vmap[kUnmapped >> vtlb_private::VTLB_PAGE_BITS].isHandler(kUnmapped));
	const ScopedVectorHandler tlb_guard(kTlbVector, {
		JR(reg::ra),
		ADDIU(reg::s2, reg::s2, 1),
	});

	struct AccessCase
	{
		const char* name;
		u32 insn;
		u32 expected_exccode;
	};
	const AccessCase cases[] = {
		{"LB", LB(reg::v0, 0, reg::a0), 2u},
		{"LH", LH(reg::v0, 0, reg::a0), 2u},
		{"LW", LW(reg::v0, 0, reg::a0), 2u},
		{"LD", LD(reg::v0, 0, reg::a0), 2u},
		{"LQ", LQ(reg::v0, 0, reg::a0), 2u},
		{"SB", SB(reg::v0, 0, reg::a0), 3u},
		{"SH", SH(reg::v0, 0, reg::a0), 3u},
		{"SW", SW(reg::v0, 0, reg::a0), 3u},
		{"SD", SD(reg::v0, 0, reg::a0), 3u},
		{"SQ", SQ(reg::v0, 0, reg::a0), 3u},
	};

	for (const auto& c : cases)
	{
		SCOPED_TRACE(c.name);
		LoadWords(kProgPc, {c.insn, NOP});
		intCpu.Reset();
		DrainBlockCycles();
		ResetAndSeedBase(kProgPc);
		cpuRegs.GPR.n.a0.UD[0] = kUnmapped;

		intCpu.Step();

		EXPECT_EQ(cpuRegs.pc, kParkingPc);
		EXPECT_EQ(cpuRegs.GPR.n.s2.UL[0], 1u) << "TLB refill vector did not run";
		EXPECT_EQ(cpuRegs.CP0.n.BadVAddr, kUnmapped);
		EXPECT_EQ((cpuRegs.CP0.n.Cause >> 2) & 0x1Fu, c.expected_exccode);
		EXPECT_EQ(cpuRegs.CP0.n.EPC, kProgPc);
		EXPECT_NE(cpuRegs.CP0.n.Status.val & 0x2u, 0u);
	}
}

TEST(EeInterpBlockCache, TapeAluImmAndShiftSemanticsExact)
{
	const ScopedInterpCacheEnv env;
	const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x200)}};

	std::vector<u32> prog;
	s16 slot = 0;
	auto record = [&](u32 r) {
		prog.push_back(SD(r, slot, reg::a0));
		slot += 8;
	};

	// 21 ALU/immediate ops: 32-bit sign-ext vs 64-bit, SLTIU negative imm16,
	// MOVZ/MOVN high-32-nonzero/low-32-zero, and $zero write suppression.
	prog.push_back(MFC0(reg::t0, kCp0Count));
	prog.push_back(LUI(reg::a0, kScratch >> 16));

	prog.push_back(ADDIU(reg::v0, reg::t2, 1));
	record(reg::v0);
	prog.push_back(ADDIU(reg::zero, reg::t2, 1));

	prog.push_back(DADDIU(reg::v1, reg::t2, 1));
	record(reg::v1);
	prog.push_back(DADDIU(reg::a1, reg::s0, -1));
	record(reg::a1);
	prog.push_back(DADDIU(reg::zero, reg::s0, -1));

	prog.push_back(ORI(reg::a2, reg::s0, 0xA55Au));
	record(reg::a2);
	prog.push_back(ORI(reg::zero, reg::s0, 0xFFFFu));

	prog.push_back(XORI(reg::a3, reg::s1, 0xFFFFu));
	record(reg::a3);

	prog.push_back(ANDI(reg::t3, reg::s1, 0xFF0Fu));
	record(reg::t3);

	prog.push_back(LUI(reg::t4, 0x8001u));
	record(reg::t4);
	prog.push_back(LUI(reg::t5, 0x7FFFu));
	record(reg::t5);
	prog.push_back(LUI(reg::zero, 0xBEEFu));

	prog.push_back(SLTI(reg::t6, reg::s2, -1));
	record(reg::t6);
	prog.push_back(SLTI(reg::t7, reg::s3, -1));
	record(reg::t7);
	prog.push_back(SLTI(reg::t8, reg::s0, 1));
	record(reg::t8);

	prog.push_back(SLTIU(reg::t9, reg::s3, -1));
	record(reg::t9);
	prog.push_back(SLTIU(reg::v0, reg::s2, -1));
	record(reg::v0);
	prog.push_back(SLTIU(reg::v1, reg::t1, -1));
	record(reg::v1);
	prog.push_back(SLTIU(reg::zero, reg::t1, -1));

	prog.push_back(ADDU(reg::v0, reg::t2, reg::a1));
	record(reg::v0);
	prog.push_back(ADDU(reg::zero, reg::t2, reg::a1));

	prog.push_back(SUBU(reg::v1, reg::zero, reg::t2));
	record(reg::v1);
	prog.push_back(SUBU(reg::t3, reg::s0, reg::a1));
	record(reg::t3);

	prog.push_back(DADDU(reg::t4, reg::t2, reg::t2));
	record(reg::t4);
	prog.push_back(DADDU(reg::zero, reg::t2, reg::t2));

	prog.push_back(DSUBU(reg::t5, reg::s0, reg::t2));
	record(reg::t5);

	prog.push_back(AND(reg::t6, reg::s1, reg::s3));
	record(reg::t6);
	prog.push_back(OR(reg::t7, reg::s0, reg::t2));
	record(reg::t7);
	prog.push_back(XOR(reg::t8, reg::s1, reg::s2));
	record(reg::t8);
	prog.push_back(NOR(reg::t9, reg::s0, reg::t2));
	record(reg::t9);

	prog.push_back(SLT(reg::v0, reg::s2, reg::s0));
	record(reg::v0);
	prog.push_back(SLT(reg::v1, reg::s0, reg::s2));
	record(reg::v1);
	prog.push_back(SLTU(reg::t3, reg::s0, reg::s2));
	record(reg::t3);
	prog.push_back(SLTU(reg::t4, reg::s2, reg::s0));
	record(reg::t4);

	prog.push_back(MOVZ(reg::s4, reg::s1, reg::s0));
	record(reg::s4);
	prog.push_back(MOVZ(reg::s5, reg::s1, reg::zero));
	record(reg::s5);
	prog.push_back(MOVZ(reg::zero, reg::s1, reg::zero));

	prog.push_back(MOVN(reg::s6, reg::s1, reg::s0));
	record(reg::s6);
	prog.push_back(MOVN(reg::s7, reg::s1, reg::zero));
	record(reg::s7);
	prog.push_back(MOVN(reg::zero, reg::s1, reg::s0));
	prog.push_back(NOP);

	// 15 shift ops: 32-bit sign-ext, 64-bit, DS*32 at sa=0 and sa=31, variable masking.
	prog.push_back(SLL(reg::v0, reg::k0, 1));
	record(reg::v0);
	prog.push_back(SLL(reg::v1, reg::k0, 0));
	record(reg::v1);
	prog.push_back(SLL(reg::zero, reg::k0, 1));

	prog.push_back(SRL(reg::v0, reg::k0, 1));
	record(reg::v0);
	prog.push_back(SRL(reg::v1, reg::k0, 0));
	record(reg::v1);

	prog.push_back(SRA(reg::v0, reg::k0, 4));
	record(reg::v0);
	prog.push_back(SRA(reg::v1, reg::s1, 1));
	record(reg::v1);

	prog.push_back(SLLV(reg::v0, reg::k0, reg::k1));
	record(reg::v0);
	prog.push_back(SLLV(reg::zero, reg::k0, reg::k1));
	prog.push_back(SRLV(reg::v0, reg::k0, reg::k1));
	record(reg::v0);
	prog.push_back(SRLV(reg::v1, reg::s1, reg::gp));
	record(reg::v1);
	prog.push_back(SRAV(reg::v0, reg::k0, reg::k1));
	record(reg::v0);
	prog.push_back(SRAV(reg::v1, reg::k0, reg::gp));
	record(reg::v1);

	prog.push_back(DSLL(reg::v0, reg::k0, 1));
	record(reg::v0);
	prog.push_back(DSLL(reg::v1, reg::s1, 17));
	record(reg::v1);
	prog.push_back(DSRL(reg::v0, reg::sp, 1));
	record(reg::v0);
	prog.push_back(DSRL(reg::v1, reg::s1, 17));
	record(reg::v1);
	prog.push_back(DSRA(reg::v0, reg::sp, 1));
	record(reg::v0);
	prog.push_back(DSRA(reg::v1, reg::s1, 17));
	record(reg::v1);

	prog.push_back(DSLL32(reg::v0, reg::s1, 0));
	record(reg::v0);
	prog.push_back(DSLL32(reg::v1, reg::sp, 31));
	record(reg::v1);
	prog.push_back(DSLL32(reg::zero, reg::s1, 0));
	prog.push_back(DSRL32(reg::v0, reg::s1, 0));
	record(reg::v0);
	prog.push_back(DSRL32(reg::v1, reg::sp, 31));
	record(reg::v1);
	prog.push_back(DSRA32(reg::v0, reg::s1, 0));
	record(reg::v0);
	prog.push_back(DSRA32(reg::v1, reg::sp, 31));
	record(reg::v1);
	prog.push_back(DSRA32(reg::t3, reg::k0, 31));
	record(reg::t3);

	prog.push_back(DSLLV(reg::v0, reg::s1, reg::k1));
	record(reg::v0);
	prog.push_back(DSLLV(reg::v1, reg::sp, reg::gp));
	record(reg::v1);
	prog.push_back(DSLLV(reg::zero, reg::s1, reg::k1));
	prog.push_back(DSRLV(reg::v0, reg::s1, reg::k1));
	record(reg::v0);
	prog.push_back(DSRLV(reg::v1, reg::sp, reg::gp));
	record(reg::v1);
	prog.push_back(DSRAV(reg::v0, reg::s1, reg::k1));
	record(reg::v0);
	prog.push_back(DSRAV(reg::v1, reg::sp, reg::gp));
	record(reg::v1);

	prog.push_back(MFC0(reg::s8, kCp0Count));
	prog.push_back(JR(reg::ra));
	prog.push_back(NOP);

	ASSERT_LE(slot, 0x200);

	const RunResult res = RunAndCompare(
		kProgPc, prog,
		[]() {
			cpuRegs.GPR.n.t1.UD[0] = 0x0000000000010000ULL;
			cpuRegs.GPR.n.t2.UD[0] = 0x000000007FFFFFFFULL;
			cpuRegs.GPR.n.s0.UD[0] = 0x0000000100000000ULL;
			cpuRegs.GPR.n.s1.UD[0] = 0xFEDCBA9876543210ULL;
			cpuRegs.GPR.n.s2.UD[0] = 0xFFFFFFFFFFFFFFFFULL;
			cpuRegs.GPR.n.s3.UD[0] = 0xFFFFFFFFFFFFFFFEULL;
			cpuRegs.GPR.n.s4.UD[0] = 0x1111222233334444ULL;
			cpuRegs.GPR.n.s5.UD[0] = 0x2222333344445555ULL;
			cpuRegs.GPR.n.s6.UD[0] = 0x3333444455556666ULL;
			cpuRegs.GPR.n.s7.UD[0] = 0x4444555566667777ULL;
			cpuRegs.GPR.n.k0.UD[0] = 0x0000000080000001ULL;
			cpuRegs.GPR.n.k1.UD[0] = 0x0000000000000025ULL;
			cpuRegs.GPR.n.gp.UD[0] = 0x123400000000003FULL;
			cpuRegs.GPR.n.sp.UD[0] = 0x8000000000000001ULL;
		},
		{}, mem_win);

	EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[0], 0u);
	EXPECT_EQ(res.cached_cold.regs.GPR.n.s4.UD[0], 0x1111222233334444ULL);
	EXPECT_EQ(res.cached_cold.regs.GPR.n.s5.UD[0], 0xFEDCBA9876543210ULL);
	EXPECT_EQ(res.cached_cold.regs.GPR.n.s6.UD[0], 0xFEDCBA9876543210ULL);
	EXPECT_EQ(res.cached_cold.regs.GPR.n.s7.UD[0], 0x4444555566667777ULL);
	EXPECT_GT(NoJITImprovements::GetTapeSpecializedOpCountForTest(), 0u);
}

TEST(EeInterpBlockCache, TapeLoadStoreWidthsAlignmentR0AndFpuExact)
{
	const ScopedInterpCacheEnv env;

	// Part A: All 13 integer load/store ops, alignment handling, and $zero TLB misses.
	{
		const std::vector<u32> tlb_handler = {
			MFC0(reg::k0, kCp0Epc),
			ADDIU(reg::k0, reg::k0, 4),
			MTC0(reg::k0, kCp0Epc),
			ADDIU(reg::s2, reg::s2, 1),
			ERET,
		};
		const ScopedVectorHandler tlb_guard(kTlbVector, tlb_handler);

		const std::vector<u32> prog = {
			MFC0(reg::t7, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
			LUI(reg::a1, kUnmapped >> 16),
			SB(reg::t0, 0x00, reg::a0),
			SH(reg::t0, 0x02, reg::a0),
			SW(reg::t0, 0x04, reg::a0),
			SD(reg::t0, 0x08, reg::a0),
			SQ(reg::t0, 0x10, reg::a0),
			SQ(reg::t1, 0x25, reg::a0),
			LB(reg::v0, 0x00, reg::a0),
			LBU(reg::v1, 0x00, reg::a0),
			LH(reg::a2, 0x02, reg::a0),
			LHU(reg::a3, 0x02, reg::a0),
			LW(reg::t2, 0x04, reg::a0),
			LWU(reg::t3, 0x04, reg::a0),
			LD(reg::t4, 0x08, reg::a0),
			LQ(reg::t5, 0x10, reg::a0),
			LQ(reg::t6, 0x2D, reg::a0),
			LB(reg::zero, 0x00, reg::a0),
			LBU(reg::zero, 0x00, reg::a0),
			LH(reg::zero, 0x02, reg::a0),
			LHU(reg::zero, 0x02, reg::a0),
			LW(reg::zero, 0x04, reg::a0),
			LWU(reg::zero, 0x04, reg::a0),
			LD(reg::zero, 0x08, reg::a0),
			LQ(reg::zero, 0x10, reg::a0),
			LH(reg::s4, 0x01, reg::a0),
			LHU(reg::s4, 0x01, reg::a0),
			LW(reg::s5, 0x02, reg::a0),
			LWU(reg::s5, 0x03, reg::a0),
			LD(reg::s6, 0x04, reg::a0),
			SH(reg::t0, 0x81, reg::a0),
			SW(reg::t0, 0x82, reg::a0),
			SD(reg::t0, 0x84, reg::a0),
			LW(reg::zero, 0, reg::a1),
			LQ(reg::zero, 0, reg::a1),
			MFC0(reg::t8, kCp0Count),
			JR(reg::ra),
			NOP,
		};

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0xA0)}};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				for (u32 off = 0; off < 0xA0; off += 4)
					memWrite32(kScratch + off, 0xA5A5A5A5u);
				cpuRegs.GPR.n.t0.UD[0] = 0x1122334480008080ULL;
				cpuRegs.GPR.n.t0.UD[1] = 0xFEDCBA9876543210ULL;
				cpuRegs.GPR.n.t1.UD[0] = 0x89ABCDEF01234567ULL;
				cpuRegs.GPR.n.t1.UD[1] = 0xCAFEBABEDEADBEEFULL;
				cpuRegs.GPR.n.s4.UD[0] = 0x5A5A5A5A5A5A5A5AULL;
				cpuRegs.GPR.n.s5.UD[0] = 0x6B6B6B6B6B6B6B6BULL;
				cpuRegs.GPR.n.s6.UD[0] = 0x7C7C7C7C7C7C7C7CULL;
			},
			{}, mem_win);

		EXPECT_EQ(res.cached_cold.regs.GPR.n.v0.UD[0], 0xFFFFFFFFFFFFFF80ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.v1.UD[0], 0x0000000000000080ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.a2.UD[0], 0xFFFFFFFFFFFF8080ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.a3.UD[0], 0x0000000000008080ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t2.UD[0], 0xFFFFFFFF80008080ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t3.UD[0], 0x0000000080008080ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t6.UD[0], 0x89ABCDEF01234567ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t6.UD[1], 0xCAFEBABEDEADBEEFULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s2.UL[0], 2u);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[0], 0u);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[1], 0u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s4.UD[0], 0x5A5A5A5A5A5A5A5AULL);
	}

	// Part B: LW $zero, 0(RCNT0_COUNT) cycle parity.
	{
		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Count),
			LUI(reg::a0, 0x1000u),
			ADDIU(reg::t2, reg::zero, 99),
			ADDIU(reg::t3, reg::zero, 7),
			DIV(reg::t2, reg::t3),
			LW(reg::zero, 0, reg::a0),
			ADDIU(reg::t5, reg::t2, 1),
			LW(reg::t4, 0, reg::a0),
			MFC0(reg::t1, kCp0Count),
			JR(reg::ra),
			NOP,
		};

		auto reset_timer0 = []() {
			rcntInit();
			mem32_t v = 0;
			rcntWrite32<0x00>(RCNT0_COUNT, v);
			v = 0x81;
			rcntWrite32<0x00>(RCNT0_MODE, v);
			nextStartCounter = 0;
			nextDeltaCounter = 0x7FFFFFFF;
		};

		RunAndCompare(kProgPc, prog, {}, reset_timer0);
	}

	// Part C: LWC1/SWC1 round-trip including $f0 under both FPR slot formats + unaligned parity.
	{
		struct ScopedFpuFullMode
		{
			bool saved;
			ScopedFpuFullMode() : saved(EmuConfig.Cpu.Recompiler.fpuFullMode) {}
			~ScopedFpuFullMode()
			{
				EmuConfig.Cpu.Recompiler.fpuFullMode = saved;
				eeFprSyncSlotFormat();
			}
		} fpu_guard;

		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
			LWC1(0, 0x00, reg::a0),
			LWC1(1, 0x04, reg::a0),
			LWC1(7, 0x08, reg::a0),
			LWC1(31, 0x0C, reg::a0),
			SWC1(0, 0x10, reg::a0),
			SWC1(1, 0x14, reg::a0),
			SWC1(7, 0x18, reg::a0),
			SWC1(31, 0x1C, reg::a0),
			LWC1(0, 0x02, reg::a0),
			SWC1(7, 0x22, reg::a0),
			MFC0(reg::t1, kCp0Count),
			JR(reg::ra),
			NOP,
		};
		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x30)}};

		for (const bool full_mode : {false, true})
		{
			SCOPED_TRACE(full_mode ? "fpuFullMode=true" : "fpuFullMode=false");
			EmuConfig.Cpu.Recompiler.fpuFullMode = full_mode;
			eeFprSyncSlotFormat();
			ASSERT_EQ(g_eeFprSlotsRelocated, full_mode);

			const RunResult res = RunAndCompare(
				kProgPc, prog,
				[]() {
					memWrite32(kScratch + 0x00, 0x3F800000u);
					memWrite32(kScratch + 0x04, 0xC0200000u);
					memWrite32(kScratch + 0x08, 0x7F7FFFFFu);
					memWrite32(kScratch + 0x0C, 0xFF7FFFFFu);
					for (u32 off = 0x10; off < 0x30; off += 4)
						memWrite32(kScratch + off, 0xA5A5A5A5u);
				},
				{}, mem_win);

			EXPECT_EQ(res.cached_cold.FprWord(0), 0x3F800000u);
			EXPECT_EQ(res.cached_cold.FprWord(7), 0x7F7FFFFFu);
		}
	}

	EXPECT_GT(NoJITImprovements::GetTapeSpecializedOpCountForTest(), 0u);
}

TEST(EeInterpBlockCache, TapeAllBranchVariantsLinkAndDelaySlotExact)
{
	const ScopedInterpCacheEnv env;
	const u64 words_before = NoJITImprovements::GetBuiltWordCountForTest();
	const u64 classifies_before = NoJITImprovements::GetBuildClassifyCountForTest();

	// Part A: All 12 conditional branches (taken + not-taken, 64-bit SD[0]) + BC1T/BC1FL.
	{
		std::vector<u32> prog;
		auto push_taken = [&](u32 br, u32 delay = ADDIU(reg::t6, reg::t6, 1)) {
			prog.push_back(br);
			prog.push_back(delay);
			prog.push_back(ADDIU(reg::s7, reg::s7, 1));
		};
		auto push_nt = [&](u32 br, u32 delay = ADDIU(reg::t6, reg::t6, 1)) {
			prog.push_back(br);
			prog.push_back(delay);
			prog.push_back(ADDIU(reg::t7, reg::t7, 1));
		};
		auto push_likely_nt = [&](u32 br) {
			prog.push_back(br);
			prog.push_back(ADDIU(reg::s7, reg::s7, 1));
			prog.push_back(ADDIU(reg::t7, reg::t7, 1));
		};

		prog.push_back(MFC0(reg::t0, kCp0Count));
		// Delay slot mutates branch source reg t2 after condition evaluation.
		push_taken(BEQ(reg::t2, reg::s0, 2), DADDU(reg::t2, reg::t2, reg::s1));
		push_nt(BEQ(reg::s0, reg::s1, 2));
		push_taken(BNE(reg::s0, reg::s1, 2));
		push_nt(BNE(reg::s0, reg::s4, 2));
		push_taken(BLEZ(reg::s2, 2));
		push_taken(BLEZ(reg::zero, 2));
		push_nt(BLEZ(reg::s3, 2));
		push_taken(BGTZ(reg::s0, 2));
		push_taken(BGTZ(reg::s3, 2));
		push_nt(BGTZ(reg::s2, 2));
		push_nt(BGTZ(reg::zero, 2));
		push_taken(BLTZ(reg::s2, 2));
		push_nt(BLTZ(reg::s3, 2));
		push_nt(BLTZ(reg::zero, 2));
		push_taken(BGEZ(reg::s3, 2));
		push_taken(BGEZ(reg::zero, 2));
		push_nt(BGEZ(reg::s2, 2));

		push_taken(BEQL(reg::s0, reg::s4, 2));
		push_likely_nt(BEQL(reg::s0, reg::s1, 2));
		push_taken(BNEL(reg::s0, reg::s1, 2));
		push_likely_nt(BNEL(reg::s0, reg::s4, 2));
		push_taken(BLEZL(reg::s2, 2));
		push_likely_nt(BLEZL(reg::s3, 2));
		push_taken(BGTZL(reg::s0, 2));
		push_likely_nt(BGTZL(reg::s2, 2));
		push_taken(BLTZL(reg::s2, 2));
		push_likely_nt(BLTZL(reg::s3, 2));
		push_taken(BGEZL(reg::s3, 2));
		push_likely_nt(BGEZL(reg::s2, 2));

		// FPU branches with cached delay slots.
		push_nt(BC1T(2));
		push_taken(BC1FL(2));
		prog.push_back(C_EQ_S(0, 0));
		push_taken(BC1T(2));
		push_likely_nt(BC1FL(2));

		prog.push_back(MFC0(reg::t1, kCp0Count));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				cpuRegs.GPR.n.s0.UD[0] = 0x0000000100000000ULL;
				cpuRegs.GPR.n.s1.UD[0] = 0x0000000200000000ULL;
				cpuRegs.GPR.n.s2.UD[0] = 0xFFFFFFFF00000000ULL;
				cpuRegs.GPR.n.s3.UD[0] = 0x00000000FFFFFFFFULL;
				cpuRegs.GPR.n.s4.UD[0] = 0x0000000100000000ULL;
				cpuRegs.GPR.n.t2.UD[0] = 0x0000000100000000ULL;
				fpuRegs.fpr[0].SetWord(0x3F800000u);
				fpuRegs.fprc[31] = 0;
			});
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s7.UL[0], 0u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t2.UD[0], 0x0000000300000000ULL);
	}

	// Part B: J/JAL/JR/JALR (rd==rs, rd==0), BLTZAL/BGEZAL unconditional link + KSEG0 zero-ext.
	{
		constexpr u32 kKseg0Prog = 0x80012000u;
		auto At = [](u32 idx) { return kKseg0Prog + 4u * idx; };

		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Count),                    // 0
			LUI(reg::a0, kScratch >> 16),                // 1
			J(At(5)),                                    // 2
			ADDIU(reg::t6, reg::t6, 1),                  // 3
			ADDIU(reg::s7, reg::s7, 1),                  // 4
			JAL(At(8)),                                  // 5
			SD(reg::ra, 0x00, reg::a0),                  // 6: delay reads newly linked $ra
			ADDIU(reg::s7, reg::s7, 1),                  // 7
			LUI(reg::t9, At(13) >> 16),                  // 8
			ORI(reg::t9, reg::t9, At(13) & 0xFFFFu),     // 9
			JALR(reg::t9, reg::t9),                      // 10: rd == rs
			SD(reg::t9, 0x08, reg::a0),                  // 11: delay reads newly linked $t9
			ADDIU(reg::s7, reg::s7, 1),                  // 12
			LUI(reg::t8, At(18) >> 16),                  // 13
			ORI(reg::t8, reg::t8, At(18) & 0xFFFFu),     // 14
			JALR(reg::zero, reg::t8),                    // 15: rd == 0
			ADDIU(reg::t6, reg::t6, 2),                  // 16
			ADDIU(reg::s7, reg::s7, 1),                  // 17
			BLTZAL(reg::s2, Off(18, 21)),                // 18: taken
			SD(reg::ra, 0x10, reg::a0),                  // 19
			ADDIU(reg::s7, reg::s7, 1),                  // 20
			DADDU(reg::ra, reg::s2, reg::zero),          // 21
			BLTZAL(reg::s0, Off(22, 25)),                // 22: not taken, still links $ra
			SD(reg::ra, 0x18, reg::a0),                  // 23
			ADDIU(reg::t6, reg::t6, 4),                  // 24
			DADDU(reg::ra, reg::s2, reg::zero),          // 25
			BGEZAL(reg::s0, Off(26, 29)),                // 26: taken
			SD(reg::ra, 0x20, reg::a0),                  // 27
			ADDIU(reg::s7, reg::s7, 1),                  // 28
			DADDU(reg::ra, reg::s2, reg::zero),          // 29
			BGEZAL(reg::s2, Off(30, 33)),                // 30: not taken, still links $ra
			SD(reg::ra, 0x28, reg::a0),                  // 31
			ADDIU(reg::t6, reg::t6, 8),                  // 32
			MFC0(reg::t1, kCp0Count),                    // 33
			JR(reg::s5),                                 // 34
			NOP,                                         // 35
		};

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x30)}};
		const RunResult res = RunAndCompare(
			kKseg0Prog, prog,
			[]() {
				cpuRegs.GPR.n.s0.UD[0] = 0x0000000100000000ULL;
				cpuRegs.GPR.n.s2.UD[0] = 0xFFFFFFFF00000000ULL;
				cpuRegs.GPR.n.s5.UD[0] = static_cast<u64>(kParkingPc);
				cpuRegs.GPR.n.ra.UD[0] = 0xFFFFFFFF12345678ULL;
			},
			{}, mem_win);

		EXPECT_EQ(res.cached_cold.regs.GPR.n.s7.UL[0], 0u);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[0], 0u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t6.UL[0], 15u);
		EXPECT_EQ(memRead64(kScratch + 0x00), static_cast<u64>(At(7)));
		EXPECT_EQ(memRead64(kScratch + 0x08), static_cast<u64>(At(12)));
		EXPECT_EQ(memRead64(kScratch + 0x10), static_cast<u64>(At(20)));
		EXPECT_EQ(memRead64(kScratch + 0x18), static_cast<u64>(At(24)));
		EXPECT_EQ(memRead64(kScratch + 0x20), static_cast<u64>(At(28)));
		EXPECT_EQ(memRead64(kScratch + 0x28), static_cast<u64>(At(32)));
	}

	// Part C: Delay-slot TLB miss (Cause.BD == 1, EPC == branch_pc).
	{
		const std::vector<u32> tlb_handler = {
			MFC0(reg::k0, kCp0Epc),
			MFC0(reg::k1, kCp0Cause),
			SW(reg::k0, 0x00, reg::a0),
			SW(reg::k1, 0x04, reg::a0),
			BLTZ(reg::k1, Off(4, 8)),
			ADDIU(reg::k0, reg::k0, 4),
			J(kTlbVector + 4 * 9),
			NOP,
			ADDIU(reg::k0, reg::k0, 4),
			MTC0(reg::k0, kCp0Epc),
			ADDIU(reg::s6, reg::s6, 1),
			ERET,
		};
		const ScopedVectorHandler tlb_guard(kTlbVector, tlb_handler);

		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
			LUI(reg::a1, kUnmapped >> 16),
			BEQ(reg::zero, reg::zero, Off(3, 6)),
			LW(reg::v1, 0, reg::a1),
			ADDIU(reg::t7, reg::zero, 99),
			MFC0(reg::t1, kCp0Count),
			JR(reg::ra),
			NOP,
		};

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x10)}};
		const RunResult res = RunAndCompare(kProgPc, prog, {}, {}, mem_win);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s6.UL[0], 1u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t7.UL[0], 99u);
		EXPECT_EQ(memRead32(kScratch + 0x00), kProgPc + 12u);
		EXPECT_NE(memRead32(kScratch + 0x04) & 0x80000000u, 0u);
	}

	EXPECT_GT(NoJITImprovements::GetTapeSpecializedOpCountForTest(), 0u);
	// Building a block classifies each of its words once.
	const u64 words = NoJITImprovements::GetBuiltWordCountForTest() - words_before;
	EXPECT_GT(words, 0u);
	EXPECT_LE(NoJITImprovements::GetBuildClassifyCountForTest() - classifies_before, words);
}

TEST(EeInterpBlockCache, TapeSmcAndMidBlockGenericFallbackExact)
{
	const ScopedInterpCacheEnv env;

	// Part A: Hot specialized ops interleaved with cold generic ops + ADD overflow / SYSCALL ERET.
	{
		const std::vector<u32> common_handler = {
			MFC0(reg::k0, kCp0Epc),
			ADDIU(reg::k0, reg::k0, 4),
			MTC0(reg::k0, kCp0Epc),
			ADDIU(reg::s1, reg::s1, 1),
			ERET,
		};
		const ScopedVectorHandler common_guard(kCommonVector, common_handler);

		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
			ADDIU(reg::t2, reg::zero, 123),
			ADDIU(reg::t3, reg::zero, 11),
			MULT(reg::t2, reg::t3),
			MFLO(reg::t4),
			MFHI(reg::t5),
			DADDU(reg::t6, reg::t4, reg::t2),
			DIV(reg::t4, reg::t3),
			LWL(reg::v0, 0x03, reg::a0),
			LWR(reg::v0, 0x00, reg::a0),
			SWL(reg::v0, 0x0B, reg::a0),
			SWR(reg::v0, 0x08, reg::a0),
			LW(reg::v1, 0x08, reg::a0),
			ADD_S(6, 2, 4),
			SWC1(6, 0x10, reg::a0),
			PADDW(reg::s6, reg::s4, reg::s5),
			SQ(reg::s6, 0x20, reg::a0),
			LUI(reg::t7, 0x7FFFu),
			ORI(reg::t7, reg::t7, 0xFFFFu),
			ADDIU(reg::t8, reg::zero, 1),
			ADD(reg::t9, reg::t7, reg::t8),
			NOP,
			ADDIU(reg::s0, reg::zero, 77),
			SYSCALL_(0),
			ADDIU(reg::s0, reg::s0, 23),
			MFLO(reg::a1),
			MFHI(reg::a2),
			MFC0(reg::t1, kCp0Count),
			JR(reg::ra),
			NOP,
		};

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x40)}};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				memWrite32(kScratch + 0x00, 0x11223344u);
				memWrite32(kScratch + 0x04, 0x55667788u);
				memWrite32(kScratch + 0x08, 0xAABBCCDDu);
				memWrite32(kScratch + 0x0C, 0xEEFF0011u);
				fpuRegs.fpr[2].SetWord(0x3FC00000u);
				fpuRegs.fpr[4].SetWord(0x40200000u);
				cpuRegs.GPR.n.s4.UD[0] = 0x0001000200030004ULL;
				cpuRegs.GPR.n.s4.UD[1] = 0x0005000600070008ULL;
				cpuRegs.GPR.n.s5.UD[0] = 0x0000001000000020ULL;
				cpuRegs.GPR.n.s5.UD[1] = 0x0000003000000040ULL;
			},
			{}, mem_win);

		EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 2u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 100u);
		EXPECT_EQ(res.cached_cold.FprWord(6), 0x40800000u);
	}

	// Part B: Intra-block SMC via SB/SH/SW/SD/SQ/SWC1 patching ahead in body.
	{
		const u32 patched_sw = ADDIU(reg::s2, reg::zero, 33);
		const u32 patched_sd0 = ADDIU(reg::s3, reg::zero, 44);
		const u32 patched_sd1 = ADDIU(reg::s4, reg::zero, 55);
		const u32 patched_swc1 = ADDIU(reg::s5, reg::zero, 66);
		const u32 patched_sq0 = ADDIU(reg::s6, reg::zero, 70);
		const u32 patched_sq1 = ADDIU(reg::s6, reg::s6, 7);
		const u32 patched_sq2 = ADDIU(reg::s7, reg::zero, 80);
		const u32 patched_sq3 = ADDIU(reg::s7, reg::s7, 8);

		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Count),                    // 0
			LUI(reg::a0, kProgPc >> 16),                 // 1
			ADDIU(reg::t2, reg::zero, 42),               // 2
			SB(reg::t2, 5 * 4, reg::a0),                 // 3: SB patches insn 5 imm byte
			ADDIU(reg::t3, reg::zero, 0x1234),           // 4
			ADDIU(reg::s0, reg::zero, 1),                // 5
			SH(reg::t3, 8 * 4, reg::a0),                 // 6: SH patches insn 8 imm half
			LUI(reg::t4, patched_sw >> 16),              // 7
			ADDIU(reg::s1, reg::zero, 2),                // 8
			ORI(reg::t4, reg::t4, patched_sw & 0xFFFFu), // 9
			SW(reg::t4, 12 * 4, reg::a0),                // 10: SW patches insn 12
			NOP,                                         // 11
			ADDIU(reg::s2, reg::zero, 3),                // 12
			SD(reg::a1, 16 * 4, reg::a0),                // 13: SD patches insns 16..17
			SWC1(0, 20 * 4, reg::a0),                    // 14: SWC1 patches insn 20
			NOP,                                         // 15
			ADDIU(reg::s3, reg::zero, 4),                // 16
			ADDIU(reg::s4, reg::zero, 5),                // 17
			SQ(reg::a2, 24 * 4, reg::a0),                // 18: SQ patches insns 24..27
			NOP,                                         // 19
			ADDIU(reg::s5, reg::zero, 6),                // 20
			NOP,                                         // 21
			NOP,                                         // 22
			NOP,                                         // 23
			ADDIU(reg::s6, reg::zero, 7),                // 24
			ADDIU(reg::s6, reg::s6, 1),                  // 25
			ADDIU(reg::s7, reg::zero, 8),                // 26
			ADDIU(reg::s7, reg::s7, 1),                  // 27
			MFC0(reg::t1, kCp0Count),                    // 28
			JR(reg::ra),                                 // 29
			NOP,                                         // 30
		};

		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[&]() {
				cpuRegs.GPR.n.a1.UL[0] = patched_sd0;
				cpuRegs.GPR.n.a1.UL[1] = patched_sd1;
				cpuRegs.GPR.n.a2.UL[0] = patched_sq0;
				cpuRegs.GPR.n.a2.UL[1] = patched_sq1;
				cpuRegs.GPR.n.a2.UL[2] = patched_sq2;
				cpuRegs.GPR.n.a2.UL[3] = patched_sq3;
				fpuRegs.fpr[0].SetWord(patched_swc1);
			},
			[&]() { LoadWords(kProgPc, prog); });

		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 42u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 0x1234u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s2.UL[0], 33u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s3.UL[0], 44u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s4.UL[0], 55u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s5.UL[0], 66u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s6.UL[0], 77u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s7.UL[0], 88u);
	}

	// Part C: Delay-slot SMC (body store patches delay slot + delay-slot store patches target).
	{
		const u32 patched_target = ADDIU(reg::s1, reg::zero, 99);
		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Count),                        // 0
			LUI(reg::a0, kProgPc >> 16),                     // 1
			ADDIU(reg::t2, reg::zero, 51),                   // 2
			SB(reg::t2, 6 * 4, reg::a0),                     // 3: patches delay slot 6
			LUI(reg::t3, patched_target >> 16),              // 4
			BEQ(reg::zero, reg::zero, Off(5, 8)),            // 5
			ADDIU(reg::s0, reg::zero, 1),                    // 6: delay slot patched by SB
			ADDIU(reg::s7, reg::zero, 0x77),                 // 7: skipped
			ORI(reg::t3, reg::t3, patched_target & 0xFFFFu), // 8
			BEQ(reg::zero, reg::zero, Off(9, 12)),           // 9
			SW(reg::t3, 12 * 4, reg::a0),                    // 10: delay-slot SW patches target 12
			ADDIU(reg::s7, reg::zero, 0x77),                 // 11: skipped
			ADDIU(reg::s1, reg::zero, 2),                    // 12: target patched by delay slot
			MFC0(reg::t1, kCp0Count),                        // 13
			JR(reg::ra),                                     // 14
			NOP,                                             // 15
		};

		const RunResult res = RunAndCompare(
			kProgPc, prog, {},
			[&]() { LoadWords(kProgPc, prog); });

		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 51u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 99u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s7.UL[0], 0u);
	}

	EXPECT_GT(NoJITImprovements::GetTapeSpecializedOpCountForTest(), 0u);
}

TEST(EeInterpBlockCache, TapeLongBlockAndCop0SyscallExact)
{
	const ScopedInterpCacheEnv env;
	constexpr u32 kCp0Status = 12;

	// Part A: 96-insn straight-line sequence ending in JR exceeds old 64-op cap in one block.
	{
		std::vector<u32> prog;
		prog.reserve(100);
		prog.push_back(LUI(reg::a0, kScratch >> 16));
		for (u32 i = 0; i < 30; ++i)
		{
			prog.push_back(ADDIU(reg::t2, reg::t2, 3));
			prog.push_back(SQ(reg::t2, static_cast<s16>((i & 7u) * 16u), reg::a0));
			prog.push_back(LQ(reg::t3, static_cast<s16>((i & 7u) * 16u), reg::a0));
		}
		for (u32 i = 0; i < 5; ++i)
			prog.push_back(DADDU(reg::t4, reg::t4, reg::t3));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		LoadWords(kProgPc, prog);
		intCpu.Reset();
		const auto* const blk = NoJITImprovements::LookupOrBuildEEBlock(kProgPc);
		ASSERT_NE(blk, nullptr);
		EXPECT_EQ(blk->instruction_count, 97u);
		EXPECT_NE(blk->flags & NoJITImprovements::BLOCK_FLAG_ENDS_ISSUE_PATH, 0u);

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x80)}};
		const RunResult res = RunAndCompare(kProgPc, prog, {}, {}, mem_win);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t2.UL[0], 90u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t4.UL[0], 450u);
	}

	// Part B: Non-Config MFC0/MTC0 span a single SYSCALL block; MTC0(Config) still cuts.
	{
		const std::vector<u32> common_handler = {
			MFC0(reg::k0, kCp0Cause),
			MFC0(reg::k1, kCp0Status),
			MTC0(reg::k1, kCp0Status),
			MFC0(reg::k0, kCp0Epc),
			ADDIU(reg::k0, reg::k0, 4),
			MTC0(reg::k0, kCp0Epc),
			ADDIU(reg::s1, reg::s1, 1),
			ERET,
		};
		const ScopedVectorHandler common_guard(kCommonVector, common_handler);

		const std::vector<u32> prog = {
			MFC0(reg::t0, kCp0Cause),
			MFC0(reg::t2, kCp0Status),
			MTC0(reg::t2, kCp0Status),
			MFC0(reg::t3, kCp0Epc),
			MTC0(reg::t3, kCp0Epc),
			ADDIU(reg::s0, reg::zero, 10),
			SYSCALL_(0),
			// Flip Config.DIE 1 -> 0 -> 1; MTC0(Config) must end the block.
			ORI(reg::a0, reg::zero, kConfigBase),
			MTC0(reg::a0, kCp0Config),
			ADDIU(reg::s0, reg::s0, 5),
			BEQ(reg::zero, reg::zero, Off(10, 12)),
			ADDIU(reg::s0, reg::s0, 7),
			LUI(reg::a1, kConfigDie >> 16),
			ORI(reg::a1, reg::a1, kConfigBase),
			MTC0(reg::a1, kCp0Config),
			ADDIU(reg::s0, reg::s0, 3),
			JR(reg::ra),
			NOP,
		};

		LoadWords(kProgPc, prog);
		intCpu.Reset();
		const auto* const sys_blk = NoJITImprovements::LookupOrBuildEEBlock(kProgPc);
		ASSERT_NE(sys_blk, nullptr);
		EXPECT_EQ(sys_blk->instruction_count, 7u) << "non-Config COP0 must not split SYSCALL block";
		EXPECT_NE(sys_blk->flags & NoJITImprovements::BLOCK_FLAG_ENDS_ISSUE_PATH, 0u);

		const auto* const cfg_blk = NoJITImprovements::LookupOrBuildEEBlock(kProgPc + 7u * 4u);
		ASSERT_NE(cfg_blk, nullptr);
		EXPECT_EQ(cfg_blk->instruction_count, 2u) << "MTC0(Config) must still end block";
		EXPECT_EQ(cfg_blk->flags & NoJITImprovements::BLOCK_FLAG_ENDS_ISSUE_PATH, 0u);

		const RunResult res = RunAndCompare(kProgPc, prog);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 1u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 25u);
		EXPECT_EQ(res.cached_cold.regs.CP0.n.Config & kConfigDie, kConfigDie);
	}

	EXPECT_GT(NoJITImprovements::GetTapeSpecializedOpCountForTest(), 0u);
}

TEST(EeInterpBlockCache, TapeDirectAndFallthroughBlockChainingExact)
{
	const ScopedInterpCacheEnv env;
	constexpr u32 kPageBase = 0x00010FE8u; // 6 words before 0x00011000 page edge

	// Straight-line crosses 0x10FFC -> 0x11000, then loops via BNE/BEQ/BEQL/BNEL.
	const std::vector<u32> prog = {
		ADDIU(reg::s0, reg::zero, 6),          // 0: 0x10FE8
		ADDIU(reg::s1, reg::zero, 4),          // 1: 0x10FEC
		ADDIU(reg::t2, reg::t2, 1),            // 2: 0x10FF0 (page-edge loop head)
		ADDIU(reg::t3, reg::t3, 2),            // 3: 0x10FF4
		ADDU(reg::t4, reg::t2, reg::t3),       // 4: 0x10FF8
		ADDIU(reg::s1, reg::s1, -1),           // 5: 0x10FFC (last word on page)
		BNE(reg::s1, reg::zero, Off(6, 2)),    // 6: 0x11000 (back-edge 3x, fallthrough 1x)
		ADDIU(reg::t5, reg::t5, 1),            // 7: 0x11004
		// Inner loop: not-taken BEQ fallthrough + likely BEQL not-taken + BNEL taken/not-taken.
		BEQ(reg::s0, reg::zero, Off(8, 16)),   // 8: 0x11008 (not taken 6x)
		ADDIU(reg::t6, reg::t6, 3),            // 9: 0x1100C
		BEQL(reg::s0, reg::zero, Off(10, 16)), // 10: 0x11010 (likely not taken 6x)
		ADDIU(reg::s7, reg::s7, 1),            // 11: 0x11014 (nullified)
		ADDIU(reg::s0, reg::s0, -1),           // 12: 0x11018
		BNEL(reg::s0, reg::zero, Off(13, 8)),  // 13: 0x1101C (taken 5x, likely not taken 1x)
		ADDIU(reg::t7, reg::t7, 5),            // 14: 0x11020 (runs 5x, nullified on exit)
		ADDIU(reg::t8, reg::zero, 99),         // 15: 0x11024 (reached after BNEL not taken)
		MFC0(reg::t1, kCp0Count),              // 16: 0x11028
		JR(reg::ra),                           // 17: 0x1102C
		NOP,                                   // 18: 0x11030
	};

	for (const s8 rate : {static_cast<s8>(0), static_cast<s8>(1), static_cast<s8>(-1)})
	{
		SCOPED_TRACE(static_cast<int>(rate));
		EmuConfig.Speedhacks.EECycleRate = rate;
		EECycleRate::SyncToConfigured();

		const RunResult res = RunAndCompare(kPageBase, prog);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t2.UL[0], 4u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t6.UL[0], 18u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t7.UL[0], 25u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t8.UL[0], 99u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s7.UL[0], 0u);
	}

	EXPECT_GT(NoJITImprovements::GetTapeChainCountForTest(), 0u);
}

TEST(EeInterpBlockCache, TapeIndirectJrJalrPicAndPolymorphicChainingExact)
{
	const ScopedInterpCacheEnv env;

	// Part A: Monomorphic JAL/JR $ra leaf loop (1-entry PIC) + 4-target polymorphic JALR loop.
	{
		constexpr u32 kLeafPc = 0x00011000u;
		constexpr u32 kPoly0 = 0x00011100u;
		constexpr u32 kPoly1 = 0x00011120u;
		constexpr u32 kPoly2 = 0x00011140u;
		constexpr u32 kPoly3 = 0x00011160u;

		LoadWords(kLeafPc, {ADDIU(reg::v0, reg::v0, 7), JR(reg::ra), NOP});
		LoadWords(kPoly0, {ADDIU(reg::v1, reg::v1, 2), JR(reg::ra), NOP});
		LoadWords(kPoly1, {ADDIU(reg::v1, reg::v1, 3), JR(reg::ra), NOP});
		LoadWords(kPoly2, {ADDIU(reg::v1, reg::v1, 5), JR(reg::ra), NOP});
		LoadWords(kPoly3, {ADDIU(reg::v1, reg::v1, 11), JR(reg::ra), NOP});

		const std::vector<u32> prog = {
			DADDU(reg::s5, reg::ra, reg::zero),    // 0: save parking $ra
			LUI(reg::a0, kScratch >> 16),          // 1
			ADDIU(reg::s0, reg::zero, 16),         // 2: leaf loop count
			JAL(kLeafPc),                          // 3: monomorphic JAL -> JR $ra PIC
			ADDIU(reg::s0, reg::s0, -1),           // 4
			BNE(reg::s0, reg::zero, Off(5, 3)),    // 5
			NOP,                                   // 6
			ADDIU(reg::s1, reg::zero, 16),         // 7: polymorphic JALR count
			ANDI(reg::t2, reg::s1, 3u),            // 8: loop head
			SLL(reg::t2, reg::t2, 2),              // 9
			ADDU(reg::t3, reg::a0, reg::t2),       // 10
			LW(reg::t9, 0, reg::t3),               // 11
			JALR(reg::ra, reg::t9),                // 12: 4-target polymorphic JALR
			ADDIU(reg::s1, reg::s1, -1),           // 13
			BNE(reg::s1, reg::zero, Off(14, 8)),   // 14
			NOP,                                   // 15
			JR(reg::s5),                           // 16
			NOP,                                   // 17
		};

		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				memWrite32(kScratch + 0x00, kPoly0);
				memWrite32(kScratch + 0x04, kPoly1);
				memWrite32(kScratch + 0x08, kPoly2);
				memWrite32(kScratch + 0x0C, kPoly3);
			});
		EXPECT_EQ(res.cached_cold.regs.GPR.n.v0.UL[0], 112u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.v1.UL[0], 84u);
	}

	// Part B: Mid-run SMC patches an indirect JR target; stale taken_link must reject via page_gen.
	{
		constexpr u32 kTargetPc = 0x00012000u;
		const u32 orig_word = ADDIU(reg::v0, reg::v0, 10);
		const u32 patched_word = ADDIU(reg::v0, reg::v0, 50);
		const std::vector<u32> target_prog = {orig_word, JR(reg::ra), NOP};

		const std::vector<u32> prog = {
			DADDU(reg::s5, reg::ra, reg::zero),              // 0
			LUI(reg::a0, kTargetPc >> 16),                   // 1
			ORI(reg::a0, reg::a0, kTargetPc & 0xFFFFu),      // 2
			LUI(reg::t2, patched_word >> 16),                // 3
			ORI(reg::t2, reg::t2, patched_word & 0xFFFFu),   // 4
			ADDIU(reg::s0, reg::zero, 2),                    // 5
			JALR(reg::ra, reg::a0),                          // 6: iter 1 warms PIC, iter 2 sees SMC
			NOP,                                             // 7
			SW(reg::t2, 0, reg::a0),                         // 8: patches kTargetPc
			ADDIU(reg::s0, reg::s0, -1),                     // 9
			BNE(reg::s0, reg::zero, Off(10, 6)),             // 10
			NOP,                                             // 11
			JR(reg::s5),                                     // 12
			NOP,                                             // 13
		};

		const RunResult res = RunAndCompare(
			kProgPc, prog, {},
			[&]() { LoadWords(kTargetPc, target_prog); });
		EXPECT_EQ(res.cached_cold.regs.GPR.n.v0.UL[0], 60u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.v0.UL[0], 60u);
	}

	EXPECT_GT(NoJITImprovements::GetTapeChainCountForTest(), 0u);
}

TEST(EeInterpBlockCache, TapePairLoadStoreFusionHazardPageEdgeAndSmcExact)
{
	const ScopedInterpCacheEnv env;

	// Part A: All 6 contiguous pairs, base-reg hazards, $zero dest, unaligned FPU, both FPR formats.
	{
		struct ScopedFpuFullMode
		{
			bool saved;
			ScopedFpuFullMode() : saved(EmuConfig.Cpu.Recompiler.fpuFullMode) {}
			~ScopedFpuFullMode()
			{
				EmuConfig.Cpu.Recompiler.fpuFullMode = saved;
				eeFprSyncSlotFormat();
			}
		} fpu_guard;

		const std::vector<u32> prog = {
			LUI(reg::a0, kScratch >> 16),
			// All 6 contiguous pairs: SQ+SQ, LQ+LQ, SD+SD, LD+LD, SWC1+SWC1, LWC1+LWC1.
			SQ(reg::t0, 0x00, reg::a0),
			SQ(reg::t1, 0x10, reg::a0),
			LQ(reg::t2, 0x00, reg::a0),
			LQ(reg::t3, 0x10, reg::a0),
			SD(reg::t0, 0x20, reg::a0),
			SD(reg::t1, 0x28, reg::a0),
			LD(reg::t4, 0x20, reg::a0),
			LD(reg::t5, 0x28, reg::a0),
			SWC1(0, 0x30, reg::a0),
			SWC1(1, 0x34, reg::a0),
			LWC1(2, 0x30, reg::a0),
			LWC1(3, 0x34, reg::a0),
			// Base-reg hazard: first load overwrites base register before second load.
			LQ(reg::s0, 0x00, reg::s0),
			LQ(reg::s1, 0x10, reg::s0),
			LD(reg::s2, 0x00, reg::s2),
			LD(reg::s3, 0x08, reg::s2),
			// $zero destination in pair.
			LQ(reg::zero, 0x00, reg::a0),
			LQ(reg::t6, 0x10, reg::a0),
			LD(reg::zero, 0x20, reg::a0),
			LD(reg::t7, 0x28, reg::a0),
			// Unaligned LWC1+LWC1 / SWC1+SWC1 skip parity (both op1 and op2 unaligned).
			LWC1(4, 0x30, reg::a0),
			LWC1(5, 0x32, reg::a0),
			LWC1(6, 0x32, reg::a0),
			LWC1(7, 0x34, reg::a0),
			SWC1(0, 0x38, reg::a0),
			SWC1(1, 0x3A, reg::a0),
			SWC1(0, 0x3E, reg::a0),
			SWC1(1, 0x3C, reg::a0),
			JR(reg::ra),
			NOP,
		};

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0xC0)}};
		for (const bool full_mode : {false, true})
		{
			SCOPED_TRACE(full_mode ? "fpuFullMode=true" : "fpuFullMode=false");
			EmuConfig.Cpu.Recompiler.fpuFullMode = full_mode;
			eeFprSyncSlotFormat();
			ASSERT_EQ(g_eeFprSlotsRelocated, full_mode);

			const RunResult res = RunAndCompare(
				kProgPc, prog,
				[]() {
					for (u32 off = 0; off < 0xC0; off += 4)
						memWrite32(kScratch + off, 0x5A5A5A5Au);
					// Hazard pointers: [kScratch+0x40] -> kScratch+0x60; [kScratch+0x80] -> kScratch+0x90.
					memWrite64(kScratch + 0x40, kScratch + 0x60);
					memWrite64(kScratch + 0x48, 0x1111111111111111ULL);
					memWrite64(kScratch + 0x70, 0xAAAABBBBCCCCDDDDULL);
					memWrite64(kScratch + 0x78, 0x123456789ABCDEF0ULL);
					memWrite64(kScratch + 0x80, kScratch + 0x90);
					memWrite64(kScratch + 0x98, 0xFEEDFACECAFEBABEULL);

					cpuRegs.GPR.n.t0.UD[0] = 0x0123456789ABCDEFULL;
					cpuRegs.GPR.n.t0.UD[1] = 0xFEDCBA9876543210ULL;
					cpuRegs.GPR.n.t1.UD[0] = 0x1122334455667788ULL;
					cpuRegs.GPR.n.t1.UD[1] = 0x99AABBCCDDEEFF00ULL;
					cpuRegs.GPR.n.s0.UD[0] = kScratch + 0x40;
					cpuRegs.GPR.n.s2.UD[0] = kScratch + 0x80;
					fpuRegs.fpr[0].SetWord(0x3F800000u);
					fpuRegs.fpr[1].SetWord(0x7F7FFFFFu);
					fpuRegs.fpr[5].SetWord(0x41200000u);
					fpuRegs.fpr[6].SetWord(0xC0800000u);
				},
				{}, mem_win);

			EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UD[0], 0xAAAABBBBCCCCDDDDULL);
			EXPECT_EQ(res.cached_cold.regs.GPR.n.s3.UD[0], 0xFEEDFACECAFEBABEULL);
			EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[0], 0u);
			EXPECT_EQ(res.cached_cold.FprWord(2), 0x3F800000u);
			EXPECT_EQ(res.cached_cold.FprWord(3), 0x7F7FFFFFu);
			EXPECT_EQ(res.cached_cold.FprWord(5), 0x41200000u);
			EXPECT_EQ(res.cached_cold.FprWord(6), 0xC0800000u);
		}
		EXPECT_GE(NoJITImprovements::GetTapeFusedOpCountForTest(), 6u);
	}

	// Part B: Page-crossing pairs + TLB miss on op2 of a pair (exact EPC == op2_pc).
	{
		constexpr u32 kCrossBase = 0x00020000u;
		constexpr u32 kFaultBase = 0x00080000u;

		struct ScopedUnmapHighPage
		{
			ScopedUnmapHighPage() { vtlb_VMapUnmap(kFaultBase + 0x1000u, 0x1000u); }
			~ScopedUnmapHighPage() { vtlb_VMap(kFaultBase + 0x1000u, kFaultBase + 0x1000u, 0x1000u); }
		} unmap_guard;

		// Record EPC and BadVAddr for each TLB miss into kScratch + s6*8.
		const std::vector<u32> tlb_handler = {
			MFC0(reg::k0, kCp0Epc),
			MFC0(reg::k1, 8), // BadVAddr
			SLL(reg::v0, reg::s6, 3),
			ADDU(reg::v0, reg::a0, reg::v0),
			SW(reg::k0, 0x00, reg::v0),
			SW(reg::k1, 0x04, reg::v0),
			ADDIU(reg::k0, reg::k0, 4),
			MTC0(reg::k0, kCp0Epc),
			ADDIU(reg::s6, reg::s6, 1),
			ERET,
		};
		const ScopedVectorHandler tlb_guard(kTlbVector, tlb_handler);

		const std::vector<u32> prog = {
			LUI(reg::a0, kScratch >> 16),          // 0
			LUI(reg::a1, kCrossBase >> 16),        // 1
			LUI(reg::a2, kFaultBase >> 16),        // 2
			// Valid page-crossing pairs across 0x20FF0/0x20FF8/0x20FFC -> 0x21000.
			SQ(reg::t0, 0x0FF0, reg::a1),          // 3
			SQ(reg::t1, 0x1000, reg::a1),          // 4
			LQ(reg::t2, 0x0FF0, reg::a1),          // 5
			LQ(reg::t3, 0x1000, reg::a1),          // 6
			SD(reg::t0, 0x0FF8, reg::a1),          // 7
			SD(reg::t1, 0x1000, reg::a1),          // 8
			LD(reg::t4, 0x0FF8, reg::a1),          // 9
			LD(reg::t5, 0x1000, reg::a1),          // 10
			SWC1(0, 0x0FFC, reg::a1),              // 11
			SWC1(1, 0x1000, reg::a1),              // 12
			LWC1(2, 0x0FFC, reg::a1),              // 13
			LWC1(3, 0x1000, reg::a1),              // 14
			// TLB miss on op2 of LQ+LQ (idx 16), LD+LD (idx 18), LWC1+LWC1 (idx 20).
			LQ(reg::s0, 0x0FF0, reg::a2),          // 15 (mapped)
			LQ(reg::s1, 0x1000, reg::a2),          // 16 (unmapped -> EPC == kProgPc + 16*4)
			LD(reg::s2, 0x0FF8, reg::a2),          // 17 (mapped)
			LD(reg::s3, 0x1000, reg::a2),          // 18 (unmapped -> EPC == kProgPc + 18*4)
			LWC1(4, 0x0FFC, reg::a2),              // 19 (mapped)
			LWC1(5, 0x1000, reg::a2),              // 20 (unmapped -> EPC == kProgPc + 20*4)
			JR(reg::ra),                           // 21
			NOP,                                   // 22
		};

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x30)}};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				memWrite64(kFaultBase + 0x0FF0, 0x1111222233334444ULL);
				memWrite64(kFaultBase + 0x0FF8, 0x5555666677778888ULL);
				cpuRegs.GPR.n.t0.UD[0] = 0xCAFEBABEDEADBEEFULL;
				cpuRegs.GPR.n.t0.UD[1] = 0x0102030405060708ULL;
				cpuRegs.GPR.n.t1.UD[0] = 0x89ABCDEF01234567ULL;
				cpuRegs.GPR.n.t1.UD[1] = 0x1020304050607080ULL;
				fpuRegs.fpr[0].SetWord(0x3F800000u);
				fpuRegs.fpr[1].SetWord(0x40000000u);
			},
			{}, mem_win);

		EXPECT_EQ(res.cached_cold.regs.GPR.n.s6.UL[0], 3u);
		EXPECT_EQ(memRead32(kScratch + 0x00), kProgPc + 16u * 4u);
		EXPECT_EQ(memRead32(kScratch + 0x04), kFaultBase + 0x1000u);
		EXPECT_EQ(memRead32(kScratch + 0x08), kProgPc + 18u * 4u);
		EXPECT_EQ(memRead32(kScratch + 0x0C), kFaultBase + 0x1000u);
		EXPECT_EQ(memRead32(kScratch + 0x10), kProgPc + 20u * 4u);
		EXPECT_EQ(memRead32(kScratch + 0x14), kFaultBase + 0x1000u);
	}

	// Part C: Intra-pair SMC where store #1 overwrites store #2 in the same code page.
	{
		const u32 patch_sq_op2 = ADDIU(reg::s0, reg::zero, 77);
		const u32 patch_sd_op2 = ADDIU(reg::s1, reg::zero, 88);

		const std::vector<u32> prog = {
			LUI(reg::a0, kProgPc >> 16),          // 0
			ADDIU(reg::a1, reg::a0, 0x10),        // 1: 16-byte aligned addr of idx 4
			ADDIU(reg::a2, reg::a0, 0x20),        // 2: 8-byte aligned addr of idx 8
			NOP,                                  // 3
			// idx 4..5 (0x10..0x17): contiguous SQ+SQ where op1 overwrites op2!
			SQ(reg::t2, 0x00, reg::a1),           // 4: overwrites idx 4..7 (op2 -> ADDIU s0, 77)
			SQ(reg::t3, 0x10, reg::a1),           // 5: must NOT run as SQ
			NOP,                                  // 6
			NOP,                                  // 7
			// idx 8..9 (0x20..0x27): contiguous SD+SD where op1 overwrites op2!
			SD(reg::t4, 0x00, reg::a2),           // 8: overwrites idx 8..9 (op2 -> ADDIU s1, 88)
			SD(reg::t5, 0x08, reg::a2),           // 9: must NOT run as SD
			NOP,                                  // 10
			NOP,                                  // 11
			JR(reg::ra),                          // 12
			NOP,                                  // 13
		};

		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[&]() {
				cpuRegs.GPR.n.t2.UL[0] = prog[4];
				cpuRegs.GPR.n.t2.UL[1] = patch_sq_op2;
				cpuRegs.GPR.n.t2.UL[2] = NOP;
				cpuRegs.GPR.n.t2.UL[3] = NOP;
				cpuRegs.GPR.n.t3.UD[0] = 0xDEADBEEFDEADBEEFULL;
				cpuRegs.GPR.n.t4.UL[0] = prog[8];
				cpuRegs.GPR.n.t4.UL[1] = patch_sd_op2;
				cpuRegs.GPR.n.t5.UD[0] = 0xBAD0BAD0BAD0BAD0ULL;
			},
			[&]() { LoadWords(kProgPc, prog); });

		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 77u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 88u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.s0.UL[0], 77u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.s1.UL[0], 88u);
	}
}

TEST(EeInterpBlockCache, TapeLoadStoreRunsExact)
{
	const ScopedInterpCacheEnv env;

	// Part A: runs of all six ops, LW/SW runs of two, a load into the base, a load into $zero.
	{
		const std::vector<u32> prog = {
			LUI(reg::a0, kScratch >> 16),
			SW(reg::t0, 0x00, reg::a0),
			SW(reg::t1, 0x04, reg::a0),
			SW(reg::t2, 0x08, reg::a0),
			SW(reg::t3, 0x0C, reg::a0),
			LW(reg::s0, 0x00, reg::a0),
			LW(reg::s1, 0x04, reg::a0),
			LW(reg::s0, 0x08, reg::a0),
			LW(reg::s2, 0x0C, reg::a0),
			SW(reg::t1, 0x10, reg::a0),
			SW(reg::t0, 0x14, reg::a0),
			LW(reg::s3, 0x10, reg::a0),
			LW(reg::s4, 0x14, reg::a0),
			SD(reg::t0, 0x20, reg::a0),
			SD(reg::t1, 0x28, reg::a0),
			SD(reg::t2, 0x30, reg::a0),
			LD(reg::s5, 0x20, reg::a0),
			LD(reg::s6, 0x28, reg::a0),
			LD(reg::s7, 0x30, reg::a0),
			// LQ and SQ drop the low four address bits, so offsets from 0x48 land at 0x40.
			SQ(reg::t0, 0x48, reg::a0),
			SQ(reg::t1, 0x58, reg::a0),
			SQ(reg::t2, 0x68, reg::a0),
			LQ(reg::v0, 0x40, reg::a0),
			LQ(reg::v1, 0x50, reg::a0),
			LQ(reg::a1, 0x60, reg::a0),
			// The second load replaces the base, so the next two read through the new one.
			LW(reg::t4, 0x80, reg::a2),
			LW(reg::a2, 0x84, reg::a2),
			LW(reg::t5, 0x88, reg::a2),
			LW(reg::t6, 0x8C, reg::a2),
			LW(reg::t7, 0xA0, reg::a0),
			LW(reg::zero, 0xA4, reg::a0),
			LW(reg::t8, 0xA8, reg::a0),
			LW(reg::t9, 0xAC, reg::a0),
			SW(reg::t3, -0x08, reg::a3),
			SW(reg::t2, -0x04, reg::a3),
			SW(reg::t1, 0x00, reg::a3),
			JR(reg::ra),
			NOP,
		};

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x200)}};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				for (u32 off = 0; off < 0x200; off += 4)
					memWrite32(kScratch + off, 0x80000000u | (off * 0x01010101u));
				memWrite32(kScratch + 0x184, kScratch + 0x40);
				cpuRegs.GPR.n.t0.UD[0] = 0x0123456789ABCDEFULL;
				cpuRegs.GPR.n.t0.UD[1] = 0xFEDCBA9876543210ULL;
				cpuRegs.GPR.n.t1.UD[0] = 0x11223344A5667788ULL;
				cpuRegs.GPR.n.t1.UD[1] = 0x99AABBCCDDEEFF00ULL;
				cpuRegs.GPR.n.t2.UD[0] = 0x0F0E0D0CFB0A0908ULL;
				cpuRegs.GPR.n.t2.UD[1] = 0x0706050403020100ULL;
				cpuRegs.GPR.n.t3.UD[0] = 0x00000000C0DEC0DEULL;
				cpuRegs.GPR.n.a2.UD[0] = kScratch + 0x100;
				cpuRegs.GPR.n.a3.UD[0] = kScratch + 0x1F0;
			},
			{}, mem_win);

		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UD[0], 0xFFFFFFFFFB0A0908ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.a2.UL[0], kScratch + 0x40);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.a1.UD[1], 0x0706050403020100ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[0], 0u);
		EXPECT_GE(NoJITImprovements::GetTapeRunOpCountForTest(), 12u);
	}

	// Part B: a run across a page edge, and runs whose later elements miss the TLB (exact EPC).
	{
		constexpr u32 kCrossBase = 0x00020000u;
		constexpr u32 kFaultBase = 0x00080000u;

		struct ScopedUnmapHighPage
		{
			ScopedUnmapHighPage() { vtlb_VMapUnmap(kFaultBase + 0x1000u, 0x1000u); }
			~ScopedUnmapHighPage() { vtlb_VMap(kFaultBase + 0x1000u, kFaultBase + 0x1000u, 0x1000u); }
		} unmap_guard;

		const std::vector<u32> tlb_handler = {
			MFC0(reg::k0, kCp0Epc),
			MFC0(reg::k1, 8), // BadVAddr
			SLL(reg::v0, reg::s6, 3),
			ADDU(reg::v0, reg::a0, reg::v0),
			SW(reg::k0, 0x00, reg::v0),
			SW(reg::k1, 0x04, reg::v0),
			ADDIU(reg::k0, reg::k0, 4),
			MTC0(reg::k0, kCp0Epc),
			ADDIU(reg::s6, reg::s6, 1),
			ERET,
		};
		const ScopedVectorHandler tlb_guard(kTlbVector, tlb_handler);

		const std::vector<u32> prog = {
			LUI(reg::a0, kScratch >> 16),          // 0
			LUI(reg::a1, kCrossBase >> 16),        // 1
			LUI(reg::a2, kFaultBase >> 16),        // 2
			SW(reg::t0, 0x0FF8, reg::a1),          // 3
			SW(reg::t1, 0x0FFC, reg::a1),          // 4
			SW(reg::t2, 0x1000, reg::a1),          // 5
			LW(reg::s0, 0x0FF8, reg::a1),          // 6
			LW(reg::s1, 0x0FFC, reg::a1),          // 7
			LW(reg::s2, 0x1000, reg::a1),          // 8
			LD(reg::s3, 0x0FF8, reg::a2),          // 9 (mapped)
			LD(reg::s4, 0x1000, reg::a2),          // 10 (unmapped -> EPC == kProgPc + 10*4)
			LD(reg::s5, 0x1008, reg::a2),          // 11 (unmapped -> EPC == kProgPc + 11*4)
			SQ(reg::t0, 0x0FE0, reg::a2),          // 12 (mapped)
			SQ(reg::t1, 0x0FF0, reg::a2),          // 13 (mapped)
			SQ(reg::t2, 0x1000, reg::a2),          // 14 (unmapped -> EPC == kProgPc + 14*4)
			JR(reg::ra),                           // 15
			NOP,                                   // 16
		};

		const std::vector<MemWindow> mem_win = {
			{kScratch, std::vector<u8>(0x30)}, {kFaultBase + 0x0FE0u, std::vector<u8>(0x20)}};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				memWrite64(kFaultBase + 0x0FF8, 0x5555666677778888ULL);
				cpuRegs.GPR.n.t0.UD[0] = 0xCAFEBABEDEADBEEFULL;
				cpuRegs.GPR.n.t0.UD[1] = 0x0102030405060708ULL;
				cpuRegs.GPR.n.t1.UD[0] = 0x89ABCDEF01234567ULL;
				cpuRegs.GPR.n.t1.UD[1] = 0x1020304050607080ULL;
				cpuRegs.GPR.n.t2.UD[0] = 0x00000000F00DF00DULL;
			},
			{}, mem_win);

		EXPECT_EQ(res.cached_cold.regs.GPR.n.s2.UD[0], 0xFFFFFFFFF00DF00DULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s3.UD[0], 0x5555666677778888ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s6.UL[0], 3u);
		EXPECT_EQ(memRead32(kScratch + 0x00), kProgPc + 10u * 4u);
		EXPECT_EQ(memRead32(kScratch + 0x04), kFaultBase + 0x1000u);
		EXPECT_EQ(memRead32(kScratch + 0x08), kProgPc + 11u * 4u);
		EXPECT_EQ(memRead32(kScratch + 0x0C), kFaultBase + 0x1008u);
		EXPECT_EQ(memRead32(kScratch + 0x10), kProgPc + 14u * 4u);
		EXPECT_EQ(memRead32(kScratch + 0x14), kFaultBase + 0x1000u);
	}

	// Part C: the run's first store rewrites its third element and the instruction after it.
	{
		const u32 patch_third = ADDIU(reg::s0, reg::zero, 77);
		const u32 patch_after = ADDIU(reg::s1, reg::zero, 88);

		const std::vector<u32> prog = {
			LUI(reg::a0, kProgPc >> 16),          // 0
			ADDIU(reg::a1, reg::a0, 0x10),        // 1: address of idx 4
			NOP,                                  // 2
			NOP,                                  // 3
			SW(reg::t2, 0x08, reg::a1),           // 4: idx 6 -> ADDIU s0, 77
			SW(reg::t3, 0x0C, reg::a1),           // 5: idx 7 -> ADDIU s1, 88
			SW(reg::t4, 0x10, reg::a1),           // 6: must NOT run as SW
			NOP,                                  // 7
			NOP,                                  // 8
			JR(reg::ra),                          // 9
			NOP,                                  // 10
		};

		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[&]() {
				cpuRegs.GPR.n.t2.UL[0] = patch_third;
				cpuRegs.GPR.n.t3.UL[0] = patch_after;
				cpuRegs.GPR.n.t4.UL[0] = 0xDEADBEEFu;
			},
			[&]() { LoadWords(kProgPc, prog); });

		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 77u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 88u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.s0.UL[0], 77u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.s1.UL[0], 88u);
	}
}

TEST(EeInterpBlockCache, TapeLi32NopElisionAndMtc1Mfc0Exact)
{
	const ScopedInterpCacheEnv env;
	constexpr u32 kCp0Status = 12;

	// Part A: LUI+ORI / LUI+ADDIU (with negative borrow), NOP/SYNC/PREF & delay-NOP elision,
	// MFC0 (Status/EPC/Cause/Count with rt==0 and rt!=0), and mid-block ADD overflow EPC parity.
	{
		const std::vector<u32> common_handler = {
			MFC0(reg::k0, kCp0Epc),
			SW(reg::k0, 0x00, reg::a0),
			ADDIU(reg::k0, reg::k0, 4),
			MTC0(reg::k0, kCp0Epc),
			ADDIU(reg::s1, reg::s1, 1),
			ERET,
		};
		const ScopedVectorHandler common_guard(kCommonVector, common_handler);

		const std::vector<u32> prog = {
			LUI(reg::a0, kScratch >> 16),                // 0
			NOP,                                         // 1: body NOP elision
			SYNC,                                        // 2: body SYNC elision
			PREF(0, 0, reg::a0),                         // 3: body PREF elision
			LUI(reg::t2, 0x1234u),                       // 4: LUI+ORI positive
			ORI(reg::t2, reg::t2, 0x5678u),              // 5
			LUI(reg::t3, 0x8001u),                       // 6: LUI+ORI sign-extended
			ORI(reg::t3, reg::t3, 0xBEEFu),              // 7
			LUI(reg::t4, 0x1234u),                       // 8: LUI+ADDIU negative borrow
			ADDIU(reg::t4, reg::t4, -4),                 // 9
			LUI(reg::t5, 0x8000u),                       // 10: LUI+ADDIU 0x80000000 - 4 = 0x7FFFFFFC
			ADDIU(reg::t5, reg::t5, -4),                 // 11
			LUI(reg::t6, 0x1111u),                       // 12: different dest reg -> no destructive fuse
			ORI(reg::t7, reg::t6, 0x2222u),              // 13
			// Delay-slot NOP elision: taken BEQ, not-taken BNE, likely not-taken BEQL.
			BEQ(reg::zero, reg::zero, Off(14, 17)),      // 14
			NOP,                                         // 15: taken delay NOP
			ADDIU(reg::s7, reg::s7, 1),                  // 16: skipped
			BNE(reg::zero, reg::zero, Off(17, 20)),      // 17
			NOP,                                         // 18: not-taken delay NOP
			BEQL(reg::t2, reg::zero, Off(19, 22)),       // 19
			NOP,                                         // 20: likely not-taken delay NOP
			// MFC0: Status, EPC, Cause, Count (rt == 0 and rt != 0).
			MFC0(reg::s2, kCp0Status),                   // 21
			MFC0(reg::s3, kCp0Epc),                      // 22
			MFC0(reg::s4, kCp0Cause),                    // 23
			MFC0(reg::zero, kCp0Count),                  // 24: rt==0 still advances Count
			MFC0(reg::s5, kCp0Count),                    // 25
			// Mid-block ADD overflow AFTER elided NOPs and fused LUI+ADDIU -> exact EPC!
			NOP,                                         // 26
			SYNC,                                        // 27
			LUI(reg::t8, 0x8000u),                       // 28: 0x80000000 + (-1) = 0x7FFFFFFF
			ADDIU(reg::t8, reg::t8, -1),                 // 29
			NOP,                                         // 30
			ADDIU(reg::t9, reg::zero, 1),                // 31
			ADD(reg::v0, reg::t8, reg::t9),              // 32: overflows -> EPC == kProgPc + 33*4
			NOP,                                         // 33: skipped by common_handler EPC += 4
			ADDIU(reg::s0, reg::zero, 55),               // 34
			JR(reg::ra),                                 // 35
			NOP,                                         // 36
		};

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x10)}};
		const RunResult res = RunAndCompare(kProgPc, prog, {}, {}, mem_win);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t2.UD[0], 0x0000000012345678ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t3.UD[0], 0xFFFFFFFF8001BEEFULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t4.UD[0], 0x000000001233FFFCULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t5.UD[0], 0x000000007FFFFFFCULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t6.UD[0], 0x0000000011110000ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.t7.UD[0], 0x0000000011112222ULL);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 1u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 55u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s7.UL[0], 0u);
		EXPECT_EQ(memRead32(kScratch + 0x00), kProgPc + 33u * 4u);
	}

	// Part B: MTC1 / MFC1 under both fpuFullMode = false and true (including $f0 and $zero).
	{
		struct ScopedFpuFullMode
		{
			bool saved;
			ScopedFpuFullMode() : saved(EmuConfig.Cpu.Recompiler.fpuFullMode) {}
			~ScopedFpuFullMode()
			{
				EmuConfig.Cpu.Recompiler.fpuFullMode = saved;
				eeFprSyncSlotFormat();
			}
		} fpu_guard;

		const std::vector<u32> prog = {
			MTC1(reg::t0, 0),
			MTC1(reg::t1, 7),
			MTC1(reg::t2, 31),
			MFC1(reg::v0, 0),
			MFC1(reg::v1, 7),
			MFC1(reg::a1, 31),
			MFC1(reg::zero, 0),
			JR(reg::ra),
			NOP,
		};

		for (const bool full_mode : {false, true})
		{
			SCOPED_TRACE(full_mode ? "fpuFullMode=true" : "fpuFullMode=false");
			EmuConfig.Cpu.Recompiler.fpuFullMode = full_mode;
			eeFprSyncSlotFormat();
			ASSERT_EQ(g_eeFprSlotsRelocated, full_mode);

			const RunResult res = RunAndCompare(
				kProgPc, prog,
				[]() {
					cpuRegs.GPR.n.t0.UD[0] = 0x00000000C0200000ULL;
					cpuRegs.GPR.n.t1.UD[0] = 0x000000007F7FFFFFULL;
					cpuRegs.GPR.n.t2.UD[0] = 0x00000000FF7FFFFFULL;
				});

			EXPECT_EQ(res.cached_cold.FprWord(0), 0xC0200000u);
			EXPECT_EQ(res.cached_cold.FprWord(7), 0x7F7FFFFFu);
			EXPECT_EQ(res.cached_cold.FprWord(31), 0xFF7FFFFFu);
			EXPECT_EQ(res.cached_cold.regs.GPR.n.v0.UD[0], 0xFFFFFFFFC0200000ULL);
			EXPECT_EQ(res.cached_cold.regs.GPR.n.v1.UD[0], 0x000000007F7FFFFFULL);
			EXPECT_EQ(res.cached_cold.regs.GPR.n.a1.UD[0], 0xFFFFFFFFFF7FFFFFULL);
			EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[0], 0u);
		}
	}

	EXPECT_GT(NoJITImprovements::GetTapeFusedOpCountForTest(), 0u);
}

TEST(EeInterpBlockCache, TapeSharedHashLinksAndWaitLoopExact)
{
	const ScopedInterpCacheEnv env;

	// Part A: taken_link between blocks whose pcs share GetCacheIndex (0x10100 and 0x110110).
	{
		constexpr u32 kBlockB = 0x10100u;
		constexpr u32 kBlockC = kBlockB ^ 0x100010u; // identical ((pc >> 2) ^ (pc >> 18)) & 0xFFFF
		const std::vector<u32> main_prog = {
			ADDIU(reg::t0, reg::zero, 4),          // 0: 0x10000
			ADDIU(reg::t1, reg::zero, 2),          // 1: 0x10004 (evict trigger iter)
			ADDIU(reg::s0, reg::zero, 0),          // 2: 0x10008
			ADDIU(reg::s1, reg::zero, 0),          // 3: 0x1000C
			BEQ(reg::t0, reg::zero, Off(4, 8)),    // 4: 0x10010 (loop_head)
			NOP,                                   // 5: 0x10014
			J(kBlockB),                            // 6: 0x10018 (caches taken_link -> kBlockB)
			ADDIU(reg::t0, reg::t0, -1),           // 7: 0x1001C
			MFC0(reg::t7, kCp0Count),              // 8: 0x10020 (done)
			JR(reg::ra),                           // 9: 0x10024
			NOP,                                   // 10: 0x10028
		};
		const std::vector<u32> block_b = {
			ADDIU(reg::s0, reg::s0, 1),            // 0: 0x10100
			BEQ(reg::t0, reg::t1, Off(1, 5)),      // 1: 0x10104 (evict on iter 1 after link cached)
			NOP,                                   // 2: 0x10108
			J(kProgPc + 4u * 4u),                  // 3: 0x1010C
			NOP,                                   // 4: 0x10110
			J(kBlockC),                            // 5: 0x10114 (calls colliding kBlockC)
			NOP,                                   // 6: 0x10118
		};
		const std::vector<u32> block_c = {
			ADDIU(reg::s1, reg::s1, 10),           // 0: 0x20100 (shares its hash with 0x10100)
			J(kProgPc + 4u * 4u),                  // 1: 0x20104
			NOP,                                   // 2: 0x20108
		};

		const RunResult res = RunAndCompare(
			kProgPc, main_prog, {},
			[&]() {
				LoadWords(kBlockB, block_b);
				LoadWords(kBlockC, block_c);
			});
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 4u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 10u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.s0.UL[0], 4u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.s1.UL[0], 10u);
	}

	// Part B: the same for fallthrough_link, across normal not-taken,
	// likely not-taken, and page-edge Op_Term_EndNone (pc ^ 0x100010 shares GetCacheIndex).
	{
		constexpr u32 kEntry = 0x10FD0u;
		constexpr u32 kLoopHead = 0x10FD8u;
		constexpr u32 kEvictNormal = 0x10FE0u ^ 0x100010u;   // collides with 0x10FE0
		constexpr u32 kEvictLikely = 0x10FE8u ^ 0x100010u;   // collides with 0x10FE8
		constexpr u32 kEvictPageEdge = 0x11000u ^ 0x100010u; // collides with 0x11000

		const std::vector<u32> main_prog = {
			ADDIU(reg::t0, reg::zero, 4),           // 0: 0x10FD0
			ADDIU(reg::t1, reg::zero, 2),           // 1: 0x10FD4 (evict trigger iter)
			BEQ(reg::t0, reg::zero, Off(2, 19)),    // 2: 0x10FD8 (loop_head; done at 0x1101C)
			ADDIU(reg::t0, reg::t0, -1),            // 3: 0x10FDC (not-taken -> 0x10FE0)
			// 0x10FE0: BNEL not taken -> falls through to 0x10FE8
			BNEL(reg::zero, reg::zero, Off(4, 19)), // 4: 0x10FE0
			NOP,                                    // 5: 0x10FE4
			// 0x10FE8..0x10FFC: straight-line block hitting 4KB page edge -> 0x11000
			ADDIU(reg::s0, reg::s0, 1),             // 6: 0x10FE8
			NOP,                                    // 7: 0x10FEC
			NOP,                                    // 8: 0x10FF0
			NOP,                                    // 9: 0x10FF4
			NOP,                                    // 10: 0x10FF8
			ADDIU(reg::s1, reg::s1, 2),             // 11: 0x10FFC
			// 0x11000: on iter 1 (t0==2) triggers evictors; otherwise loops back to 0x10FD8
			ADDIU(reg::s2, reg::s2, 3),             // 12: 0x11000
			BEQ(reg::t0, reg::t1, Off(13, 17)),     // 13: 0x11004
			NOP,                                    // 14: 0x11008
			J(kLoopHead),                           // 15: 0x1100C
			NOP,                                    // 16: 0x11010
			J(kEvictNormal),                        // 17: 0x11014
			NOP,                                    // 18: 0x11018
			// 0x1101C (done)
			MFC0(reg::t7, kCp0Count),               // 19: 0x1101C
			JR(reg::ra),                            // 20: 0x11020
			NOP,                                    // 21: 0x11024
		};
		const std::vector<u32> evict_normal = {
			J(kEvictLikely),
			ADDIU(reg::s3, reg::s3, 100),
		};
		const std::vector<u32> evict_likely = {
			J(kEvictPageEdge),
			ADDIU(reg::s4, reg::s4, 100),
		};
		const std::vector<u32> evict_page_edge = {
			J(kLoopHead),
			ADDIU(reg::s5, reg::s5, 100),
		};

		const RunResult res = RunAndCompare(
			kEntry, main_prog, {},
			[&]() {
				LoadWords(kEvictNormal, evict_normal);
				LoadWords(kEvictLikely, evict_likely);
				LoadWords(kEvictPageEdge, evict_page_edge);
			});
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 4u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 8u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s2.UL[0], 12u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s3.UL[0], 100u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s4.UL[0], 100u);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s5.UL[0], 100u);
	}

	// Part C: Tight back-edge loop with Speedhacks.WaitLoop enabled stays chained and cycle-exact.
	{
		struct ScopedWaitLoopOn
		{
			bool saved;
			ScopedWaitLoopOn() : saved(EmuConfig.Speedhacks.WaitLoop) { EmuConfig.Speedhacks.WaitLoop = true; }
			~ScopedWaitLoopOn() { EmuConfig.Speedhacks.WaitLoop = saved; }
		} wait_guard;

		const std::vector<u32> prog = {
			ADDIU(reg::t0, reg::zero, 16),         // 0
			ADDIU(reg::s0, reg::zero, 0),          // 1
			// loop (idx 2):
			ADDIU(reg::s0, reg::s0, 3),            // 2
			BNE(reg::t0, reg::zero, Off(3, 2)),    // 3
			ADDIU(reg::t0, reg::t0, -1),           // 4
			MFC0(reg::t7, kCp0Count),              // 5
			JR(reg::ra),                           // 6
			NOP,                                   // 7
		};

		const RunResult res = RunAndCompare(kProgPc, prog);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 51u);
		EXPECT_GE(NoJITImprovements::GetTapeChainCountForTest(), 15u);
	}
}

// Two blocks whose pcs hash alike each keep their header, and a run that meets the end of the headers starts over.
TEST(EeInterpBlockCache, BlockHeadersNeverEvictEachOtherAndRunOutCleanly)
{
	const ScopedInterpCacheEnv env;
	constexpr u32 kBlockB = 0x10100u;
	constexpr u32 kBlockC = kBlockB ^ 0x100010u;
	const std::vector<u32> prog = {
		ADDIU(reg::t0, reg::zero, 100),      // 0
		J(kBlockB),                          // 1: lap head
		NOP,                                 // 2
		ADDIU(reg::t0, reg::t0, -1),         // 3: back from C
		BNE(reg::t0, reg::zero, Off(4, 1)),  // 4
		NOP,                                 // 5
		MFC0(reg::t7, kCp0Count),            // 6
		JR(reg::ra),                         // 7
		NOP,                                 // 8
	};
	const auto load = [&]() {
		LoadWords(kBlockB, {ADDIU(reg::s0, reg::s0, 1), J(kBlockC), NOP});
		LoadWords(kBlockC, {ADDIU(reg::s1, reg::s1, 1), J(kProgPc + 4u * 3u), NOP});
	};
	u64 builds = NoJITImprovements::GetBlockBuildCountForTest();
	RunAndCompare(kProgPc, prog, {}, load);
	EXPECT_LT(NoJITImprovements::GetBlockBuildCountForTest() - builds, 20u) << "B and C rebuild each other";

	// Small blocks take all headers but a few, so the program's own do not fit any more.
	constexpr u32 kSmall = 0x00400000u;
	constexpr u32 kSmallBlocks = NoJITImprovements::BLOCK_CACHE_SIZE - 4u;
	u8* const ram = &eeMem->Main[kSmall];
	const std::vector<u8> saved(ram, ram + 8u * kSmallBlocks);
	for (u32 i = 0; i < kSmallBlocks; ++i)
		memWrite32(kSmall + 8u * i, JR(reg::ra));
	for (u32 i = 0; i < kSmallBlocks; ++i)
		memWrite32(kSmall + 8u * i + 4u, NOP);
	builds = NoJITImprovements::GetBlockBuildCountForTest();
	const RunResult res = RunAndCompare(kProgPc, prog, {}, [&]() {
		load();
		for (u32 i = 0; i < kSmallBlocks; ++i)
			ASSERT_NE(NoJITImprovements::LookupOrBuildEEBlock(kSmall + 8u * i), nullptr);
	});
	EXPECT_GT(NoJITImprovements::GetBlockBuildCountForTest() - builds, 3u * kSmallBlocks);
	EXPECT_EQ(res.cached_warm.regs.GPR.n.s1.UL[0], 100u);
	std::memcpy(ram, saved.data(), saved.size());
	intCpu.Reset();
}

TEST(EeInterpBlockCache, TapeMmiNeonPackedAndEdgeCasesExact)
{
	const ScopedInterpCacheEnv env;
	auto make_recorder = [](std::vector<u32>& prog, s16& slot) {
		return [&](u32 r) {
			prog.push_back(SQ(r, slot, reg::a0));
			slot += 16;
		};
	};

	// Part A: Packed arithmetic & saturating boundaries (32/16/8-bit signed/unsigned + PADSBH + $zero).
	{
		std::vector<u32> prog = {
			MFC0(reg::t8, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
		};
		s16 slot = 0;
		auto rec = make_recorder(prog, slot);

		const u32 ops_w[] = {
			PADDW(reg::v0, reg::t0, reg::t1),
			PSUBW(reg::v0, reg::t0, reg::t1),
			PADDSW(reg::v0, reg::t0, reg::t1),
			PSUBSW(reg::v0, reg::t0, reg::t1),
			PADDUW(reg::v0, reg::t0, reg::t1),
			PSUBUW(reg::v0, reg::t0, reg::t1),
			PADDSW(reg::v0, reg::t1, reg::t0),
			PSUBSW(reg::v0, reg::t1, reg::t0),
		};
		for (u32 op : ops_w)
		{
			prog.push_back(op);
			rec(reg::v0);
		}

		const u32 ops_hb[] = {
			PADDH(reg::v0, reg::t2, reg::t3),
			PADDB(reg::v0, reg::t2, reg::t3),
			PSUBH(reg::v0, reg::t2, reg::t3),
			PSUBB(reg::v0, reg::t2, reg::t3),
			PADDSH(reg::v0, reg::t2, reg::t3),
			PADDSB(reg::v0, reg::t2, reg::t3),
			PSUBSH(reg::v0, reg::t2, reg::t3),
			PSUBSB(reg::v0, reg::t2, reg::t3),
			PADDUH(reg::v0, reg::t2, reg::t3),
			PADDUB(reg::v0, reg::t2, reg::t3),
			PSUBUH(reg::v0, reg::t2, reg::t3),
			PSUBUB(reg::v0, reg::t2, reg::t3),
			PADSBH(reg::v0, reg::t2, reg::t3),
			PADSBH(reg::v0, reg::t3, reg::t2),
		};
		for (u32 op : ops_hb)
		{
			prog.push_back(op);
			rec(reg::v0);
		}

		// $zero destination suppression.
		prog.push_back(PADDW(reg::zero, reg::t0, reg::t1));
		prog.push_back(PADDSH(reg::zero, reg::t2, reg::t3));
		prog.push_back(PADDUB(reg::zero, reg::t2, reg::t3));
		prog.push_back(MFC0(reg::t9, kCp0Count));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(static_cast<size_t>(slot))}};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				cpuRegs.GPR.n.t0.UL[0] = 0x7FFFFFFFu;
				cpuRegs.GPR.n.t0.UL[1] = 0x80000000u;
				cpuRegs.GPR.n.t0.UL[2] = 0x00000000u;
				cpuRegs.GPR.n.t0.UL[3] = 0xFFFFFFFFu;
				cpuRegs.GPR.n.t1.UL[0] = 0x00000001u;
				cpuRegs.GPR.n.t1.UL[1] = 0xFFFFFFFFu;
				cpuRegs.GPR.n.t1.UL[2] = 0x80000000u;
				cpuRegs.GPR.n.t1.UL[3] = 0x00000002u;
				cpuRegs.GPR.n.t2.UD[0] = UINT64_C(0xFFFF000080007FFF);
				cpuRegs.GPR.n.t2.UD[1] = UINT64_C(0x00FFFF00807F7F80);
				cpuRegs.GPR.n.t3.UD[0] = UINT64_C(0x00020001FFFF0001);
				cpuRegs.GPR.n.t3.UD[1] = UINT64_C(0xFE02010180010180);
			},
			{}, mem_win);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[0], 0u);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[1], 0u);
	}

	// Part B: Min/Max/Abs (including INT32_MIN/INT16_MIN saturation), Compare, Logic, $zero.
	{
		std::vector<u32> prog = {
			MFC0(reg::t8, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
		};
		s16 slot = 0;
		auto rec = make_recorder(prog, slot);

		const u32 ops[] = {
			PMAXW(reg::v0, reg::t0, reg::t1),
			PMINW(reg::v0, reg::t0, reg::t1),
			PMAXH(reg::v0, reg::t2, reg::t3),
			PMINH(reg::v0, reg::t2, reg::t3),
			PABSW(reg::s0, reg::t0),
			PABSH(reg::s1, reg::t2),
			PCGTW(reg::v0, reg::t0, reg::t1),
			PCGTH(reg::v0, reg::t2, reg::t3),
			PCGTB(reg::v0, reg::t2, reg::t3),
			PCEQW(reg::v0, reg::t0, reg::t1),
			PCEQH(reg::v0, reg::t2, reg::t3),
			PCEQB(reg::v0, reg::t2, reg::t3),
			PAND(reg::v0, reg::t0, reg::t1),
			POR(reg::v0, reg::t0, reg::t1),
			PXOR(reg::v0, reg::t0, reg::t1),
			PNOR(reg::v0, reg::t0, reg::t1),
		};
		for (u32 op : ops)
		{
			prog.push_back(op);
			const u32 dst = (op >> 11) & 0x1Fu;
			rec(dst);
		}

		// The second compare may share the key, but must read the first
		// destination after it is written when the pair is dependent.
		prog.push_back(PCEQW(reg::v0, reg::t0, reg::t1));
		prog.push_back(PCEQW(reg::v1, reg::t2, reg::t1));
		rec(reg::v0);
		rec(reg::v1);
		prog.push_back(PCEQW(reg::v0, reg::t1, reg::t1));
		prog.push_back(PCEQW(reg::v1, reg::v0, reg::t1));
		rec(reg::v1);

		prog.push_back(PAND(reg::t4, reg::t0, reg::t1));
		prog.push_back(PAND(reg::t5, reg::t2, reg::t3));
		prog.push_back(PXOR(reg::t4, reg::t4, reg::t2));
		prog.push_back(PXOR(reg::t5, reg::t5, reg::t0));
		prog.push_back(POR(reg::v0, reg::t4, reg::t1));
		prog.push_back(POR(reg::v1, reg::t5, reg::t3));
		rec(reg::v0);
		rec(reg::v1);
		prog.push_back(PAND(reg::zero, reg::t0, reg::t1));
		prog.push_back(PABSW(reg::zero, reg::t0));
		prog.push_back(MFC0(reg::t9, kCp0Count));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(static_cast<size_t>(slot))}};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				cpuRegs.GPR.n.t0.UL[0] = 0x80000000u;
				cpuRegs.GPR.n.t0.UL[1] = 0x00000000u;
				cpuRegs.GPR.n.t0.UL[2] = 0x7FFFFFFFu;
				cpuRegs.GPR.n.t0.UL[3] = 0xFFFFCFC7u;
				cpuRegs.GPR.n.t1.UL[0] = 0x80000000u;
				cpuRegs.GPR.n.t1.UL[1] = 0xFFFFFFFFu;
				cpuRegs.GPR.n.t1.UL[2] = 0x00000001u;
				cpuRegs.GPR.n.t1.UL[3] = 0xFFFFCFC7u;
				cpuRegs.GPR.n.t2.UD[0] = UINT64_C(0xFF857FFF00008000);
				cpuRegs.GPR.n.t2.UD[1] = UINT64_C(0x807F00FF7F80FFFF);
				cpuRegs.GPR.n.t3.UD[0] = UINT64_C(0x00017FFF00008000);
				cpuRegs.GPR.n.t3.UD[1] = UINT64_C(0x807F01007F800001);
			},
			{}, mem_win);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 0x7FFFFFFFu);
		EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.US[0], 0x7FFFu);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[0], 0u);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[1], 0u);
	}

	// Part C: Permutes / Packs / Unpacks (non-aliased + rd==rs and rd==rt in-place aliasing).
	{
		std::vector<u32> prog = {
			MFC0(reg::t8, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
		};
		s16 slot = 0;
		auto rec = make_recorder(prog, slot);

		const u32 binary_ops[] = {
			PEXTLW(reg::v0, reg::t0, reg::t1), PEXTUW(reg::v0, reg::t0, reg::t1),
			PEXTLH(reg::v0, reg::t0, reg::t1), PEXTUH(reg::v0, reg::t0, reg::t1),
			PEXTLB(reg::v0, reg::t0, reg::t1), PEXTUB(reg::v0, reg::t0, reg::t1),
			PPACW(reg::v0, reg::t0, reg::t1),  PPACH(reg::v0, reg::t0, reg::t1),
			PPACB(reg::v0, reg::t0, reg::t1),  PCPYLD(reg::v0, reg::t0, reg::t1),
			PCPYUD(reg::v0, reg::t0, reg::t1), PINTH(reg::v0, reg::t0, reg::t1),
			PINTEH(reg::v0, reg::t0, reg::t1),
		};
		for (u32 op : binary_ops)
		{
			prog.push_back(op);
			rec(reg::v0);
		}

		const u32 unary_ops[] = {
			PCPYH(reg::v0, reg::t0),  PEXCW(reg::v0, reg::t0),
			PEXEW(reg::v0, reg::t0),  PROT3W(reg::v0, reg::t0),
			PEXCH(reg::v0, reg::t0),  PEXEH(reg::v0, reg::t0),
			PREVH(reg::v0, reg::t0),  PEXT5(reg::v0, reg::t2),
			PPAC5(reg::v0, reg::t3),
		};
		for (u32 op : unary_ops)
		{
			prog.push_back(op);
			rec(reg::v0);
		}

		// In-place aliasing: rd == rs, rd == rt, and unary rd == rt.
		auto test_bin_alias = [&](auto fn) {
			prog.push_back(POR(reg::s0, reg::t0, reg::zero));
			prog.push_back(fn(reg::s0, reg::s0, reg::t1));
			rec(reg::s0);
			prog.push_back(POR(reg::s1, reg::t1, reg::zero));
			prog.push_back(fn(reg::s1, reg::t0, reg::s1));
			rec(reg::s1);
		};
		test_bin_alias(PEXTLW);
		test_bin_alias(PEXTUW);
		test_bin_alias(PEXTLH);
		test_bin_alias(PEXTUH);
		test_bin_alias(PEXTLB);
		test_bin_alias(PEXTUB);
		test_bin_alias(PPACW);
		test_bin_alias(PPACH);
		test_bin_alias(PPACB);
		test_bin_alias(PCPYLD);
		test_bin_alias(PCPYUD);
		test_bin_alias(PINTH);
		test_bin_alias(PINTEH);

		auto test_un_alias = [&](auto fn, u32 src) {
			prog.push_back(POR(reg::s2, src, reg::zero));
			prog.push_back(fn(reg::s2, reg::s2));
			rec(reg::s2);
		};
		test_un_alias(PCPYH, reg::t0);
		test_un_alias(PEXCW, reg::t0);
		test_un_alias(PEXEW, reg::t0);
		test_un_alias(PROT3W, reg::t0);
		test_un_alias(PEXCH, reg::t0);
		test_un_alias(PEXEH, reg::t0);
		test_un_alias(PREVH, reg::t0);
		test_un_alias(PEXT5, reg::t2);
		test_un_alias(PPAC5, reg::t3);

		prog.push_back(PEXTLW(reg::zero, reg::t0, reg::t1));
		prog.push_back(PEXT5(reg::zero, reg::t2));
		prog.push_back(MFC0(reg::t9, kCp0Count));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(static_cast<size_t>(slot))}};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				cpuRegs.GPR.n.t0.UD[0] = UINT64_C(0x0706050403020100);
				cpuRegs.GPR.n.t0.UD[1] = UINT64_C(0x0F0E0D0C0B0A0908);
				cpuRegs.GPR.n.t1.UD[0] = UINT64_C(0xA7A6A5A4A3A2A1A0);
				cpuRegs.GPR.n.t1.UD[1] = UINT64_C(0xAFAEADACABAAA9A8);
				cpuRegs.GPR.n.t2.UD[0] = UINT64_C(0x0000FFFF00007C1F);
				cpuRegs.GPR.n.t2.UD[1] = UINT64_C(0x000083E000005294);
				cpuRegs.GPR.n.t3.UL[0] = 0xF8F8F8F8u;
				cpuRegs.GPR.n.t3.UL[1] = 0x80F800F8u;
				cpuRegs.GPR.n.t3.UL[2] = 0x0008F800u;
				cpuRegs.GPR.n.t3.UL[3] = 0xFFFFFFFFu;
			},
			{}, mem_win);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[0], 0u);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[1], 0u);
	}

	// Part D: Packed shifts (PSLLH/PSRLH/PSRAH with sa&0xF wrap + PSLLW/PSRLW/PSRAW).
	{
		std::vector<u32> prog = {
			MFC0(reg::t8, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
		};
		s16 slot = 0;
		auto rec = make_recorder(prog, slot);

		for (u32 sa : {0u, 1u, 7u, 15u, 16u, 17u, 31u})
		{
			prog.push_back(PSLLH(reg::v0, reg::t0, sa));
			rec(reg::v0);
			prog.push_back(PSRLH(reg::v0, reg::t0, sa));
			rec(reg::v0);
			prog.push_back(PSRAH(reg::v0, reg::t0, sa));
			rec(reg::v0);
			prog.push_back(PSLLW(reg::v0, reg::t0, sa));
			rec(reg::v0);
			prog.push_back(PSRLW(reg::v0, reg::t0, sa));
			rec(reg::v0);
			prog.push_back(PSRAW(reg::v0, reg::t0, sa));
			rec(reg::v0);
		}
		prog.push_back(PSLLH(reg::zero, reg::t0, 5));
		prog.push_back(PSRAW(reg::zero, reg::t0, 3));
		prog.push_back(MFC0(reg::t9, kCp0Count));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(static_cast<size_t>(slot))}};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				cpuRegs.GPR.n.t0.UD[0] = UINT64_C(0x80017FFF0001FFFF);
				cpuRegs.GPR.n.t0.UD[1] = UINT64_C(0xFEDCBA9876543210);
			},
			{}, mem_win);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[0], 0u);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[1], 0u);
	}

	// Part E: Packed halfword multiply-add (PMULTH/PMADDH/PMSUBH/PHMADH/PHMSBH) including rd==0 HI/LO writes.
	{
		std::vector<u32> prog = {
			MFC0(reg::t8, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
		};
		s16 slot = 0;
		auto rec = make_recorder(prog, slot);

		auto emit_mul = [&](u32 op) {
			prog.push_back(op);
			const u32 rd = (op >> 11) & 0x1Fu;
			if (rd != 0)
				rec(rd);
			prog.push_back(PMFHI(reg::v1));
			rec(reg::v1);
			prog.push_back(PMFLO(reg::v1));
			rec(reg::v1);
		};

		emit_mul(PMULTH(reg::v0, reg::t0, reg::t1));
		emit_mul(PMADDH(reg::v0, reg::t2, reg::t3));
		emit_mul(PMSUBH(reg::v0, reg::t0, reg::t3));
		emit_mul(PHMADH(reg::v0, reg::t0, reg::t1));
		emit_mul(PHMSBH(reg::v0, reg::t2, reg::t3));
		// rd == 0 must STILL update HI/LO/HI1/LO1 while keeping $zero == 0.
		emit_mul(PMULTH(reg::zero, reg::t2, reg::t3));
		emit_mul(PMADDH(reg::zero, reg::t0, reg::t1));
		emit_mul(PMSUBH(reg::zero, reg::t2, reg::t1));
		emit_mul(PHMADH(reg::zero, reg::t2, reg::t3));
		emit_mul(PHMSBH(reg::zero, reg::t0, reg::t1));

		prog.push_back(MFC0(reg::t9, kCp0Count));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(static_cast<size_t>(slot))}};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				cpuRegs.GPR.n.t0.UD[0] = UINT64_C(0x7FFF80000003FFFD);
				cpuRegs.GPR.n.t0.UD[1] = UINT64_C(0x80007FFF1234FEDC);
				cpuRegs.GPR.n.t1.UD[0] = UINT64_C(0x800080000005FFFB);
				cpuRegs.GPR.n.t1.UD[1] = UINT64_C(0x7FFF80005678BA98);
				cpuRegs.GPR.n.t2.UD[0] = UINT64_C(0x0100FF000200FE00);
				cpuRegs.GPR.n.t2.UD[1] = UINT64_C(0x4000C0002000E000);
				cpuRegs.GPR.n.t3.UD[0] = UINT64_C(0x0010FFF00020FFE0);
				cpuRegs.GPR.n.t3.UD[1] = UINT64_C(0x0007FFF9000BFFF5);
			},
			{}, mem_win);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[0], 0u);
		EXPECT_EQ(res.cached_cold.regs.GPR.r[0].UD[1], 0u);
	}

	EXPECT_GT(NoJITImprovements::GetTapeMmiOpCountForTest(), 0u);
}

// The fast ADD, SUB, MUL, MADD and MSUB round in whatever mode the host is in, as the full model does.
TEST(EeInterpBlockCache, TapeCop1ArithmeticExactInEveryRoundMode)
{
	const ScopedInterpCacheEnv env;
	std::mt19937 rng(0x6E0A11CE);
	const auto operand = [&rng]() -> u32 {
		static constexpr u32 edges[] = {0x00000000u, 0x00000001u, 0x00800000u, 0x00800003u, 0x0C7FFFFFu, 0x0C800000u, 0x0C800001u,
			0x33800000u, 0x33800001u, 0x3F800000u, 0x3F800001u, 0x3F8002AAu, 0x3FC00555u, 0x73800000u, 0x7EFFFFFFu, 0x7F7FFFFFu,
			0x7FFFFFFFu};
		const u32 sign = rng() & 0x80000000u;
		switch (rng() % 4u)
		{
			case 0: return sign | edges[rng() % std::size(edges)];
			case 1: return sign | rng() >> 1;
			// Few set bits give exact and nearly exact products.
			case 2: return sign | (0x3F000000u + ((rng() & 3u) << 23)) | (1u << (rng() % 23u)) | (rng() % 8u);
			default: return sign | (0x3C000000u + (rng() & 0x07FFFFFFu));
		}
	};
	for (const FPRoundMode mode :
		{FPRoundMode::Nearest, FPRoundMode::NegativeInfinity, FPRoundMode::PositiveInfinity, FPRoundMode::ChopZero})
	{
		FPControlRegister fpcr = EmuConfig.Cpu.FPUFPCR;
		fpcr.SetRoundMode(mode);
		const FPControlRegisterBackup fpcr_guard(fpcr);
		for (u32 round = 0; round < 300 && !::testing::Test::HasFailure(); ++round)
		{
			SCOPED_TRACE("mode " + std::to_string(static_cast<int>(mode)) + ", round " + std::to_string(round));
			std::vector<u32> prog = {LUI(reg::a0, kScratch >> 16)};
			s16 slot = 0;
			for (u32 n = 0; n < 40; ++n)
			{
				const u32 fs = rng() % 24u;
				const u32 ft = rng() % 24u;
				const u32 ops[] = {ADD_S(24, fs, ft), SUB_S(24, fs, ft), MUL_S(24, fs, ft), MADD_S(24, fs, ft), MSUB_S(24, fs, ft),
					ADDA_S(fs, ft), SUBA_S(fs, ft), MULA_S(fs, ft), MADDA_S(fs, ft), MSUBA_S(fs, ft)};
				prog.insert(prog.end(), {ops[rng() % std::size(ops)], CFC1(reg::v0, 31), SW(reg::v0, slot, reg::a0),
					SWC1(24, static_cast<s16>(slot + 4), reg::a0)});
				slot += 8;
			}
			prog.insert(prog.end(), {MADD_S(24, 24, 24), SWC1(24, slot, reg::a0), JR(reg::ra), NOP});
			RunAndCompare(
				kProgPc, prog,
				[&]() {
					for (u32 f = 0; f < 25; ++f)
						fpuRegs.fpr[f].SetWord(operand());
					fpuRegs.ACC.SetWord(operand());
				},
				{}, {{kScratch, std::vector<u8>(static_cast<size_t>(slot) + 4)}});
		}
	}
}

// Macro ops leave through SQC2 and CFC2, so the EE diff sees every lane and
// flag. The second program leaves VU0 running, so its VADD has to drain it.
TEST(EeInterpBlockCache, TapeCop2MacroOpsExact)
{
	const ScopedInterpCacheEnv env;
	const auto vu0_saved = std::make_unique<VURegs>(vuRegs[0]);
	const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x100)}};

	auto set_vf = [](u32 vf, float x, float y, float z, float w) {
		vuRegs[0].VF[vf].F[0] = x;
		vuRegs[0].VF[vf].F[1] = y;
		vuRegs[0].VF[vf].F[2] = z;
		vuRegs[0].VF[vf].F[3] = w;
	};
	set_vf(1, 1.5f, -2.0f, 3.25f, 0.5f);
	set_vf(2, 4.0f, 0.25f, -8.0f, 2.0f);
	set_vf(3, -1.0f, 3.0f, 0.5f, -6.0f);
	vuRegs[0].VI[REG_R].UL = 0x3F812345u;
	vuRegs[0].VI[REG_I].UL = 0xBF800000u;
	vuRegs[0].VI[REG_VPU_STAT].UL = 0;
	const auto vu0_pre = std::make_unique<VURegs>(vuRegs[0]);
	auto restore_vu0 = [&vu0_pre]() { vuRegs[0] = *vu0_pre; };

	const std::vector<u32> prog = {
		MFC0(reg::t8, kCp0Count),
		LUI(reg::a0, kScratch >> 16),
		VMULAx_C2(0xF, 1, 2),
		VMADDAy_C2(0xF, 2, 3),
		VMADDw_C2(0xF, 4, 3, 1),
		VADD_C2(0xF, 5, 1, 2),
		VMULx_C2(0xE, 6, 5, 3),
		VSUB_C2(0x9, 7, 6, 1),
		VFTOI4_C2(0xF, 8, 5),
		VITOF0_C2(0xF, 9, 8),
		VCLIP_C2(2, 1),
		VIADDI_C2(1, 0, 5),
		VIADD_C2(2, 1, 1),
		VDIV_C2(0, 1, 1, 2),
		VWAITQ_C2(),
		VMULq_C2(0xF, 10, 1),
		VMFIR_C2(0xF, 11, 2),
		VMOVE_C2(0x6, 12, 3),
		VRNEXT_C2(0xF, 13),
		SQC2(4, reg::a0, 0x00),
		SQC2(5, reg::a0, 0x10),
		SQC2(6, reg::a0, 0x20),
		SQC2(7, reg::a0, 0x30),
		SQC2(8, reg::a0, 0x40),
		SQC2(9, reg::a0, 0x50),
		SQC2(10, reg::a0, 0x60),
		SQC2(11, reg::a0, 0x70),
		SQC2(12, reg::a0, 0x80),
		SQC2(13, reg::a0, 0x90),
		CFC2(reg::t0, REG_STATUS_FLAG),
		CFC2(reg::t1, REG_MAC_FLAG),
		CFC2(reg::t2, REG_CLIP_FLAG),
		CFC2(reg::t3, 2),
		CFC2(reg::t4, REG_Q),
		CFC2(reg::t5, REG_R),
		LQC2(14, reg::a0, 0x10),
		LQC2(15, reg::a0, 0x24), // LQC2 keeps the low address bits
		LQC2(0, reg::a0, 0x30),
		QMFC2(reg::s0, 14),
		QMFC2(reg::s1, 15),
		QMFC2(reg::zero, 1),
		QMTC2(reg::s0, 16),
		QMTC2(reg::t0, 0),
		CTC2(reg::s1, 3), // a VI register takes the low half only
		CTC2(reg::t5, 0),
		CFC2(reg::s2, 3),
		CFC2(reg::s3, REG_I), // negative, so it sign-extends
		SQC2(15, reg::a0, 0xA4),
		SQC2(16, reg::a0, 0xB0),
		MFC0(reg::t9, kCp0Count),
		JR(reg::ra),
		NOP,
	};
	const RunResult res = RunAndCompare(kProgPc, prog, {}, restore_vu0, mem_win);
	EXPECT_EQ(res.oracle.regs.GPR.n.t3.UL[0], 10u);
	EXPECT_GE(NoJITImprovements::GetTapeCop2TransferOpCountForTest(), 30u) << "COP2 transfers left the tape";

	// A 200-pass loop: the VU0 interpreter runs whole blocks, so it must branch
	// to still be running when the EE reaches the VADD. The NOPs keep the
	// branch hazard from reading vi1 as it was before the VIADDIU.
	const std::vector<vu::VuOp> micro = {
		vu::VuOp{vu::VIADDIU_L(1, 0, 200), vu::VNOP_U()},
		vu::NopPair(),
		vu::NopPair(),
		vu::NopPair(),
		vu::NopPair(),
		vu::VuOp{vu::VISUBIU_L(1, 1, 1), vu::VNOP_U()},
		vu::VuOp{vu::VIBNE_L(1, 0, -2), vu::VNOP_U()},
		vu::NopPair(),
		vu::VuOp{0, vu::VADD_U(vu::mask::xyzw, 9, 1, 1)},
		vu::EBitNopPair(),
		vu::NopPair(),
	};
	for (size_t i = 0; i < micro.size(); ++i)
	{
		std::memcpy(vuRegs[0].Micro + i * 8, &micro[i].lower, 4);
		std::memcpy(vuRegs[0].Micro + i * 8 + 4, &micro[i].upper, 4);
	}
	CpuIntVU0.Clear(0, static_cast<u32>(micro.size() * 8));

	std::vector<u32> kick_prog = {
		LUI(reg::a0, kScratch >> 16),            // 0
		VCALLMS(0),                              // 1
		CFC2(reg::t6, REG_VPU_STAT),             // 2
		BEQ(reg::zero, reg::zero, Off(3, 6)),    // 3: the target starts a new issue path, so it runs on the tape
		NOP,                                     // 4
		ADDIU(reg::s7, reg::zero, 0x77),         // 5: skipped
	};
	// The adds take the EE well past VU0, so the CFC2 of the loop count reads it only after a sync.
	kick_prog.insert(kick_prog.end(), 24, ADDIU(reg::t8, reg::t8, 1));
	kick_prog.insert(kick_prog.end(), {
		CFC2(reg::t7, 1),
		VADD_C2(0xF, 14, 9, 9),
		SQC2(14, reg::a0, 0xA0),
		JR(reg::ra),
		NOP,
	});
	const RunResult kick = RunAndCompare(kProgPc, kick_prog, {}, restore_vu0, mem_win);
	EXPECT_EQ(kick.oracle.regs.GPR.n.t6.UL[0] & 1u, 1u) << "VU0 finished before the macro op";

	vuRegs[0] = *vu0_saved;
	EXPECT_GT(NoJITImprovements::GetTapeCop2MacroOpCountForTest(), 0u);
}

// Random runs of COP2 multiplies, adds and multiply-adds with other ops, flag reads, flag writes and a
// store into the code between them: all of VU0 must end as the step interpreter leaves it, and so must every flag read.
TEST(EeInterpBlockCache, TapeCop2FmacChainsKeepEveryFlag)
{
	const ScopedInterpCacheEnv env;
	const auto vu0_saved = std::make_unique<VURegs>(vuRegs[0]);
	std::mt19937 rng(0x6C0F2AC5);
	const auto below = [&rng](u32 n) { return static_cast<u32>(rng() % n); };
	const auto operand = [&]() -> u32 {
		static constexpr u32 edges[] = {0x00000000u, 0x00000001u, 0x007FFFFFu, 0x00800000u, 0x00800001u, 0x0C000000u, 0x1F800000u,
			0x3F800000u, 0x3F7FFFFFu, 0x3F8002AAu, 0x5F800000u, 0x7EFFFFFFu, 0x7F000000u, 0x7F7FFFFFu, 0x7F800000u, 0x7FFFFFFFu};
		const u32 sign = below(2) << 31;
		switch (below(4))
		{
			case 0: return sign | edges[below(std::size(edges))];
			case 1: return sign | rng() >> 1;
			default: return sign | (0x3C000000u + (rng() & 0x07FFFFFFu)); // near enough to each other to cancel
		}
	};
	// ADD, SUB, MADD, MSUB and MUL with a lane of ft or all of it. MAXx, MINIx, MAX and MINI leave the flags alone.
	static constexpr u32 fmacs[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
		0x18, 0x19, 0x1A, 0x1B, 0x28, 0x29, 0x2A, 0x2C, 0x2D};
	static constexpr u32 quiet[] = {0x10, 0x15, 0x2B, 0x2F};
	const auto vf = [&below]() { return below(8); };
	const auto mask = [&below]() { return below(2) ? 0xFu : below(16); };

	const auto seeded = std::make_unique<VURegs>();
	std::unique_ptr<VURegs> start[4];
	for (const bool chop : {true, false})
	{
		const FPControlRegisterBackup fpcr(chop ? EmuConfig.Cpu.FPUFPCR : FPControlRegister::GetDefault());
		for (u32 round = 0; round < 400; ++round)
		{
			std::vector<u32> prog = {LUI(reg::a0, kScratch >> 16), LUI(reg::a3, kProgPc >> 16), ORI(reg::a3, reg::a3, kProgPc & 0xFFFFu)};
			s16 slot = 0;
			for (u32 n = 0; n < 60; ++n)
			{
				switch (below(16))
				{
					case 0:
					case 1:
						prog.push_back(CFC2(reg::t0, REG_STATUS_FLAG + below(3)));
						prog.push_back(SW(reg::t0, slot, reg::a0));
						slot += 4;
						break;
					case 2: prog.push_back(CTC2(reg::zero, REG_STATUS_FLAG)); break;
					case 3: prog.push_back(VCLIP_C2(vf(), vf())); break;
					case 4: prog.push_back(VDIV_C2(below(4), below(4), vf(), vf())); break;
					case 5: prog.push_back(COP2_FMAC(mask(), 1 + below(7), vf(), vf(), quiet[below(std::size(quiet))])); break;
					case 6: prog.push_back(VFTOI4_C2(mask(), 1 + below(7), vf())); break;
					case 7: prog.push_back(ADDU(reg::t1, reg::t1, reg::a0)); break;
					case 8: prog.push_back(SQC2(vf(), reg::a0, 0x200)); break;
					case 9:
						prog.push_back(SW(reg::zero, static_cast<s16>(4 * (prog.size() + 2 + below(2))), reg::a3));
						prog.insert(prog.end(), {NOP, NOP, NOP});
						break;
					case 10: prog.insert(prog.end(), {BEQ(reg::zero, reg::zero, 2), NOP, NOP}); break;
					default:
					{
						const u32 op = fmacs[below(std::size(fmacs))];
						if (below(2))
							prog.push_back(COP2_FMAC(mask(), op >> 2, vf(), vf(), 0x3Cu | (op & 3u)));
						else
							prog.push_back(COP2_FMAC(mask(), vf(), vf(), vf(), op));
						break;
					}
				}
			}
			prog.insert(prog.end(), {JR(reg::ra), NOP});

			*seeded = *vu0_saved;
			seeded->VI[REG_VPU_STAT].UL = 0;
			for (u32 r = 1; r < 8; ++r)
			{
				for (u32& lane : seeded->VF[r].UL)
					lane = operand();
			}
			for (u32& lane : seeded->ACC.UL)
				lane = operand();

			u32 pass = 0;
			RunAndCompare(
				kProgPc, prog, {},
				[&]() {
					start[pass++] = std::make_unique<VURegs>(vuRegs[0]);
					vuRegs[0] = *seeded;
					LoadWords(kProgPc, prog);
				},
				{{kScratch, std::vector<u8>(0x210)}});
			start[pass] = std::make_unique<VURegs>(vuRegs[0]);
			// Each pass starts by keeping what the one before it left.
			const VURegs& want = *start[1];
			for (const VURegs* got : {start[2].get(), start[3].get()})
			{
				EXPECT_EQ(std::memcmp(got->VF, want.VF, sizeof(want.VF)), 0) << "VF, round " << round;
				EXPECT_EQ(std::memcmp(&got->ACC, &want.ACC, sizeof(want.ACC)), 0) << "ACC, round " << round;
				EXPECT_EQ(std::memcmp(got->VI, want.VI, sizeof(want.VI)), 0) << "VI, round " << round;
				EXPECT_EQ(got->macflag, want.macflag) << "round " << round;
				EXPECT_EQ(got->statusflag, want.statusflag) << "round " << round;
				EXPECT_EQ(got->clipflag, want.clipflag) << "round " << round;
			}
			if (::testing::Test::HasFailure())
				break;
		}
	}
	vuRegs[0] = *vu0_saved;
}

TEST(EeInterpBlockCache, TapeCop1FpuFastpathAndBoundaryExact)
{
	const ScopedInterpCacheEnv env;
	struct ScopedFpuFullMode
	{
		bool saved;
		ScopedFpuFullMode() : saved(EmuConfig.Cpu.Recompiler.fpuFullMode) {}
		~ScopedFpuFullMode()
		{
			EmuConfig.Cpu.Recompiler.fpuFullMode = saved;
			eeFprSyncSlotFormat();
		}
	};

	auto make_rec = [](std::vector<u32>& prog, s16& slot) {
		return [&](u32 f) {
			prog.push_back(SWC1(f, slot, reg::a0));
			slot += 4;
			prog.push_back(CFC1(reg::v0, 31));
			prog.push_back(SW(reg::v0, slot, reg::a0));
			slot += 4;
		};
	};
	auto make_rec_flags = [](std::vector<u32>& prog, s16& slot) {
		return [&]() {
			prog.push_back(CFC1(reg::v0, 31));
			prog.push_back(SW(reg::v0, slot, reg::a0));
			slot += 4;
		};
	};

	// Part A: All 21 COP1 ops in normal domain + CVT/MAX/MIN/C.* edge cases under both FPR layouts.
	{
		ScopedFpuFullMode fpu_guard;
		std::vector<u32> prog = {
			MFC0(reg::t8, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
		};
		s16 slot = 0;
		auto rec = make_rec(prog, slot);
		auto recf = make_rec_flags(prog, slot);

		// Normal arithmetic, unary ops, and ACC forms (including fd==fs / fd==ft aliasing).
		prog.push_back(ADD_S(10, 0, 1)); rec(10);
		prog.push_back(SUB_S(10, 0, 1)); rec(10);
		prog.push_back(MUL_S(10, 0, 1)); rec(10);
		prog.push_back(ABS_S(11, 2));    rec(11);
		prog.push_back(NEG_S(11, 0));    rec(11);
		prog.push_back(MOV_S(12, 2));    rec(12);
		prog.push_back(ADD_S(12, 12, 1)); rec(12); // fd == fs
		prog.push_back(MUL_S(12, 1, 12)); rec(12); // fd == ft
		prog.push_back(ADDA_S(0, 1));     recf();
		prog.push_back(MADD_S(13, 0, 2)); rec(13);
		prog.push_back(SUBA_S(0, 2));     recf();
		prog.push_back(MSUB_S(13, 1, 2)); rec(13);
		prog.push_back(MULA_S(1, 2));     recf();
		prog.push_back(MADDA_S(0, 1));    recf();
		prog.push_back(MSUBA_S(2, 3));    recf();
		prog.push_back(ADD_S(14, 3, 4));  rec(14); // +0.0 + -0.0
		prog.push_back(SUB_S(14, 4, 3));  rec(14); // -0.0 - +0.0

		// MAX.S / MIN.S across normal, signed zeros, and top-binade values.
		prog.push_back(MAX_S(15, 0, 2)); rec(15);
		prog.push_back(MIN_S(15, 0, 2)); rec(15);
		prog.push_back(MAX_S(15, 3, 4)); rec(15);
		prog.push_back(MIN_S(15, 3, 4)); rec(15);
		prog.push_back(MAX_S(15, 5, 6)); rec(15);
		prog.push_back(MIN_S(15, 7, 8)); rec(15);

		// CVT.W.S (normal, negative, saturation, top-binade) and CVT.S.W (rounding + extremes).
		for (u32 f : {0u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 20u, 21u, 22u, 23u})
		{
			prog.push_back(CVT_W_S(16, f));
			rec(16);
		}
		for (u32 f : {24u, 25u, 26u, 27u, 28u, 29u})
		{
			prog.push_back(CVT_S_W(17, f));
			rec(17);
		}

		// C.F.S / C.EQ.S / C.LT.S / C.LE.S on normal, +/-0, denormals, and top-binade.
		const std::pair<u32, u32> cmp_pairs[] = {
			{0, 1}, {1, 0}, {0, 0}, {3, 4}, {4, 3}, {3, 18}, {4, 19}, {5, 6}, {6, 5}, {7, 8},
		};
		for (const auto& [fs, ft] : cmp_pairs)
		{
			prog.push_back(C_EQ_S(fs, ft)); recf();
			prog.push_back(C_LT_S(fs, ft)); recf();
			prog.push_back(C_LE_S(fs, ft)); recf();
			prog.push_back(C_F_S(fs, ft));  recf();
		}

		prog.push_back(MFC0(reg::t9, kCp0Count));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(static_cast<size_t>(slot))}};
		for (const bool full_mode : {false, true})
		{
			SCOPED_TRACE(full_mode ? "fpuFullMode=true" : "fpuFullMode=false");
			EmuConfig.Cpu.Recompiler.fpuFullMode = full_mode;
			eeFprSyncSlotFormat();
			ASSERT_EQ(g_eeFprSlotsRelocated, full_mode);

			RunAndCompare(
				kProgPc, prog,
				[]() {
					fpuRegs.fpr[0].SetWord(0x3FC00000u);  // +1.5
					fpuRegs.fpr[1].SetWord(0x40200000u);  // +2.5
					fpuRegs.fpr[2].SetWord(0xC0500000u);  // -3.25
					fpuRegs.fpr[3].SetWord(0x00000000u);  // +0.0
					fpuRegs.fpr[4].SetWord(0x80000000u);  // -0.0
					fpuRegs.fpr[5].SetWord(0x7F800000u);  // +2^128 (top binade)
					fpuRegs.fpr[6].SetWord(0x7FFFFFFFu);  // +EE max
					fpuRegs.fpr[7].SetWord(0xFF800000u);  // -2^128
					fpuRegs.fpr[8].SetWord(0xFFFFFFFFu);  // -EE max
					fpuRegs.fpr[18].SetWord(0x00000001u); // +min denorm
					fpuRegs.fpr[19].SetWord(0x80000001u); // -min denorm
					fpuRegs.fpr[20].SetWord(0x4EFFFFFFu); // near +2^31
					fpuRegs.fpr[21].SetWord(0x4F000000u); // +2^31 (saturates)
					fpuRegs.fpr[22].SetWord(0xCF000000u); // -2^31
					fpuRegs.fpr[23].SetWord(0xCF800000u); // -2^32 (saturates)
					fpuRegs.fpr[24].SetWord(0x00000000u);
					fpuRegs.fpr[25].SetWord(0x00000001u);
					fpuRegs.fpr[26].SetWord(0xFFFFFFFFu); // -1
					fpuRegs.fpr[27].SetWord(0x7FFFFFFFu); // INT32_MAX
					fpuRegs.fpr[28].SetWord(0x80000000u); // INT32_MIN
					fpuRegs.fpr[29].SetWord(0x01000001u); // rounding boundary
					fpuRegs.ACC.SetWord(0x3F800000u);
				},
				{}, mem_win);
		}
	}

	// Part B: Guard-bit cancellation + Booth 1-ULP multiplier deficit (exact + short-tail + MADD/MSUB).
	{
		std::vector<u32> prog = {
			MFC0(reg::t8, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
		};
		s16 slot = 0;
		auto rec = make_rec(prog, slot);

		// Guard-bit cancellation.
		prog.push_back(SUB_S(10, 0, 1)); rec(10); // 0x00800000 - 0x3F000000 -> 0xBF000000
		prog.push_back(ADD_S(10, 2, 3)); rec(10); // diff=24 unlike signs
		prog.push_back(SUB_S(10, 4, 5)); rec(10); // diff=2 near-equal
		prog.push_back(SUBA_S(0, 1));
		prog.push_back(MADD_S(10, 6, 7)); rec(10); // Booth 1-ULP deficit on exact product (1.0 * 0x3F8002AA)
		prog.push_back(MUL_S(10, 6, 7));  rec(10); // 1.0 * 0x3F8002AA -> 1 ULP low
		prog.push_back(MUL_S(10, 7, 6));  rec(10); // 0x3F8002AA * 1.0 -> exact (asymmetric)
		prog.push_back(MUL_S(10, 8, 7));  rec(10); // short-tail non-exact (k=23, eeMulArray path)
		prog.push_back(MUL_S(10, 9, 11)); rec(10); // short-tail non-exact (k=24, eeMulArray path)
		prog.push_back(MULA_S(8, 7));
		prog.push_back(MADDA_S(6, 7));
		prog.push_back(MSUB_S(12, 8, 7)); rec(12);
		prog.push_back(MSUBA_S(9, 11));
		prog.push_back(MADD_S(12, 6, 7)); rec(12);

		prog.push_back(MFC0(reg::t9, kCp0Count));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(static_cast<size_t>(slot))}};
		RunAndCompare(
			kProgPc, prog,
			[]() {
				fpuRegs.fpr[0].SetWord(0x00800000u);
				fpuRegs.fpr[1].SetWord(0x3F000000u);
				fpuRegs.fpr[2].SetWord(0x3F800000u);
				fpuRegs.fpr[3].SetWord(0xB3800001u);
				fpuRegs.fpr[4].SetWord(0x40000001u);
				fpuRegs.fpr[5].SetWord(0x3F000001u);
				fpuRegs.fpr[6].SetWord(0x3F800000u);  // 1.0
				fpuRegs.fpr[7].SetWord(0x3F8002AAu);  // negative Booth digits 0..4
				fpuRegs.fpr[8].SetWord(0x3F800001u);  // short-tail k=23
				fpuRegs.fpr[9].SetWord(0x3FC00003u);  // short-tail k=24
				fpuRegs.fpr[11].SetWord(0x3FC00555u);
				fpuRegs.ACC.SetWord(0x3F800000u);
			},
			{}, mem_win);
	}

	// Part C: Top-binade overflow/clamp, ADD/SUB vs MUL underflow, MADD/MSUB product-overflow abort, flags.
	{
		std::vector<u32> prog = {
			MFC0(reg::t8, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
		};
		s16 slot = 0;
		auto rec = make_rec(prog, slot);

		prog.push_back(ADD_S(10, 0, 0));  rec(10); // 2^128 + 2^128 -> overflow clamp + O/SO
		prog.push_back(MOV_S(11, 10));    rec(11); // MOV.S leaves O/SO untouched
		prog.push_back(ABS_S(11, 2));     rec(11); // ABS.S clears O/U, preserves SO/SU
		prog.push_back(SUB_S(10, 1, 0));  rec(10); // 0x7FFFFFFF - 0x7F800000 (in-range top binade)
		prog.push_back(ADD_S(10, 1, 4));  rec(10); // 0x7FFFFFFF + 2^104 -> chops to 0x7FFFFFFF (no O)
		prog.push_back(MUL_S(10, 0, 5));  rec(10); // 2^128 * 2.0 -> overflow + O/SO
		prog.push_back(MUL_S(10, 0, 6));  rec(10); // 2^128 * 0.5 -> normal 2^127
		prog.push_back(SUB_S(10, 7, 8));  rec(10); // underflow: ADD/SUB preserves mantissa + U/SU
		prog.push_back(MUL_S(10, 7, 6));  rec(10); // underflow: MUL flushes to +0 + U/SU
		prog.push_back(MUL_S(10, 9, 12)); rec(10); // 1.0 * denorm -> +0, clears U
		// Product-overflow aborts MADD/MSUB/MADDA/MSUBA accumulate.
		prog.push_back(MADD_S(13, 0, 5));  rec(13);
		prog.push_back(MSUB_S(13, 0, 5));  rec(13);
		prog.push_back(MADDA_S(0, 5));     rec(13);
		prog.push_back(MSUBA_S(2, 5));     rec(13);
		prog.push_back(NEG_S(14, 1));      rec(14); // clears O/U

		prog.push_back(MFC0(reg::t9, kCp0Count));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(static_cast<size_t>(slot))}};
		RunAndCompare(
			kProgPc, prog,
			[]() {
				fpuRegs.fpr[0].SetWord(0x7F800000u);  // +2^128
				fpuRegs.fpr[1].SetWord(0x7FFFFFFFu);  // +EE max
				fpuRegs.fpr[2].SetWord(0xFF800000u);  // -2^128
				fpuRegs.fpr[3].SetWord(0xFFFFFFFFu);  // -EE max
				fpuRegs.fpr[4].SetWord(0x73800000u);  // 2^104
				fpuRegs.fpr[5].SetWord(0x40000000u);  // 2.0
				fpuRegs.fpr[6].SetWord(0x3F000000u);  // 0.5
				fpuRegs.fpr[7].SetWord(0x00800003u);  // min normal + 3 ulp
				fpuRegs.fpr[8].SetWord(0x00800001u);  // min normal + 1 ulp
				fpuRegs.fpr[9].SetWord(0x3F800000u);  // 1.0
				fpuRegs.fpr[12].SetWord(0x00000001u); // min denorm
				fpuRegs.ACC.SetWord(0xFF800000u);
			},
			{}, mem_win);
	}

	// Part D: Non-chop host rounding mode (FPRoundMode::Nearest) fallback parity.
	{
		struct ScopedNearestFpcr
		{
			FPControlRegister saved;
			ScopedNearestFpcr() : saved(FPControlRegister::GetCurrent())
			{
				FPControlRegister nearest = saved;
				nearest.SetRoundMode(FPRoundMode::Nearest);
				FPControlRegister::SetCurrent(nearest);
			}
			~ScopedNearestFpcr() { FPControlRegister::SetCurrent(saved); }
		} fpcr_guard;

		std::vector<u32> prog = {
			MFC0(reg::t8, kCp0Count),
			LUI(reg::a0, kScratch >> 16),
		};
		s16 slot = 0;
		auto rec = make_rec(prog, slot);

		prog.push_back(ADD_S(10, 0, 1)); rec(10); // 1.0 + 2^-24 (Nearest rounds vs Chop)
		prog.push_back(ADD_S(10, 2, 3)); rec(10); // 0x7FFFFFFF + 2^104 (Nearest overflows!)
		prog.push_back(SUB_S(10, 0, 1)); rec(10);
		prog.push_back(MUL_S(10, 4, 5)); rec(10);
		prog.push_back(MADD_S(10, 4, 5)); rec(10);
		prog.push_back(MSUB_S(10, 4, 5)); rec(10);
		prog.push_back(CVT_S_W(10, 6));   rec(10);

		prog.push_back(MFC0(reg::t9, kCp0Count));
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(static_cast<size_t>(slot))}};
		RunAndCompare(
			kProgPc, prog,
			[]() {
				fpuRegs.fpr[0].SetWord(0x3F800001u);
				fpuRegs.fpr[1].SetWord(0x33800000u);  // 2^-24
				fpuRegs.fpr[2].SetWord(0x7FFFFFFFu);
				fpuRegs.fpr[3].SetWord(0x73800000u);  // 2^104
				fpuRegs.fpr[4].SetWord(0x3F800003u);
				fpuRegs.fpr[5].SetWord(0x3FC00005u);
				fpuRegs.fpr[6].SetWord(0x01000001u);
				fpuRegs.ACC.SetWord(0x3F800001u);
			},
			{}, mem_win);
	}

	EXPECT_GT(NoJITImprovements::GetTapeFpuOpCountForTest(), 0u);
}

// Until the game ELF starts, intExecute runs its boot loop, which fires the BIOS hooks. That loop must still run
// cached blocks: a cold BIOS boot spent all of its time in execI.
TEST(EeInterpBlockCache, BootLoopRunsCachedBlocksAndFiresEeloadHook)
{
	const ScopedInterpCacheEnv env;
	const u32 main_pc = EELOAD_START + 0x400;
	LoadWords(kProgPc, {ADDIU(reg::t0, reg::zero, 1), ADDIU(reg::t1, reg::t0, 2), J(EELOAD_START), NOP});
	LoadWords(EELOAD_START, {ADDIU(reg::t2, reg::t1, 3), J(kParkingPc), NOP});
	LoadWords(EELOAD_START + 0x9c, {JAL(main_pc)});

	intCpu.Reset();
	ResetAndSeedBase(kProgPc);
	const EeSnapshot pre = EeSnapshot::Capture({});
	for (u32 steps = 0; cpuRegs.pc != kParkingPc && steps < 64; ++steps)
		intCpu.Step();
	const EeSnapshot oracle = EeSnapshot::Capture({});

	intCpu.Reset();
	DrainBlockCycles();
	pre.Restore();
	g_eeloadMain = 0;
	intEeExecuteBootForTest(kParkingPc, 64);
	const u32 found_main = g_eeloadMain;
	g_eeloadMain = 0;

	AssertSnapshotsEqual("boot loop vs oracle", EeSnapshot::Capture({}), oracle);
	EXPECT_EQ(found_main, main_pc) << "the EELOAD_START hook did not fire";
	EXPECT_GT(NoJITImprovements::GetTapeSpecializedOpCountForTest(), 0u) << "the boot loop ran no cached blocks";
}

TEST(EeInterpBlockCache, BootLoopChainsBlocksButStopsAtEveryHookPc)
{
	const ScopedInterpCacheEnv env;
	const u32 main_pc = EELOAD_START + 0x400;
	LoadWords(kProgPc, {
		ADDIU(reg::t0, reg::zero, 3),        // 0
		ADDIU(reg::t0, reg::t0, -1),         // 1: loop, chains into itself
		BNE(reg::t0, reg::zero, Off(2, 1)),  // 2
		NOP,                                 // 3
		J(main_pc),                          // 4: main_pc is no hook yet, so this chains
		NOP,                                 // 5
	});
	LoadWords(main_pc, {ADDIU(reg::t3, reg::t3, 1), J(EELOAD_START), NOP});
	// The EELOAD_START hook makes main_pc a hook; the jump back to it must then reach the dispatcher.
	LoadWords(EELOAD_START, {ADDIU(reg::t2, reg::zero, 7), J(main_pc), NOP});
	LoadWords(EELOAD_START + 0x9c, {JAL(main_pc)});

	intCpu.Reset();
	ResetAndSeedBase(kProgPc);
	ASSERT_NE(NoJITImprovements::LookupOrBuildEEBlock(main_pc), nullptr);
	g_eeloadMain = 0;
	intEeExecuteBootForTest(main_pc, 64);
	const u32 found_main = g_eeloadMain;
	g_eeloadMain = 0;

	EXPECT_EQ(found_main, main_pc) << "the EELOAD_START hook did not fire";
	EXPECT_EQ(cpuRegs.pc, main_pc) << "the second jump to main_pc chained past the dispatcher";
	EXPECT_EQ(cpuRegs.GPR.n.t0.UL[0], 0u);
	EXPECT_EQ(cpuRegs.GPR.n.t2.UL[0], 7u);
	EXPECT_EQ(cpuRegs.GPR.n.t3.UL[0], 1u) << "main_pc ran other than once";
	EXPECT_GT(NoJITImprovements::GetTapeChainCountForTest(), 0u) << "the boot loop chained no blocks";
}

namespace
{
constexpr u32 kSpinData = kScratch;

// An event test that logs the whole EE state, and at fire_at writes the word that ends the spin. Until then it
// comes back every `period` cycles, the first `short_calls` calls after `short_period`; `rearm_now` makes every
// third call due again at once. `on_fire` runs last in the call that fires.
struct SpinEventHook
{
	static inline std::vector<EeSnapshot>* log = nullptr;
	static inline u64 fire_at = 0;
	static inline u64 period = 0;
	static inline bool fired = false;
	static inline bool rearm_now = false;
	static inline u32 short_calls = 0;
	static inline u64 short_period = 0;
	static inline u32 calls = 0;
	static inline void (*on_fire)() = nullptr;

	CpuEventTestFn saved = g_eventTestShared;
	SpinEventHook() { g_eventTestShared = &Run; }
	~SpinEventHook() { g_eventTestShared = saved; }

	static void Run()
	{
		log->push_back(EeSnapshot::Capture({}));
		const bool fires = !fired && cpuRegs.cycle >= fire_at;
		if (fires)
		{
			memWrite32(kSpinData + 4, 1);
			fired = true;
		}
		u64 next = cpuRegs.cycle + period;
		if (!fired && next > fire_at)
			next = fire_at;
		if (++calls <= short_calls)
			next = cpuRegs.cycle + short_period;
		if (rearm_now && (calls % 3) == 0)
			next = cpuRegs.cycle;
		cpuRegs.nextEventCycle = next;
		if (fires && on_fire)
			on_fire();
	}
};

struct SpinRun
{
	std::vector<EeSnapshot> events[3];
	u64 skips = 0;
};

// Runs `prog` against the step interpreter with the spin's words in place and the event N cycles ahead, and
// checks every event test, not only the end, because a skip that crosses an event would show there first.
SpinRun RunSpin(const char* label, const std::vector<u32>& prog, u64 distance, u64 period, bool die,
	const std::function<void()>& extra = {})
{
	SpinRun run;
	SpinEventHook hook;
	SpinEventHook::fire_at = distance;
	SpinEventHook::period = period;
	u32 pass = 0;
	const u64 skips_before = NoJITImprovements::GetSpinSkipCountForTest();
	RunAndCompare(
		kProgPc, prog,
		[&]() {
			cpuRegs.CP0.n.Config = kConfigBase | (die ? kConfigDie : 0u);
			cpuRegs.nextEventCycle = std::min(distance, period);
		},
		[&]() {
			memWrite32(kSpinData + 0, 1);
			memWrite32(kSpinData + 4, 2);
			memWrite32(kSpinData + 8, 0);
			if (extra)
				extra();
			SpinEventHook::fired = false;
			SpinEventHook::calls = 0;
			SpinEventHook::log = &run.events[pass++];
		},
		{}, 1u << 18);
	run.skips = NoJITImprovements::GetSpinSkipCountForTest() - skips_before;

	for (u32 p = 1; p < 3; ++p)
	{
		const std::vector<EeSnapshot>& got = run.events[p];
		const std::vector<EeSnapshot>& want = run.events[0];
		EXPECT_EQ(got.size(), want.size()) << label << " N=" << distance << ": event test count, pass " << p;
		for (size_t i = 0; i < std::min(got.size(), want.size()); ++i)
		{
			const auto diffs = DiffEe(got[i], want[i]);
			EXPECT_TRUE(diffs.empty()) << label << " N=" << distance << ": pass " << p << " event " << i << ": "
									   << (diffs.empty() ? "" : diffs[0]);
			EXPECT_EQ(got[i].regs.cycle, want[i].regs.cycle) << label << " N=" << distance << ": pass " << p
															   << " event " << i;
			if (!diffs.empty() || got[i].regs.cycle != want[i].regs.cycle)
				break;
		}
	}
	return run;
}

// GTA SA's frame wait (0x0034dee8): two loads and a BNEL, a load and a BEQ, a BNE back. A is word 2.
std::vector<u32> SpinProgram()
{
	return {
		LUI(reg::gp, kSpinData >> 16),      // 0
		ADDIU(reg::s0, reg::zero, 0),       // 1
		LW(reg::v1, 0, reg::gp),            // 2: A
		OR(reg::s0, reg::zero, reg::zero),  // 3
		LW(reg::v0, 4, reg::gp),            // 4
		BNEL(reg::v1, reg::v0, Off(5, 10)), // 5
		ADDIU(reg::s0, reg::zero, 1),       // 6
		MFC0(reg::t7, kCp0Count),           // 7: the words are equal
		JR(reg::ra),                        // 8
		NOP,                                // 9
		LW(reg::v0, 8, reg::gp),            // 10: B
		BEQ(reg::v0, reg::zero, Off(11, 14)), // 11
		OR(reg::a0, reg::s0, reg::zero),    // 12
		NOP,                                // 13
		BNE(reg::s0, reg::zero, Off(14, 2)), // 14: C
		LUI(reg::s0, 1),                    // 15
		JR(reg::ra),                        // 16
		NOP,                                // 17
	};
}

// The same spin with `extra` more blocks between B and C, each a forward BEQ over one word (a BEQ to the word after
// its delay slot would be MAY_WAITLOOP), so the lap has one back edge.
std::vector<u32> LongerSpinProgram(u32 extra)
{
	std::vector<u32> prog = SpinProgram();
	prog.resize(14);
	prog[11] = BEQ(reg::v0, reg::zero, Off(11, 14));
	for (u32 k = 0; k < extra; ++k)
	{
		const u32 at = 14 + 3 * k;
		prog.insert(prog.end(), {BEQ(reg::zero, reg::zero, Off(at, at + 3)), OR(reg::a1 + k, reg::a0, reg::zero), NOP});
	}
	const u32 c = static_cast<u32>(prog.size());
	prog.insert(prog.end(), {BNE(reg::s0, reg::zero, Off(c, 2)), LUI(reg::s0, 1), JR(reg::ra), NOP});
	return prog;
}

void ExpectNoSkip(const char* label, const std::vector<u32>& prog, const std::function<void()>& extra = {})
{
	for (const bool die : {true, false})
	{
		const SpinRun run = RunSpin(label, prog, 4096, 1u << 30, die, extra);
		EXPECT_EQ(run.skips, 0u) << label << ": skipped laps";
		EXPECT_FALSE(run.events[0].empty()) << label;
	}
}
} // namespace

// A lap that only reads RAM and lands where it started repeats until an event: the tape may skip whole laps up
// to the last one before the event, and must reach every event test in the same state as the step interpreter.
TEST(EeInterpBlockCache, SpinLoopFastForwardMatchesTheTapeAtEveryEvent)
{
	const ScopedInterpCacheEnv env;
	const std::vector<u32> prog = SpinProgram();
	std::vector<u64> distances;
	for (u64 n = 1; n <= 64; ++n)
		distances.push_back(n);
	for (const u64 n : {97u, 128u, 255u, 1000u, 4096u, 20011u})
		distances.push_back(n);

	u64 skips = 0;
	for (const bool die : {true, false})
	{
		for (const u64 period : {u64{1} << 30, u64{37}})
		{
			for (const u64 n : distances)
				skips += RunSpin("spin", prog, n, period, die).skips;
		}
		EXPECT_GT(RunSpin("spin long", prog, 20011, u64{1} << 30, die).skips, 0u) << "die " << die;
	}
	EXPECT_GT(skips, 0u);

	// Eight blocks still make a lap, and so does one that sets a load's base before the load.
	EXPECT_GT(RunSpin("eight blocks", LongerSpinProgram(5), 20011, u64{1} << 30, true).skips, 0u);
	std::vector<u32> written_base = prog;
	written_base[3] = ADDIU(reg::t3, reg::gp, 0);
	written_base[4] = LW(reg::v0, 4, reg::t3);
	EXPECT_GT(RunSpin("written base", written_base, 20011, u64{1} << 30, true).skips, 0u);

	// After an event at the back edge that is due again at once, the next event test is A's not-taken BEQ, inside
	// the spin. It tests the cycle the last taken exit already tested, so it can only fire as the first test after
	// the tape starts again, before any lap is seen: no skip can span it, and every event must still match.
	{
		const std::vector<u32> beq = {
			LUI(reg::gp, kSpinData >> 16),        // 0
			LW(reg::v1, 0, reg::gp),              // 1: A
			LW(reg::v0, 4, reg::gp),              // 2
			BEQ(reg::v1, reg::v0, Off(3, 9)),     // 3: not taken while the words differ
			NOP,                                  // 4
			LW(reg::t4, 8, reg::gp),              // 5: B
			BEQ(reg::t4, reg::zero, Off(6, 1)),   // 6
			NOP,                                  // 7
			NOP,                                  // 8
			MFC0(reg::t7, kCp0Count),             // 9
			JR(reg::ra),                          // 10
			NOP,                                  // 11
		};
		SpinEventHook::rearm_now = true;
		const SpinRun run = RunSpin("beq event", beq, 20011, 211, true);
		SpinEventHook::rearm_now = false;
		const u32 beq_pc = kProgPc + 4 * 4;
		const size_t at_beq = std::count_if(run.events[0].begin(), run.events[0].end(),
			[&](const EeSnapshot& s) { return s.regs.pc == beq_pc; });
		EXPECT_GT(at_beq, 0u) << "no event test fired at the not-taken BEQ";
	}
}

// Burnout 3's race wait (0x001f24e0): each lap calls a helper through JALR that keeps the smallest wait it was
// handed, with a LUI base and a load, and comes back through JR. Only the first lap stores, so the six blocks after
// it make a lap that may be skipped.
TEST(EeInterpBlockCache, SpinLoopThroughACallIsSkipped)
{
	const ScopedInterpCacheEnv env;
	const u32 helper = kProgPc + 4 * 18;
	const std::vector<u32> prog = {
		LUI(reg::gp, kSpinData >> 16),          // 0
		LUI(reg::s1, helper >> 16),             // 1
		ORI(reg::s1, reg::s1, helper & 0xFFFFu), // 2
		ADDIU(reg::s2, reg::zero, 5),           // 3
		LW(reg::v1, 0, reg::gp),                // 4: A
		OR(reg::s0, reg::zero, reg::zero),      // 5
		LW(reg::v0, 4, reg::gp),                // 6
		BNEL(reg::v1, reg::v0, Off(7, 12)),     // 7
		ADDIU(reg::s0, reg::zero, 1),           // 8
		MFC0(reg::t7, kCp0Count),               // 9: the words are equal
		JR(reg::ra),                            // 10
		NOP,                                    // 11
		JALR(reg::t8, reg::s1),                 // 12: B
		OR(reg::a1, reg::s2, reg::zero),        // 13
		BNE(reg::s0, reg::zero, Off(14, 4)),    // 14: C
		LUI(reg::s0, 1),                        // 15
		JR(reg::ra),                            // 16
		NOP,                                    // 17
		LUI(reg::v1, kSpinData >> 16),          // 18: the helper
		LW(reg::v1, 12, reg::v1),               // 19
		SLTU(reg::v1, reg::a1, reg::v1),        // 20
		BNE(reg::v1, reg::zero, Off(21, 25)),   // 21
		NOP,                                    // 22
		BEQ(reg::zero, reg::zero, Off(23, 28)), // 23
		NOP,                                    // 24
		LUI(reg::v1, kSpinData >> 16),          // 25: a smaller wait
		BEQ(reg::zero, reg::zero, Off(26, 23)), // 26
		SW(reg::a1, 12, reg::v1),               // 27
		JR(reg::t8),                            // 28
		NOP,                                    // 29
	};
	const auto longest = []() { memWrite32(kSpinData + 12, 100); };
	u64 skips = 0;
	for (const bool die : {true, false})
	{
		for (const u64 period : {u64{1} << 30, u64{37}})
		{
			for (const u64 n : {1u, 2u, 3u, 17u, 64u, 97u, 255u, 1000u, 20011u})
				skips += RunSpin("call", prog, n, period, die, longest).skips;
		}
	}
	EXPECT_GT(skips, 0u);

}

// A straight run longer than a block goes on into a second block with the same issue path, so cycles match the step
// interpreter, a spin lap through it can be skipped, and a store into its second block is seen on the next lap.
TEST(EeInterpBlockCache, PathPastTheBlockCapacityIsExact)
{
	const ScopedInterpCacheEnv env;

	// NBA Street Vol. 2's frame wait (0x00374aa8): 256 NOPs between the test of the callback and the back edge.
	{
		std::vector<u32> prog = SpinProgram();
		prog.resize(14);
		prog.insert(prog.end(), 250, NOP);
		const u32 c = static_cast<u32>(prog.size());
		prog.insert(prog.end(), {BNE(reg::s0, reg::zero, Off(c, 2)), LUI(reg::s0, 1), JR(reg::ra), NOP});
		u64 skips = 0;
		for (const bool die : {true, false})
		{
			for (const u64 n : {1u, 97u, 255u, 1000u, 20011u})
				skips += RunSpin("long lap", prog, n, u64{1} << 30, die).skips;
		}
		EXPECT_GT(skips, 0u);
	}

	// Three laps of 200 NOPs and an ADDIU that the first lap's store turns from +1 into +5.
	{
		const u32 patched = ADDIU(reg::t9, reg::t9, 5);
		std::vector<u32> prog = {
			LUI(reg::a0, kProgPc >> 16),
			ORI(reg::a0, reg::a0, kProgPc & 0xFFFFu),
			LUI(reg::t8, patched >> 16),
			ORI(reg::t8, reg::t8, patched & 0xFFFFu),
			ADDIU(reg::s1, reg::zero, 3),
		};
		const u32 lap = static_cast<u32>(prog.size());
		prog.insert(prog.end(), 200, NOP);
		const u32 x = static_cast<u32>(prog.size());
		prog.push_back(ADDIU(reg::t9, reg::t9, 1));
		prog.push_back(SW(reg::t8, static_cast<s16>(4 * x), reg::a0));
		prog.push_back(ADDIU(reg::s1, reg::s1, -1));
		const u32 b = static_cast<u32>(prog.size());
		prog.insert(prog.end(), {BNE(reg::s1, reg::zero, Off(b, lap)), NOP, JR(reg::ra), NOP});

		const RunResult res = RunAndCompare(kProgPc, prog, {}, [&prog]() { LoadWords(kProgPc, prog); });
		EXPECT_EQ(res.oracle.regs.GPR.n.t9.UL[0], 11u);
		const auto* const blk = NoJITImprovements::LookupOrBuildEEBlock(kProgPc + 4 * lap);
		ASSERT_NE(blk, nullptr);
		EXPECT_TRUE(blk->goes_on);
	}
}

// GTA SA's wait is often entered from the dispatcher in the middle of its lap, after an event at one of its first
// exits. A lap that starts inside the tape run proves nothing either way, so it must not count against the loop:
// with twenty events one period apart, some period lands each one on the same exit inside the lap, and the long
// wait after them must still skip.
TEST(EeInterpBlockCache, SpinLoopFastForwardSurvivesTapeEntriesInsideTheLap)
{
	const ScopedInterpCacheEnv env;
	std::vector<u64> skips;
	SpinEventHook::short_calls = 20;
	for (u64 period = 4; period <= 24; ++period)
	{
		SpinEventHook::short_period = period;
		skips.push_back(RunSpin("entries inside the lap", SpinProgram(), 20011, u64{1} << 30, true,
			[]() { cpuRegs.nextEventCycle = 40; }).skips);
	}
	SpinEventHook::short_calls = 0;
	for (size_t i = 0; i < skips.size(); ++i)
		EXPECT_GT(skips[i], 0u) << "events " << (4 + i) << " cycles apart turned the skip off";
}

TEST(EeInterpBlockCache, SpinLoopFastForwardRefusesWhatCanEndTheLap)
{
	const ScopedInterpCacheEnv env;
	const std::vector<u32> base = SpinProgram();

	std::vector<u32> store = base;
	store[12] = SW(reg::s0, 12, reg::gp);
	ExpectNoSkip("a store in the lap", store);

	// A DMAC register (0x1000E000) and a stopped timer's mode (0x10000010) read the same every lap.
	std::vector<u32> mmio = base;
	mmio[1] = LUI(reg::t2, 0x1001);
	mmio[12] = LW(reg::t3, -0x2000, reg::t2);
	ExpectNoSkip("a load from 0x1000E000", mmio);
	std::vector<u32> timer = base;
	timer[1] = LUI(reg::t2, 0x1000);
	timer[12] = LW(reg::t3, 0x10, reg::t2);
	ExpectNoSkip("a load from 0x10000010", timer);

	// Direct-mapped non-RAM (BIOS ROM) loads and ROM blocks must never be spin-skipped or marked pure.
	{
		u32 saved_rom[4] = {};
		std::memcpy(saved_rom, eeMem->ROM, sizeof(saved_rom));
		std::memset(eeMem->ROM, 0, sizeof(saved_rom));
		const u32 rom_val = 0x12345678u;
		std::memcpy(eeMem->ROM, &rom_val, sizeof(rom_val));
		std::vector<u32> bios_load = base;
		bios_load[1] = LUI(reg::t2, 0xBFC0);
		bios_load[12] = LW(reg::t3, 0, reg::t2);
		ExpectNoSkip("a load from direct-mapped BIOS ROM", bios_load);

		constexpr u32 kRomEdgeOffset = 0xFF8u;
		std::memset(eeMem->ROM + kRomEdgeOffset, 0, 8);
		NoJITImprovements::ResetEEBlockCache();
		NoJITImprovements::EEBlockHeader* const rom_hdr = NoJITImprovements::LookupOrBuildEEBlock(0xBFC00000u + kRomEdgeOffset);
		ASSERT_NE(rom_hdr, nullptr);
		EXPECT_EQ(rom_hdr->flags & NoJITImprovements::BLOCK_FLAG_PURE, 0u);
		std::memcpy(eeMem->ROM, saved_rom, sizeof(saved_rom));
	}

	std::vector<u32> counting = base;
	counting[12] = ADDIU(reg::a1, reg::a1, 1);
	ExpectNoSkip("a lap that counts", counting);

	// The BIOS idle loop's head makes the back edge's block MAY_WAITLOOP, which intCheckWaitLoop owns.
	{
		constexpr u32 kHead = 0x81fc0u;
		ExpectNoSkip("a MAY_WAITLOOP block", {J(kHead - 8), NOP}, [&]() { LoadWords(kHead - 8, base); });
	}

	ExpectNoSkip("a lap of nine blocks", LongerSpinProgram(6));

	// The inner back edge sees the same registers on every pass of the outer loop, but the lap it starts leaves
	// through the outer loop's store.
	ExpectNoSkip("a head entered from outside the lap",
		{
			LUI(reg::gp, kSpinData >> 16),        // 0
			ADDIU(reg::s1, reg::zero, 1000),      // 1
			ADDIU(reg::t0, reg::zero, 0),         // 2
			XORI(reg::t0, reg::t0, 1),            // 3: head
			BNE(reg::t0, reg::zero, Off(4, 3)),   // 4
			NOP,                                  // 5
			SW(reg::s1, 12, reg::gp),             // 6
			ADDIU(reg::s1, reg::s1, -1),          // 7
			BNE(reg::s1, reg::zero, Off(8, 3)),   // 8
			NOP,                                  // 9
			JR(reg::ra),                          // 10
			NOP,                                  // 11
		});

	{
		const IopThreadMode saved = IopThread::s_mode;
		IopThread::s_mode = IopThreadMode::Threaded;
		ExpectNoSkip("IOP thread mode Threaded", base);
		IopThread::s_mode = saved;
	}
}

namespace
{
// A delay loop on t0: addiu -1 in the body or in the delay slot, NOPs around it.
std::vector<u32> CountdownProgram(bool step_in_slot, u32 nops)
{
	std::vector<u32> prog = {ADDIU(reg::s0, reg::zero, 1)};
	// A branch first, so the loop head starts a block of its own.
	prog.insert(prog.end(), {BEQ(reg::zero, reg::zero, 2), NOP, NOP});
	const u32 head = static_cast<u32>(prog.size());
	prog.insert(prog.end(), nops, NOP);
	if (!step_in_slot)
		prog.push_back(ADDIU(reg::t0, reg::t0, -1));
	const u32 branch = static_cast<u32>(prog.size());
	prog.push_back(BNE(reg::t0, reg::zero, Off(branch, head)));
	prog.push_back(step_in_slot ? ADDIU(reg::t0, reg::t0, -1) : NOP);
	prog.insert(prog.end(), {MFC0(reg::t7, kCp0Count), JR(reg::ra), NOP});
	return prog;
}

u64 s_countdown_start = 0;
void SeedCountdown()
{
	cpuRegs.GPR.n.t0.UD[0] = s_countdown_start;
}
} // namespace

// A countdown may skip laps, but every event test must see the counter and the cycle of the loop run lap by lap,
// wherever in a lap the event falls due, and whether it changes the counter or takes an interrupt.
TEST(EeInterpBlockCache, CountdownLoopMatchesTheStepInterpreterAtEveryEvent)
{
	const ScopedInterpCacheEnv env;
	const ScopedVectorHandler irq_guard(0x80000200u, {ADDIU(reg::s1, reg::s1, 1), ADDIU(reg::t0, reg::zero, 2), ERET});
	const auto end_loop = []() { cpuRegs.GPR.n.t0.UD[0] = 1; };
	const auto interrupt = []() { cpuException(0x400, cpuRegs.branch); };

	for (const bool slot : {false, true})
	{
		for (const u32 nops : {0u, 3u})
		{
			const std::vector<u32> prog = CountdownProgram(slot, nops);
			for (const u64 start : {u64{0}, u64{1}, u64{2}, u64{3}, u64{40}, u64{0x7FFFFFFF}, u64{0xFFFFFFFF80000000},
					 ~u64{0}, u64{0x100000000}})
			{
				s_countdown_start = start;
				for (u64 distance = 20; distance <= 52; ++distance)
				{
					SpinEventHook::on_fire = (distance & 1) ? +interrupt : +end_loop;
					RunSpin("countdown", prog, distance, (distance % 3) ? u64{1} << 30 : u64{7}, (distance & 2) != 0, SeedCountdown);
				}
			}
			s_countdown_start = ~u64{0};
			SpinEventHook::on_fire = end_loop;
			EXPECT_GT(RunSpin("long countdown", prog, 20011, u64{1} << 30, true, SeedCountdown).skips, 0u)
				<< "slot " << slot << " nops " << nops;
		}
	}
	SpinEventHook::on_fire = nullptr;
}

TEST(EeInterpBlockCache, CountdownLoopSkipsNothingElse)
{
	const ScopedInterpCacheEnv env;
	s_countdown_start = 4000;
	const std::vector<u32> base = CountdownProgram(false, 1); // the step is word 5, the branch word 6, the slot word 7
	const auto no_skip = [](const char* label, const std::vector<u32>& prog) { ExpectNoSkip(label, prog, SeedCountdown); };

	std::vector<u32> by_two = base;
	by_two[5] = ADDIU(reg::t0, reg::t0, -2);
	no_skip("a step of two", by_two);
	std::vector<u32> twice = base;
	twice[4] = twice[5];
	no_skip("two steps a lap", twice);
	std::vector<u32> to_register = base;
	to_register[6] = BNE(reg::t0, reg::t1, Off(6, 4));
	no_skip("a limit in a register", to_register);
	std::vector<u32> other = base;
	other[7] = ADDIU(reg::t2, reg::t2, 1);
	no_skip("a second counter", other);
	std::vector<u32> likely = base;
	likely[6] = BNEL(reg::t0, reg::zero, Off(6, 4));
	no_skip("a likely branch", likely);

	for (const s8 rate : {static_cast<s8>(-1), static_cast<s8>(1)})
	{
		EmuConfig.Speedhacks.EECycleRate = rate;
		EECycleRate::SyncToConfigured();
		no_skip("another EE cycle rate", base);
	}
	EmuConfig.Speedhacks.EECycleRate = 0;
	EECycleRate::SyncToConfigured();

	const IopThreadMode saved = IopThread::s_mode;
	IopThread::s_mode = IopThreadMode::Threaded;
	no_skip("IOP thread mode Threaded", base);
	IopThread::s_mode = saved;
}

// A BC1 branch tests for events when it is taken and not otherwise, likely or not, and a taken one chains.
TEST(EeInterpBlockCache, Bc1BranchesChainAndTestEventsLikeTheStepInterpreter)
{
	const ScopedInterpCacheEnv env;
	std::vector<u32> prog = {ADDIU(reg::s0, reg::zero, 50)};
	const auto all_four = [&prog]() {
		for (const u32 branch : {BC1F(2), BC1T(2), BC1FL(2), BC1TL(2)})
			prog.insert(prog.end(), {branch, ADDIU(reg::t2, reg::t2, 1), ADDIU(reg::t3, reg::t3, 1)});
	};
	prog.push_back(C_EQ_S(0, 0)); // lap head: the condition is set
	all_four();
	prog.push_back(C_EQ_S(0, 1)); // clear
	all_four();
	prog.push_back(ADDIU(reg::s0, reg::s0, -1));
	prog.push_back(BNE(reg::s0, reg::zero, Off(static_cast<u32>(prog.size()), 1)));
	prog.insert(prog.end(), {NOP, JR(reg::ra), NOP});
	const auto seed = []() { fpuRegs.fpr[0].SetWord(0x3F800000u); };

	// Every third event test leaves the next one due at once, so a test at a branch not taken would show.
	SpinEventHook::rearm_now = true;
	const SpinRun run = RunSpin("bc1 events", prog, u64{1} << 20, 1, true, seed);
	SpinEventHook::rearm_now = false;
	EXPECT_GT(run.events[0].size(), 200u);

	// The counter starts over with the cold pass, so it holds two passes of 50 laps with nine exits each.
	RunSpin("bc1 chains", prog, u64{1} << 20, u64{1} << 30, true, seed);
	EXPECT_GT(NoJITImprovements::GetTapeChainCountForTest(), 800u) << "a BC1 branch left the tape";
}

// A sync inside a tape block (an EE counter read, or a COP2 move that runs VU0) charges the cycles of the
// words run so far and keeps the block on the tape: no replay of its prefix through the issue model.
namespace
{
constexpr u32 kRcnt0 = 0x10000000u;

void ResetTimer0()
{
	rcntInit();
	mem32_t v = 0;
	rcntWrite32<0x00>(RCNT0_COUNT, v);
	v = 0x81; // CLKS=bus/16, CUE=1
	rcntWrite32<0x00>(RCNT0_MODE, v);
	nextStartCounter = 0;
	nextDeltaCounter = 0x7FFFFFFF;
}

// Runs prog through RunAndCompare and returns the replays the cached passes made.
u64 RunCountingReplays(const char* label, u32 entry_pc, const std::vector<u32>& prog,
	const std::function<void()>& per_pass = ResetTimer0)
{
	const u64 before = intIssueReplayCountForTest();
	const RunResult res = RunAndCompare(entry_pc, prog, {}, per_pass);
	EXPECT_EQ(res.cached_cold.regs.nextEventCycle, res.oracle.regs.nextEventCycle) << label;
	EXPECT_EQ(res.cached_warm.regs.nextEventCycle, res.oracle.regs.nextEventCycle) << label;
	return intIssueReplayCountForTest() - before;
}

// Body words with issue stalls between them, so every prefix total differs from the word count.
void PushAluRun(std::vector<u32>& prog, u32 n)
{
	for (u32 k = 0; k < n; ++k)
	{
		switch (k % 4)
		{
			case 0: prog.push_back(ADDIU(reg::t2, reg::t2, static_cast<s16>(k + 1))); break;
			case 1: prog.push_back(ADDU(reg::t3, reg::t3, reg::t2)); break;
			case 2: prog.push_back(XOR(reg::t4, reg::t4, reg::t3)); break;
			default: prog.push_back(SLL(reg::t5, reg::t4, 1)); break;
		}
	}
}

std::vector<u32> TwoChargesProgram()
{
	return {
		MFC0(reg::t0, kCp0Count),                  // 0
		LUI(reg::a0, kRcnt0 >> 16),                // 1
		ADDIU(reg::t2, reg::zero, 99),             // 2
		ADDIU(reg::t3, reg::zero, 7),              // 3
		DIV(reg::t2, reg::t3),                     // 4
		LW(reg::t4, 0, reg::a0),                   // 5: first charge
		MFLO(reg::t5),                             // 6: waits for the DIV
		ADDU(reg::t6, reg::t5, reg::t4),           // 7
		MULT(reg::t6, reg::t3),                    // 8
		DIV(reg::t6, reg::t3),                     // 9
		LW(reg::t7, 0, reg::a0),                   // 10: second charge in the same block
		MFLO(reg::s0),                             // 11
		BNE(reg::t4, reg::zero, Off(12, 15)),      // 12
		LW(reg::s1, 0, reg::a0),                   // 13: third charge, in the delay slot
		ADDIU(reg::s7, reg::zero, 0x77),           // 14: skipped
		LW(reg::s2, 0, reg::a0),                   // 15
		ADDIU(reg::s3, reg::zero, 3),              // 16
		BEQL(reg::s3, reg::zero, Off(17, 20)),     // 17: likely, not taken: pays with not_taken_total
		ADDIU(reg::s7, reg::zero, 0x66),           // 18: nullified
		MFC0(reg::t1, kCp0Count),                  // 19
		JR(reg::ra),                               // 20
		NOP,                                       // 21
	};
}

} // namespace

namespace
{
enum class WordAt
{
	First,
	Body,
	TakenSlot,
	NotTakenSlot,
	LikelySlot,
	JumpSlot,
};

constexpr u32 kPatchedWord = 18;
// Words 23 and up land on the next page, so the tape enters there after the overflow and chains to the block with the word.
constexpr u32 kPlacedPad = 1024 - 23;
constexpr u32 kPlacedPc = kProgPc + 4 * kPlacedPad;

// Four laps of short blocks that chain into each other, with `word` at one place of the block that starts at word 15.
// Every lap also overflows in a later body, after a branch not taken and a taken one.
std::vector<u32> PlacedWordProgram(u32 word, WordAt at)
{
	constexpr u32 patch = ADDIU(reg::t6, reg::t6, 0);
	const u32 branch = at == WordAt::NotTakenSlot ? BEQ(reg::s0, reg::zero, Off(20, 23)) :
					   at == WordAt::LikelySlot   ? BNEL(reg::s0, reg::zero, Off(20, 23)) :
					   at == WordAt::JumpSlot     ? JALR(reg::t8, reg::s5) :
													BNE(reg::s0, reg::zero, Off(20, 23));
	const bool in_slot = at != WordAt::First && at != WordAt::Body;
	std::vector<u32> prog(kPlacedPad, NOP);
	prog[0] = J(kPlacedPc);
	prog.insert(prog.end(), {
		ADDIU(reg::s0, reg::zero, 4),                                     // 0
		LUI(reg::a1, kUnmapped >> 16),                                    // 1
		LUI(reg::a2, kRcnt0 >> 16),                                       // 2
		LUI(reg::a3, kPlacedPc >> 16),                                    // 3
		ORI(reg::a3, reg::a3, kPlacedPc & 0xFFFFu),                       // 4
		LUI(reg::t5, 0x7FFF),                                             // 5
		ORI(reg::t5, reg::t5, 0xFFFF),                                    // 6
		LUI(reg::t9, patch >> 16),                                        // 7
		ORI(reg::t9, reg::t9, patch & 0xFFFFu),                           // 8
		ADDIU(reg::s5, reg::a3, 4 * 23),                                  // 9
		ADDIU(reg::t9, reg::t9, 1),                                       // 10: lap head; every lap stores another word
		ADDU(reg::t2, reg::t2, reg::s0),                                  // 11
		BEQ(reg::zero, reg::zero, Off(12, 15)),                           // 12
		ADDIU(reg::s8, reg::s8, -0x1000),                                 // 13: a page down every lap, to kPlacedPc in the last
		ADDIU(reg::s7, reg::s7, 1),                                       // 14: skipped
		at == WordAt::First ? word : ADDIU(reg::t3, reg::t3, 1),          // 15
		ADDU(reg::t3, reg::t3, reg::t2),                                  // 16
		at == WordAt::Body ? word : XOR(reg::t4, reg::t4, reg::t3),       // 17
		patch,                                                            // 18
		SLL(reg::t4, reg::t4, 1),                                         // 19
		branch,                                                           // 20
		in_slot ? word : ADDU(reg::t1, reg::t1, reg::t3),                 // 21
		ADDIU(reg::s6, reg::s6, 1),                                       // 22
		BEQ(reg::s0, reg::zero, Off(23, 29)),                             // 23: not taken
		ADDIU(reg::s6, reg::s6, 2),                                       // 24
		ADDU(reg::t3, reg::t3, reg::s6),                                  // 25
		BEQ(reg::zero, reg::zero, Off(26, 29)),                           // 26
		NOP,                                                              // 27
		ADDIU(reg::s7, reg::s7, 1),                                       // 28: skipped
		ADDIU(reg::s0, reg::s0, -1),                                      // 29
		ADD(reg::v0, reg::t5, reg::t5),                                   // 30: overflows, with EPC at the next word
		ADDU(reg::t4, reg::t4, reg::t3),                                  // 31: so the handler skips this one
		BNE(reg::s0, reg::zero, Off(32, 10)),                             // 32
		ADDIU(reg::t2, reg::t2, 3),                                       // 33
		MFC0(reg::t0, kCp0Count),                                         // 34
		JR(reg::ra),                                                      // 35
		NOP,                                                              // 36
	});
	return prog;
}
} // namespace

// The tape may keep a block's cycles, branch and identity to itself while it runs, but a word that throws, rewrites
// code, leaves the block or reads the clock must find them as the step interpreter has them, in every place a word
// can have. The handler folds EPC, Cause (with BD) and Count of every exception into s2 to s4.
TEST(EeInterpBlockCache, FaultsStoresAndClockReadsSeeExactStateInEveryPlace)
{
	const ScopedInterpCacheEnv env;
	const std::vector<u32> handler = {
		MFC0(reg::k0, kCp0Epc),                  // 0
		MFC0(reg::k1, kCp0Cause),                // 1
		DSLL(reg::s2, reg::s2, 1),               // 2
		DADDU(reg::s2, reg::s2, reg::k0),        // 3
		DSLL(reg::s3, reg::s3, 1),               // 4
		DADDU(reg::s3, reg::s3, reg::k1),        // 5
		BGEZ(reg::k1, Off(6, 9)),                // 6
		ADDIU(reg::k0, reg::k0, 4),              // 7: over the word
		ADDIU(reg::k0, reg::k0, 4),              // 8: and over the slot's branch
		MFC0(reg::k1, kCp0Count),                // 9
		DSLL(reg::s4, reg::s4, 1),               // 10
		DADDU(reg::s4, reg::s4, reg::k1),        // 11
		MTC0(reg::k0, kCp0Epc),                  // 12
		ERET,                                    // 13
	};
	const ScopedVectorHandler tlb_guard(kTlbVector, handler);
	const ScopedVectorHandler common_guard(kCommonVector, handler);

	struct Placed
	{
		const char* name;
		u32 word;
	};
	const Placed words[] = {
		{"TLB miss on a load", LW(reg::v1, 0, reg::a1)},
		{"TLB miss on a quad load", LQ(reg::v1, 0, reg::a1)},
		{"TLB miss on a store", SW(reg::t9, 0, reg::a1)},
		{"overflow", ADD(reg::v0, reg::t5, reg::t5)},
		{"a store into the block", SW(reg::t9, 4 * kPatchedWord, reg::a3)},
		{"a late store into the block", SW(reg::t9, 4 * kPatchedWord, reg::s8)},
		{"a late generic store into the block", SWR(reg::t9, 4 * kPatchedWord, reg::s8)},
		{"an address error", LW(reg::v1, 2, reg::a2)},
		{"a timer read", LW(reg::v1, 0, reg::a2)},
		{"a Count read", MFC0(reg::v1, kCp0Count)},
		{"a generic op", DIV(reg::t3, reg::t2)},
	};
	for (const Placed& placed : words)
	{
		for (const WordAt at : {WordAt::First, WordAt::Body, WordAt::TakenSlot, WordAt::NotTakenSlot, WordAt::LikelySlot, WordAt::JumpSlot})
		{
			const std::vector<u32> prog = PlacedWordProgram(placed.word, at);
			const std::string label = std::string(placed.name) + ", place " + std::to_string(static_cast<int>(at));
			for (const bool die : {true, false})
			{
				for (const u64 period : {u64{1}, u64{9}, u64{1} << 30})
				{
					RunSpin(label.c_str(), prog, u64{1} << 20, period, die, [&prog]() {
						LoadWords(kProgPc, prog);
						ResetTimer0();
						cpuRegs.GPR.n.s8.UD[0] = kPlacedPc + 0x4000u;
					});
				}
			}
		}
	}
}

TEST(EeInterpBlockCache, CounterReadMidBlockStaysOnTheTape)
{
	const ScopedInterpCacheEnv env;
	std::vector<u32> prog = {
		MFC0(reg::t0, kCp0Count),
		LUI(reg::a0, kRcnt0 >> 16),
		ADDIU(reg::t2, reg::zero, 99),
		ADDIU(reg::t3, reg::zero, 7),
		DIV(reg::t2, reg::t3),
	};
	PushAluRun(prog, 12);
	prog.push_back(LW(reg::t6, 0, reg::a0));       // mid-block counter read
	PushAluRun(prog, 12);
	prog.push_back(MFLO(reg::t7));
	prog.push_back(BEQ(reg::zero, reg::zero, 2));  // over the next word
	prog.push_back(ADDU(reg::t8, reg::t6, reg::t7));
	prog.push_back(ADDIU(reg::s7, reg::zero, 0x77));
	prog.push_back(MFC0(reg::t1, kCp0Count));
	prog.push_back(JR(reg::ra));
	prog.push_back(NOP);

	EXPECT_EQ(RunCountingReplays("mid-block read", kProgPc, prog), 0u)
		<< "a counter read replayed its block's prefix instead of staying on the tape";
}

namespace
{
// The first event test resets the CPU, as a settings change or a state load at vsync does.
struct ResetInEventTest
{
	static inline u32 calls = 0;
	CpuEventTestFn saved = g_eventTestShared;
	ResetInEventTest() { g_eventTestShared = &Run; }
	~ResetInEventTest() { g_eventTestShared = saved; }
	static void Run()
	{
		if (++calls == 1)
			intCpu.Reset();
	}
};
} // namespace

TEST(EeInterpBlockCache, CpuResetInAMidBlockEventTestKeepsTheCycleCount)
{
	const ScopedInterpCacheEnv env;
	std::vector<u32> prog = {
		LUI(reg::a0, kRcnt0 >> 16),
		ADDIU(reg::t2, reg::zero, 99),
		ADDIU(reg::t3, reg::zero, 7),
		DIV(reg::t2, reg::t3),
	};
	PushAluRun(prog, 12);
	prog.push_back(LW(reg::t6, 0, reg::a0)); // its event test resets the CPU
	PushAluRun(prog, 12);
	prog.push_back(MFLO(reg::t7));
	prog.push_back(MFC0(reg::t1, kCp0Count));
	prog.push_back(JR(reg::ra));
	prog.push_back(NOP);

	const ResetInEventTest hook;
	const RunResult res = RunAndCompare(
		kProgPc, prog, [] { cpuRegs.nextEventCycle = 1u << 30; },
		[] {
			ResetTimer0();
			ResetInEventTest::calls = 0;
		});
	EXPECT_GE(ResetInEventTest::calls, 1u) << "no event test ran";
	EXPECT_EQ(res.cached_cold.regs.cycle, res.oracle.regs.cycle) << "cold pass";
	EXPECT_EQ(res.cached_warm.regs.cycle, res.oracle.regs.cycle) << "warm pass";
}

TEST(EeInterpBlockCache, TwoChargesInOneBlockCycleExact)
{
	const ScopedInterpCacheEnv env;
	EXPECT_EQ(RunCountingReplays("two charges", kProgPc, TwoChargesProgram()), 0u);

	// A charge in a block that ends without a branch: an MTC0 to Config ends it.
	const std::vector<u32> end_none = {
		LUI(reg::a0, kRcnt0 >> 16),                // 0
		ADDIU(reg::t2, reg::zero, 50),             // 1
		ADDIU(reg::t3, reg::zero, 3),              // 2
		DIV(reg::t2, reg::t3),                     // 3
		LW(reg::t4, 0, reg::a0),                   // 4
		MFLO(reg::t5),                             // 5
		LUI(reg::a1, kConfigDie >> 16),            // 6
		ORI(reg::a1, reg::a1, kConfigBase),        // 7
		MTC0(reg::a1, kCp0Config),                 // 8: same value, ends the block
		LW(reg::t6, 0, reg::a0),                   // 9
		MFC0(reg::t1, kCp0Count),                  // 10
		JR(reg::ra),                               // 11
		NOP,                                       // 12
	};
	EXPECT_EQ(RunCountingReplays("end none", kProgPc, end_none), 0u);
}

TEST(EeInterpBlockCache, ChargeThenExceptionCycleExact)
{
	const ScopedInterpCacheEnv env;
	const std::vector<u32> common_handler = {
		MFC0(reg::k0, kCp0Epc),
		ADDIU(reg::k0, reg::k0, 4),
		MTC0(reg::k0, kCp0Epc),
		ADDIU(reg::s1, reg::s1, 1),
		ERET,
	};
	const ScopedVectorHandler common_guard(kCommonVector, common_handler);

	const std::vector<u32> prog = {
		MFC0(reg::t0, kCp0Count),                  // 0
		LUI(reg::a0, kRcnt0 >> 16),                // 1
		ADDIU(reg::t2, reg::zero, 99),             // 2
		ADDIU(reg::t3, reg::zero, 7),              // 3
		DIV(reg::t2, reg::t3),                     // 4
		LW(reg::t4, 0, reg::a0),                   // 5: charge
		MFLO(reg::t5),                             // 6
		LUI(reg::t6, 0x7FFF),                      // 7
		ORI(reg::t6, reg::t6, 0xFFFF),             // 8
		ADDIU(reg::t7, reg::zero, 1),              // 9
		ADD(reg::t8, reg::t6, reg::t7),            // 10: overflows after the charge -> handler -> ERET to 11
		LW(reg::t9, 0, reg::a0),                   // 11
		ADDIU(reg::t2, reg::zero, 5),              // 12
		LW(reg::v0, 0, reg::a0),                   // 13: charge
		TEQ(reg::zero, reg::zero),                 // 14: traps after the charge -> ERET to 15
		SYSCALL_(0),                               // 15 -> ERET to 16
		MFC0(reg::t1, kCp0Count),                  // 16
		JR(reg::ra),                               // 17
		NOP,                                       // 18
	};
	const RunResult res = RunAndCompare(kProgPc, prog, {}, ResetTimer0);
	EXPECT_EQ(res.cached_cold.regs.GPR.n.s1.UL[0], 3u) << "ADD overflow + TEQ + SYSCALL count";
	EXPECT_EQ(res.cached_cold.regs.nextEventCycle, res.oracle.regs.nextEventCycle);
	EXPECT_EQ(res.cached_warm.regs.nextEventCycle, res.oracle.regs.nextEventCycle);
}

TEST(EeInterpBlockCache, ChargeUnderCycleRateCycleExact)
{
	const ScopedInterpCacheEnv env;
	for (s8 rate = -3; rate <= 3; ++rate)
	{
		EmuConfig.Speedhacks.EECycleRate = rate;
		EECycleRate::SyncToConfigured();
		ASSERT_EQ(EECycleRate::GetEffective(), rate);
		const std::string label = "EECycleRate " + std::to_string(rate);
		EXPECT_EQ(RunCountingReplays(label.c_str(), kProgPc, TwoChargesProgram()), 0u) << label;

		// Repeated taken exits above the short-block threshold exercise the scaled
		// chain, including fractional carry and event cutoffs inside the loop.
		std::vector<u32> body{ADDIU(reg::s0, reg::zero, 65)};
		for (int i = 0; i < 13; i++)
			body.push_back(ADDIU(reg::s1, reg::s1, 1));
		body.insert(body.end(), {ADDIU(reg::s0, reg::s0, -1), BNE(reg::s0, reg::zero, -15), NOP, JR(reg::ra), NOP});
		RunSpin(label.c_str(), body, 41, 37, true);

		// The countdown, the spin and a loop of short blocks keep to the step interpreter's clock at every event test.
		for (const u64 period : {u64{1}, u64{7}, u64{1} << 30})
		{
			RunSpin(label.c_str(), {ADDIU(reg::s0, reg::zero, 400), ADDIU(reg::s0, reg::s0, -1), BNE(reg::s0, reg::zero, -2), NOP,
				JR(reg::ra), NOP}, u64{1} << 20, period, true);
			RunSpin(label.c_str(), SpinProgram(), 3000, period, true);
		}
		if (rate != 0) // at 100% the spin skip takes most laps
			EXPECT_GT(NoJITImprovements::GetTapeChainCountForTest(), 400u) << label << ": taken exits leave the tape";
	}
}

// Ratchet & Clank's handshake with a running VU0 program. The EE polls vf11 for a result, then writes the next input to
// vf1. VU0 takes its own input from vf1 seven cycles after the pair that computes vf11. A VF result leaves the pipe four
// cycles after its pair; an EE that saw it at once wrote vf1 too early, and the game drew its characters as shards.
TEST(EeInterpBlockCache, Cop2ReadWaitsForAVfResultInThePipe)
{
	const ScopedInterpCacheEnv env;
	const auto vu0_saved = std::make_unique<VURegs>(vuRegs[0]);
	const bool saved_uses_handler = g_vu0MemUsesHandler;

	std::vector<vu::VuOp> micro(16, vu::NopPair());
	micro.push_back(vu::VuOp{vu::NopPair().lower, vu::VADD_U(vu::mask::xyzw, 11, 2, 2)});
	micro.insert(micro.end(), 6, vu::NopPair());
	micro.push_back(vu::VuOp{vu::VMOVE_L(vu::mask::xyzw, 10, 1), vu::VNOP_U()});
	micro.insert(micro.end(), 8, vu::NopPair());
	micro.push_back(vu::EBitNopPair());
	micro.push_back(vu::NopPair());
	for (size_t i = 0; i < micro.size(); ++i)
	{
		std::memcpy(vuRegs[0].Micro + i * 8, &micro[i].lower, 4);
		std::memcpy(vuRegs[0].Micro + i * 8 + 4, &micro[i].upper, 4);
	}
	CpuIntVU0.Clear(0, static_cast<u32>(micro.size() * 8));
	vuRegs[0].VI[REG_VPU_STAT].UL = 0;
	for (u32 k = 0; k < 4; ++k)
	{
		vuRegs[0].VF[1].F[k] = 3.0f;
		vuRegs[0].VF[2].F[k] = 1.0f;
		vuRegs[0].VF[11].F[k] = 0.0f;
	}
	const auto vu0_pre = std::make_unique<VURegs>(vuRegs[0]);

	for (const bool defer : {false, true})
	{
		g_vu0MemUsesHandler = defer;
		// Each lead has the poll meet the result at another point in the pipe.
		for (u32 lead = 0; lead < 8; ++lead)
		{
			std::vector<u32> prog = {VCALLMS(0)};
			PushAluRun(prog, lead);
			const u32 poll = static_cast<u32>(prog.size());
			prog.insert(prog.end(), {
				QMFC2(reg::t0, 11),
				NOP,
				BEQ(reg::t0, reg::zero, Off(poll + 2, poll)),
				NOP,
				NOP, NOP, NOP, NOP,
				QMTC2(reg::zero, 1),
				QMFC2_I(reg::s0, 10),
				JR(reg::ra),
				NOP,
			});
			const RunResult res = RunAndCompare(kProgPc, prog, {}, [&vu0_pre]() { vuRegs[0] = *vu0_pre; });
			EXPECT_EQ(res.oracle.regs.GPR.n.s0.UL[0], 0x40400000u) << "lead " << lead << ", deferred syncs " << defer;
		}
	}
	g_vu0MemUsesHandler = saved_uses_handler;
	vuRegs[0] = *vu0_saved;
}

TEST(EeInterpBlockCache, Cop2ReadSyncsAcrossWaitForVfResultWindow)
{
	const ScopedInterpCacheEnv env;
	const auto vu0_saved = std::make_unique<VURegs>(vuRegs[0]);
	const bool saved_uses_handler = g_vu0MemUsesHandler;
	BaseVUmicroCPU* const saved_vu0_cpu = CpuVU0;
	CpuVU0 = &CpuIntVU0;

	// Pair 0 writes vf11 via FMAC (ready = sCycle + 4). Pair 2 overwrites vf11
	// inside the +1..+3 cycle WaitForVfResult window via VMOVE (no FMAC stall).
	const std::vector<vu::VuOp> micro = {
		vu::VuOp{vu::NopPair().lower, vu::VADD_U(vu::mask::xyzw, 11, 2, 2)},
		vu::NopPair(),
		vu::VuOp{vu::VMOVE_L(vu::mask::xyzw, 11, 3), vu::VNOP_U()},
		vu::NopPair(),
		vu::NopPair(),
		vu::EBitNopPair(),
		vu::NopPair(),
	};
	for (size_t i = 0; i < micro.size(); ++i)
	{
		std::memcpy(vuRegs[0].Micro + i * 8, &micro[i].lower, 4);
		std::memcpy(vuRegs[0].Micro + i * 8 + 4, &micro[i].upper, 4);
	}

	auto seed_vu0_running = [&]() {
		CpuIntVU0.Reset();
		CpuIntVU0.Clear(0, static_cast<u32>(micro.size() * 8));
		vuRegs[0].VI[REG_TPC].UL = 0;
		vuRegs[0].VI[REG_VPU_STAT].UL = 1;
		vuRegs[0].flags = 0;
		vuRegs[0].ebit = 0;
		vuRegs[0].branch = 0;
		vuRegs[0].takedelaybranch = false;
		vuRegs[0].cycle = 100;
		for (u32 k = 0; k < 4; ++k)
		{
			vuRegs[0].VF[2].F[k] = 1.0f;  // vf2 + vf2 = 2.0f (0x40000000)
			vuRegs[0].VF[3].F[k] = 7.0f;  // clashing overwrite = 7.0f (0x40E00000)
			vuRegs[0].VF[11].F[k] = 0.0f;
		}
	};

	// Plain vu0Exec stepped to ready (100 + 1 + 4 = 105) sees Pair 2's 7.0f.
	seed_vu0_running();
	while (vuRegs[0].cycle < 105)
		vu0Exec(&vuRegs[0]);
	const u32 oracle_vf11_x = vuRegs[0].VF[11].UL[0];
	ASSERT_EQ(oracle_vf11_x, 0x40E00000u);

	for (const bool defer : {false, true})
	{
		g_vu0MemUsesHandler = defer;
		for (const u64 old_cycle : {u64{101}, u64{102}})
		{
			seed_vu0_running();
			cpuRegs.cycle = old_cycle;
			vu0SyncForTransfer(11, false);
			EXPECT_EQ(cpuRegs.cycle, 105u) << "defer=" << defer << " old_cycle=" << old_cycle;
			EXPECT_EQ(vuRegs[0].VF[11].UL[0], oracle_vf11_x)
				<< "missed clashing pair inside WaitForVfResult window (defer=" << defer
				<< ", old_cycle=" << old_cycle << ")";
		}
	}

	CpuVU0 = saved_vu0_cpu;
	g_vu0MemUsesHandler = saved_uses_handler;
	vuRegs[0] = *vu0_saved;
}

// One block kicks VU0 twice and reads it back three times, with a counter read
// between: every sync charges the words run so far and the block stays on the tape.
TEST(EeInterpBlockCache, TapeCop2SyncKeepsTapeExact)
{
	const ScopedInterpCacheEnv env;
	const auto vu0_saved = std::make_unique<VURegs>(vuRegs[0]);
	const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x40)}};

	// About 60 VU0 cycles: vi1 and vf1 are set at the start, the rest is NOPs.
	std::vector<vu::VuOp> micro = {
		vu::VuOp{vu::VIADDIU_L(1, 1, 0x2A), vu::VADD_U(vu::mask::xyzw, 1, 1, 2)},
	};
	for (int i = 0; i < 57; ++i)
		micro.push_back(vu::NopPair());
	micro.push_back(vu::EBitNopPair());
	micro.push_back(vu::NopPair());
	for (size_t i = 0; i < micro.size(); ++i)
	{
		std::memcpy(vuRegs[0].Micro + i * 8, &micro[i].lower, 4);
		std::memcpy(vuRegs[0].Micro + i * 8 + 4, &micro[i].upper, 4);
	}
	CpuIntVU0.Clear(0, static_cast<u32>(micro.size() * 8));
	vuRegs[0].VI[REG_VPU_STAT].UL = 0;
	vuRegs[0].VI[1].UL = 0;
	for (u32 k = 0; k < 4; ++k)
	{
		vuRegs[0].VF[1].F[k] = 1.5f + static_cast<float>(k);
		vuRegs[0].VF[2].F[k] = 0.25f * static_cast<float>(k + 1);
	}
	const auto vu0_pre = std::make_unique<VURegs>(vuRegs[0]);

	struct VuEnd
	{
		u128 vf[32];
		u32 vi[32];
		u128 acc;
		u64 cycle;
		u32 mac, status, clip;
	};
	auto capture = []() {
		VuEnd e{};
		for (u32 i = 0; i < 32; ++i)
		{
			e.vf[i] = vuRegs[0].VF[i].UQ;
			e.vi[i] = vuRegs[0].VI[i].UL;
		}
		e.acc = vuRegs[0].ACC.UQ;
		e.cycle = vuRegs[0].cycle;
		e.mac = vuRegs[0].macflag;
		e.status = vuRegs[0].statusflag;
		e.clip = vuRegs[0].clipflag;
		return e;
	};
	std::vector<VuEnd> ends;
	int pass = 0;
	// RunAndCompare calls this before each of its three passes, so the end of a
	// pass is read before the next one starts over.
	auto per_pass = [&]() {
		if (pass++ > 0)
			ends.push_back(capture());
		vuRegs[0] = *vu0_pre;
		ResetTimer0();
	};

	std::vector<u32> prog = {
		LUI(reg::a0, kScratch >> 16),
		LUI(reg::a1, kRcnt0 >> 16),
		MFC0(reg::t0, kCp0Count),
		VCALLMS(0),
	};
	PushAluRun(prog, 40);
	prog.push_back(CFC2_I(reg::s0, 1));            // mid-block cfc2.i: finishes VU0
	prog.push_back(ADDIU(reg::s1, reg::s0, 1));
	prog.push_back(VCALLMS(0));
	PushAluRun(prog, 10);
	prog.push_back(CFC2(reg::s2, 1));              // second cfc2: runs VU0 to the EE's cycle
	prog.push_back(LW(reg::s3, 0, reg::a1));       // counter read
	PushAluRun(prog, 6);
	prog.push_back(BEQ(reg::zero, reg::zero, 2));  // over the next word
	prog.push_back(ADDU(reg::s4, reg::s2, reg::s3));
	prog.push_back(ADDIU(reg::s7, reg::zero, 0x77));
	prog.push_back(CFC2_I(reg::s5, 1));
	prog.push_back(SQC2(1, reg::a0, 0x00));
	prog.push_back(MFC0(reg::t1, kCp0Count));
	prog.push_back(JR(reg::ra));
	prog.push_back(NOP);

	const u64 before = intIssueReplayCountForTest();
	const RunResult res = RunAndCompare(kProgPc, prog, {}, per_pass, mem_win);
	ends.push_back(capture());
	const u64 replays = intIssueReplayCountForTest() - before;

	EXPECT_EQ(res.cached_cold.regs.nextEventCycle, res.oracle.regs.nextEventCycle);
	EXPECT_EQ(res.cached_warm.regs.nextEventCycle, res.oracle.regs.nextEventCycle);
	EXPECT_EQ(res.oracle.regs.GPR.n.s0.UL[0], 0x2Au) << "the cfc2.i did not wait for VU0";
	ASSERT_EQ(ends.size(), 3u);
	for (size_t p = 1; p < ends.size(); ++p)
	{
		const char* label = (p == 1) ? "cold" : "warm";
		for (u32 i = 0; i < 32; ++i)
		{
			EXPECT_EQ(std::memcmp(&ends[p].vf[i], &ends[0].vf[i], sizeof(u128)), 0) << label << " VF" << i;
			EXPECT_EQ(ends[p].vi[i], ends[0].vi[i]) << label << " VI" << i;
		}
		EXPECT_EQ(std::memcmp(&ends[p].acc, &ends[0].acc, sizeof(u128)), 0) << label << " ACC";
		EXPECT_EQ(ends[p].cycle, ends[0].cycle) << label << " VU0 cycle";
		EXPECT_EQ(ends[p].mac, ends[0].mac) << label << " MAC flag";
		EXPECT_EQ(ends[p].status, ends[0].status) << label << " status flag";
		EXPECT_EQ(ends[p].clip, ends[0].clip) << label << " clip flag";
	}
	// A scaled mid-block sync consumes the prefix once. Compare both cached
	// runs to the single-step interpreter, including the subsequent branch.
	for (s8 rate = -3; rate <= 3; ++rate)
	{
		if (rate == 0)
			continue;
		SCOPED_TRACE(static_cast<int>(rate));
		EmuConfig.Speedhacks.EECycleRate = rate;
		EECycleRate::SyncToConfigured();
		ends.clear();
		pass = 0;
		RunAndCompare(kProgPc, prog, {}, per_pass, mem_win);
		ends.push_back(capture());
		ASSERT_EQ(ends.size(), 3u);
		for (size_t p = 1; p < ends.size(); ++p)
		{
			EXPECT_EQ(ends[p].cycle, ends[0].cycle);
			EXPECT_EQ(std::memcmp(ends[p].vf, ends[0].vf, sizeof(ends[0].vf)), 0);
			EXPECT_EQ(std::memcmp(ends[p].vi, ends[0].vi, sizeof(ends[0].vi)), 0);
		}
	}
	vuRegs[0] = *vu0_saved;
	EXPECT_EQ(replays, 0u) << "a COP2 sync replayed its block's prefix instead of staying on the tape";
}

TEST(EeInterpBlockCache, SharedLeafReturnAndArgumentSlotsExact)
{
	const ScopedInterpCacheEnv env;
	constexpr u32 leaf = kProgPc + 13 * 4;
	const std::vector<u32> program = {
		DADDU(reg::s0, reg::ra, reg::zero),
		ADDIU(reg::s1, reg::zero, 12),
		LUI(reg::t9, leaf >> 16), ORI(reg::t9, reg::t9, leaf & 0xFFFF),
		JAL(leaf), DADDU(reg::a0, reg::ra, reg::zero), // slot reads the new link
		JALR(reg::ra, reg::t9), ADDU(reg::a0, reg::ra, reg::v0),
		ADDIU(reg::s1, reg::s1, -1),
		BNE(reg::s1, reg::zero, Off(9, 4)), NOP,
		JR(reg::s0), ADDIU(reg::s0, reg::zero, 0), // slot overwrites the jump register
		ADDU(reg::v0, reg::a0, reg::s1),
		JR(reg::ra), ADDIU(reg::v0, reg::v0, -4),
	};
	RunAndCompare(kProgPc, program);
	EXPECT_GE(NoJITImprovements::GetTapeFusedOpCountForTest(), 4u);
}

TEST(EeInterpBlockCache, DescendingRegisterTransfersAndLightingExact)
{
	const ScopedInterpCacheEnv env;
	const std::vector<MemWindow> windows = {{kScratch, std::vector<u8>(0x1100)}};
	const std::vector<u32> program = {
		LUI(reg::a0, kScratch >> 16),
		LQ(reg::t2, 35, reg::a0), LQ(reg::t1, 19, reg::a0), LQ(reg::t0, 3, reg::a0),
		SQ(reg::t2, 0xA0, reg::a0), SQ(reg::t1, 0x90, reg::a0), SQ(reg::t0, 0x80, reg::a0),
		LW(reg::v0, 12, reg::a0), LW(reg::v0, 8, reg::a0), // last load wins
		LWC1(3, 12, reg::a0), LWC1(2, 8, reg::a0), LWC1(1, 4, reg::a0), LWC1(0, 0, reg::a0),
		MUL_S(4, 1, 2), ADD_S(4, 4, 3),
		MUL_S(5, 0, 1), SUB_S(6, 2, 5),
		MAX_S(7, 4, 0), MIN_S(7, 7, 1),
		ADD_S(8, 7, 6), ADD_S(9, 8, 8),
		SWC1(9, 0x1000, reg::a0), SWC1(7, 0xFFC, reg::a0), // page boundary
		JR(reg::ra), NOP,
	};
	for (const u32 edge : {0x3F000000u, 0x00000001u, 0x7FFFFFFFu})
	{
		RunAndCompare(kProgPc, program, [=] {
			memWrite32(kScratch, 0xBF000000u);
			memWrite32(kScratch + 4, 0x3F800000u);
			memWrite32(kScratch + 8, 0x3F400000u);
			memWrite32(kScratch + 12, edge);
		}, {}, windows);
		EXPECT_GE(NoJITImprovements::GetTapeRunOpCountForTest(), 5u);
		EXPECT_GE(NoJITImprovements::GetTapeFpuOpCountForTest(), 8u);
	}
}

TEST(EeInterpBlockCache, VertexHalfwordsScaledIndicesAndLightingExact)
{
	const ScopedInterpCacheEnv env;
	const std::vector<MemWindow> windows = {{kScratch, std::vector<u8>(0x1100)}};
	const std::vector<u32> program = {
		LUI(reg::a0, kScratch >> 16),
		LH(reg::t0, 0, reg::a0), LH(reg::t1, 2, reg::a0),
		LHU(reg::t2, 0, reg::a0), LHU(reg::t3, 2, reg::a0),
		SH(reg::t0, 0xFFE, reg::a0), SH(reg::t1, 0x1000, reg::a0),
		SLL(reg::s0, reg::t1, 18), ADDU(reg::s0, reg::a0, reg::s0),
		DSLL32(reg::s1, reg::t2, 4), OR(reg::s2, reg::s1, reg::t3),
		SLL(reg::s3, reg::t0, 3), ADDU(reg::s4, reg::s3, reg::s3),
		// F0 is writable and F4 does not alias the base register a0.
		LWC1(0, 4, reg::a0), LWC1(4, 8, reg::a0), LWC1(5, 12, reg::a0), LWC1(6, 16, reg::a0),
		MUL_S(7, 0, 4), MUL_S(8, 0, 5),
		ADD_S(9, 4, 7), ADD_S(10, 5, 8),
		MAX_S(9, 9, 0), MAX_S(10, 10, 0),
		MIN_S(9, 9, 5), MIN_S(10, 10, 5),
		SUB_S(11, 10, 9), SUB_S(12, 11, 0), // true dependency
		ADD_S(7, 7, 0), ADD_S(8, 8, 6), // second operand may force a replay
		SWC1(7, 32, reg::a0), SWC1(8, 36, reg::a0), SWC1(12, 40, reg::a0),
		SWC1(7, 0xFFC, reg::a0), SWC1(9, 0x1000, reg::a0), SWC1(10, 0x1004, reg::a0),
		JR(reg::ra), NOP,
	};
	for (const u32 edge : {0x3F800000u, 0x00000001u, 0x7FFFFFFFu})
	{
		RunAndCompare(kProgPc, program, [=] {
			memWrite32(kScratch, 0xFFFF8001u);
			memWrite32(kScratch + 4, 0x3F800000u);
			memWrite32(kScratch + 8, 0xBF400000u);
			memWrite32(kScratch + 12, 0x40400000u);
			memWrite32(kScratch + 16, edge);
		}, {}, windows);
		EXPECT_GE(NoJITImprovements::GetTapeRunOpCountForTest(), 6u);
		EXPECT_GE(NoJITImprovements::GetTapeFusedOpCountForTest(), 8u);
	}
}

TEST(EeInterpBlockCache, VertexTransfersAndMatrixExact)
{
	const ScopedInterpCacheEnv env;
	const auto saved = std::make_unique<VURegs>(vuRegs[0]);
	const std::vector<MemWindow> windows = {{kScratch, std::vector<u8>(0x1200)}};
	for (u32 edge : {0x3F800000u, 0x00800000u, 0x7FFFFFFFu})
	{
		const std::vector<u32> program = {
			LUI(reg::a0, kScratch >> 16),
			LQC2(1, reg::a0, 4), LQC2(2, reg::a0, 20), LQC2(3, reg::a0, 36),
			LQC2(4, reg::a0, 52), LQC2(5, reg::a0, 68),
			VMULAx_C2(15, 1, 5), VMADDAy_C2(15, 2, 5),
			COP2_FMAC(15, 2, 3, 5, 0x3E), // VMADDAz
			VMADDw_C2(15, 5, 4, 5), // destination aliases the broadcast source
			CFC2(reg::t0, REG_MAC_FLAG), CFC2(reg::t1, REG_STATUS_FLAG),
			VMADDx_C2(15, 6, 1, 0), // observe the previous ACC
			SQC2(5, reg::a0, 0x84), SQC2(6, reg::a0, 0x94),
			SQC2(5, reg::a0, 0xFF0), SQC2(0, reg::a0, 0x1000),
			JR(reg::ra), NOP,
		};
		RunAndCompare(kProgPc, program, [&] {
			for (u32 i = 1; i <= 20; ++i)
				memWrite32(kScratch + i * 4, 0x3F000000u + i * 0x10000u);
			memWrite32(kScratch + 76, edge);
		}, [&] {
			vuRegs[0] = *saved;
			vuRegs[0].VI[REG_VPU_STAT].UL = 0;
		}, windows);
		EXPECT_GE(NoJITImprovements::GetTapeRunOpCountForTest(), 3u);
	}
	vuRegs[0] = *saved;
}

TEST(EeInterpBlockCache, Cop2VertexNormalsAndProjectionExact)
{
	const ScopedInterpCacheEnv env;
	const auto saved = std::make_unique<VURegs>(vuRegs[0]);
	const std::vector<MemWindow> windows = {{kScratch, std::vector<u8>(0x80)}};
	for (const u32 mask : {12u, 14u, 15u})
	{
		for (const bool translate : {false, true})
		{
			std::vector<u32> program = {
				LUI(reg::a0, kScratch >> 16),
				VMULAx_C2(mask, 1, 5), VMADDAy_C2(mask, 2, 5),
			};
			if (translate)
			{
				program.push_back(COP2_FMAC(mask, 2, 3, 5, 0x3E)); // VMADDAz
				program.push_back(VMADDw_C2(mask, 5, 4, 5));
			}
			else
				program.push_back(VMADDz_C2(mask, 5, 3, 5));
			program.insert(program.end(), {
				CFC2(reg::t0, REG_MAC_FLAG), CFC2(reg::t1, REG_STATUS_FLAG),
				VMADDx_C2(15, 6, 1, 0), // read ACC including the unmodified W
				VCLIP_C2(5, 5), CFC2(reg::t2, REG_CLIP_FLAG),
				VMAX_C2(15, 7, 5, 1), VMINI_C2(14, 7, 7, 2),
				VFTOI4_C2(15, 8, 7), VITOF0_C2(14, 8, 8),
				COP2_FMAC(15, 12, 8, 8, 0x3D), // VMR32, in place
				SQC2(5, reg::a0, 0), SQC2(6, reg::a0, 16),
				SQC2(7, reg::a0, 32), SQC2(8, reg::a0, 48),
				JR(reg::ra), VMOVE_C2(15, 0, 5), // delay slot, must preserve VF0
			});
			RunAndCompare(kProgPc, program, [] {}, [&] {
				vuRegs[0] = *saved;
				vuRegs[0].VI[REG_VPU_STAT].UL = 0;
				for (u32 i = 1; i <= 5; ++i)
					for (u32 j = 0; j < 4; ++j)
						vuRegs[0].VF[i].F[j] = (i * 4 + j) * 0.125f;
				vuRegs[0].ACC.F[3] = -9.5f;
			}, windows);
		}
	}
	vuRegs[0] = *saved;
}

TEST(EeInterpBlockCache, SequentialQuadRunsAndAffineTransformExact)
{
	const ScopedInterpCacheEnv env;
	const auto saved = std::make_unique<VURegs>(vuRegs[0]);
	const std::vector<MemWindow> windows = {{kScratch, std::vector<u8>(0x180)}};
	const std::vector<u32> program = {
		LUI(reg::a0, kScratch >> 16),
		LQ(reg::t0, 3, reg::a0), LQ(reg::t1, 19, reg::a0), LQ(reg::t2, 35, reg::a0),
		SQ(reg::t0, 0x83, reg::a0), SQ(reg::t1, 0x93, reg::a0), SQ(reg::t2, 0xA3, reg::a0),
		LQC2(1, reg::a0, 4), LQC2(2, reg::a0, 20), LQC2(3, reg::a0, 36),
		LQC2(4, reg::a0, 52), LQC2(5, reg::a0, 68),
		VMULAx_C2(14, 1, 5), VMADDAy_C2(14, 2, 5),
		COP2_FMAC(14, 2, 3, 5, 0x3E), VMADDw_C2(14, 5, 4, 0),
		CFC2(reg::t3, REG_MAC_FLAG), CFC2(reg::t4, REG_STATUS_FLAG),
		SQC2(3, reg::a0, 0x104), SQC2(4, reg::a0, 0x114), SQC2(5, reg::a0, 0x124),
		JR(reg::ra), NOP,
	};
	RunAndCompare(kProgPc, program, [] {
		for (u32 i = 0; i <= 20; ++i)
			memWrite32(kScratch + i * 4, 0x3F000000u + i * 0x10000u);
	}, [&] {
		vuRegs[0] = *saved;
		vuRegs[0].VI[REG_VPU_STAT].UL = 0;
	}, windows);
	vuRegs[0] = *saved;
}

TEST(EeInterpBlockCache, ScalarProjectionAndAccumulationExact)
{
	const ScopedInterpCacheEnv env;
	const auto saved = std::make_unique<VURegs>(vuRegs[0]);
	const std::vector<MemWindow> windows = {{kScratch, std::vector<u8>(0x40)}};
	const std::vector<u32> program = {
		LUI(reg::a0, kScratch >> 16),
		VDIV_C2(0, 1, 1, 2), VWAITQ_C2(),
		VMULq_C2(14, 3, 1), VMULAq_C2(15, 1),
		VMADDi_C2(14, 4, 3), VMSUBq_C2(15, 5, 2),
		CFC2(reg::t0, REG_MAC_FLAG), CFC2(reg::t1, REG_STATUS_FLAG),
		SQC2(3, reg::a0, 0), SQC2(4, reg::a0, 16), SQC2(5, reg::a0, 32),
		JR(reg::ra), NOP,
	};
	RunAndCompare(kProgPc, program, [] {}, [&] {
		vuRegs[0] = *saved;
		vuRegs[0].VI[REG_VPU_STAT].UL = 0;
		vuRegs[0].VI[REG_I].UL = 0xBF400000u;
		vuRegs[0].VF[1].f = {2.0f, -3.5f, 0.0f, 1.5f};
		vuRegs[0].VF[2].f = {-1.0f, 6.0f, 4.5f, -0.0f};
		vuRegs[0].VF[3].F[3] = 7.0f;
		vuRegs[0].VF[4].F[3] = -9.5f;
	}, windows);
	vuRegs[0] = *saved;
}

TEST(EeInterpBlockCache, TapeLqc2Sqc2UnalignedRtZeroAndPageEdgeSmcExact)
{
	const ScopedInterpCacheEnv env;
	const auto vu0_saved = std::make_unique<VURegs>(vuRegs[0]);

	constexpr u32 kCodePage1 = kScratch + 0x1000u; // 0x00021000
	constexpr u32 kCodePage3 = kScratch + 0x3000u; // 0x00023000
	constexpr u32 kSplitVirt = 0x00030000u;
	struct ScopedUnmapPage
	{
		ScopedUnmapPage() { vtlb_VMapUnmap(kSplitVirt + 0x1000u, 0x1000u); }
		~ScopedUnmapPage() { vtlb_VMap(kSplitVirt + 0x1000u, kSplitVirt + 0x1000u, 0x1000u); }
	} unmap_guard;

	auto seed_mem_and_vu0 = [&]() {
		vuRegs[0] = *vu0_saved;
		vuRegs[0].VI[REG_VPU_STAT].UL = 0;

		for (u32 i = 0; i < 64; ++i)
			memWrite32(kScratch + i * 4u, 0xA0000000u + i);

		// Subroutines on pages 0x21 and 0x23 (pages 0x20 and 0x22 remain data-only).
		LoadWords(kCodePage1, {ADDIU(reg::v0, reg::zero, 1), JR(reg::ra), NOP});
		LoadWords(kCodePage3, {ADDIU(reg::v1, reg::zero, 2), JR(reg::ra), NOP});

		// Payloads to store via page-crossing SQC2 at 0x20FF8 and 0x22FF4.
		memWrite32(kScratch + 0x100u, 0x11111111u);
		memWrite32(kScratch + 0x104u, 0x22222222u);
		memWrite32(kScratch + 0x108u, ADDIU(reg::v0, reg::zero, 77));
		memWrite32(kScratch + 0x10Cu, JR(reg::ra));

		memWrite32(kScratch + 0x110u, 0x33333333u);
		memWrite32(kScratch + 0x114u, 0x44444444u);
		memWrite32(kScratch + 0x118u, 0x55555555u);
		memWrite32(kScratch + 0x11Cu, ADDIU(reg::v1, reg::zero, 88));

		// Seed split-page RAM on 0x30FF0..0x30FFF for discontiguous/handler boundary reads.
		for (u32 i = 0; i < 4; ++i)
			memWrite32(kSplitVirt + 0xFF0u + i * 4u, 0xD0000000u + i);
	};

	const std::vector<u32> prog = {
		OR(reg::s8, reg::ra, reg::zero),
		LUI(reg::a0, kScratch >> 16),
		LUI(reg::a1, kSplitVirt >> 16),
		// Warm cached blocks on pages 0x21 and 0x23.
		JAL(kCodePage1),
		NOP,
		JAL(kCodePage3),
		NOP,
		// Unaligned LQC2 (+1, +4), rt==0, and unaligned SQC2 (+1, +4), rt==0.
		LQC2(1, reg::a0, 0x01),
		LQC2(2, reg::a0, 0x04),
		LQC2(0, reg::a0, 0x10),
		SQC2(1, reg::a0, 0x81),
		SQC2(2, reg::a0, 0x94),
		SQC2(0, reg::a0, 0xB0),
		QMFC2(reg::s0, 0),
		// Page-edge LQC2 across 0x20FF4 and 0x20FF8, and across 0x30FF8 (page 1 unmapped).
		LQC2(3, reg::a0, 0x0FF4),
		LQC2(4, reg::a0, 0x0FF8),
		LQC2(7, reg::a1, 0x0FF8),
		SQC2(3, reg::a0, 0xC0),
		SQC2(4, reg::a0, 0xD0),
		SQC2(7, reg::a0, 0xE0),
		// Page-edge SQC2 overwriting 0x21000 (at 0x20FF8) and 0x23000 (at 0x22FF4).
		LQC2(5, reg::a0, 0x100),
		LQC2(6, reg::a0, 0x110),
		SQC2(5, reg::a0, 0x0FF8),
		SQC2(6, reg::a0, 0x2FF4),
		// Re-execute patched pages 0x21 and 0x23: cached blocks must have been invalidated.
		JAL(kCodePage1),
		NOP,
		JAL(kCodePage3),
		NOP,
		JR(reg::s8),
		NOP,
	};

	const std::vector<MemWindow> mem_win = {
		{kScratch, std::vector<u8>(0x4000)},
		{kSplitVirt, std::vector<u8>(0x1000)},
	};
	const u64 transfers_before = NoJITImprovements::GetTapeCop2TransferOpCountForTest();
	const RunResult res = RunAndCompare(kProgPc, prog, seed_mem_and_vu0, {}, mem_win);
	EXPECT_EQ(res.oracle.regs.GPR.n.v0.UL[0], 77u);
	EXPECT_EQ(res.oracle.regs.GPR.n.v1.UL[0], 88u);
	EXPECT_EQ(res.oracle.regs.GPR.n.s0.UL[0], 0u);
	EXPECT_EQ(res.oracle.regs.GPR.n.s0.UL[1], 0u);
	EXPECT_GT(NoJITImprovements::GetTapeCop2TransferOpCountForTest(), transfers_before);
	vuRegs[0] = *vu0_saved;
}

TEST(EeInterpBlockCache, TapeMultHiLoPipe1AndPlzcwExact)
{
	const ScopedInterpCacheEnv env;
	auto mult_rd = [](u32 rd, u32 rs, u32 rt) { return RType(0, rs, rt, rd, 0, 0x18); };
	auto multu_rd = [](u32 rd, u32 rs, u32 rt) { return RType(0, rs, rt, rd, 0, 0x19); };

	const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x200)}};
	const std::vector<u32> prog = {
		LUI(reg::a0, kScratch >> 16),

		// 64-bit MTHI/MTLO/MFHI/MFLO roundtrip and rd==0 guard.
		MTHI(reg::t0),
		MTLO(reg::t1),
		MFHI(reg::s0),
		MFLO(reg::s1),
		MFHI(reg::zero),
		MFLO(reg::zero),
		SD(reg::s0, 0x00, reg::a0),
		SD(reg::s1, 0x08, reg::a0),

		// Pipe-1 MTHI1/MTLO1/MFHI1/MFLO1 roundtrip + non-clobbering of pipe-0 [0].
		MTHI1(reg::t2),
		MTLO1(reg::t3),
		MFHI1(reg::s2),
		MFLO1(reg::s3),
		MFHI1(reg::zero),
		MFLO1(reg::zero),
		MFHI(reg::s4),
		MFLO(reg::s5),
		SD(reg::s2, 0x10, reg::a0),
		SD(reg::s3, 0x18, reg::a0),
		SD(reg::s4, 0x20, reg::a0),
		SD(reg::s5, 0x28, reg::a0),

		// MULT and MULTU with rd!=0 and rd==0 across sign/overflow edges.
		mult_rd(reg::v0, reg::t4, reg::t4),    // 0x80000000 * 0x80000000 (signed)
		MFHI(reg::v1),
		SD(reg::v0, 0x30, reg::a0),
		SD(reg::v1, 0x38, reg::a0),

		mult_rd(reg::zero, reg::t4, reg::t5),  // 0x80000000 * 0xFFFFFFFF (signed, rd==0)
		MFHI(reg::v0),
		MFLO(reg::v1),
		SD(reg::v0, 0x40, reg::a0),
		SD(reg::v1, 0x48, reg::a0),

		multu_rd(reg::v0, reg::t4, reg::t5),   // 0x80000000 * 0xFFFFFFFF (unsigned, bit-31 LO sign-ext)
		MFHI(reg::v1),
		SD(reg::v0, 0x50, reg::a0),
		SD(reg::v1, 0x58, reg::a0),

		multu_rd(reg::zero, reg::t5, reg::t5), // 0xFFFFFFFF * 0xFFFFFFFF (unsigned, rd==0)
		MFHI(reg::v0),
		MFLO(reg::v1),
		SD(reg::v0, 0x60, reg::a0),
		SD(reg::v1, 0x68, reg::a0),

		mult_rd(reg::v0, reg::t6, reg::t7),    // -12345 * 67890 (signed)
		MFHI(reg::v1),
		SD(reg::v0, 0x70, reg::a0),
		SD(reg::v1, 0x78, reg::a0),

		// Seed sentinel into pipe-0 HI/LO, then run all MULT1 / MULTU1 variants.
		MTHI(reg::t0),
		MTLO(reg::t1),

		MULT1(reg::v0, reg::t4, reg::t4),
		MFHI1(reg::v1),
		SD(reg::v0, 0x80, reg::a0),
		SD(reg::v1, 0x88, reg::a0),

		MULT1(reg::zero, reg::t4, reg::t5),
		MFHI1(reg::v0),
		MFLO1(reg::v1),
		SD(reg::v0, 0x90, reg::a0),
		SD(reg::v1, 0x98, reg::a0),

		MULTU1(reg::v0, reg::t4, reg::t5),
		MFHI1(reg::v1),
		SD(reg::v0, 0xA0, reg::a0),
		SD(reg::v1, 0xA8, reg::a0),

		MULTU1(reg::zero, reg::t5, reg::t5),
		MFHI1(reg::v0),
		MFLO1(reg::v1),
		SD(reg::v0, 0xB0, reg::a0),
		SD(reg::v1, 0xB8, reg::a0),

		// Verify pipe-0 HI/LO were untouched by pipe-1 ops.
		MFHI(reg::s6),
		MFLO(reg::s7),
		SD(reg::s6, 0xC0, reg::a0),
		SD(reg::s7, 0xC8, reg::a0),

		// PLZCW edge values (0, -1, 0x80000000, 0x7FFFFFFF, mixed words, rd==0).
		PLZCW(reg::k0, reg::t8),
		PLZCW(reg::k1, reg::t9),
		PLZCW(reg::gp, reg::a1),
		PLZCW(reg::sp, reg::a2),
		PLZCW(reg::s8, reg::a3),
		PLZCW(reg::zero, reg::t8),
		SD(reg::k0, 0xD0, reg::a0),
		SD(reg::k1, 0xD8, reg::a0),
		SD(reg::gp, 0xE0, reg::a0),
		SD(reg::sp, 0xE8, reg::a0),
		SD(reg::s8, 0xF0, reg::a0),

		JR(reg::ra),
		NOP,
	};

	const RunResult res = RunAndCompare(
		kProgPc, prog,
		[]() {
			cpuRegs.GPR.n.t0.UD[0] = UINT64_C(0xDEADBEEFCAFEBABE);
			cpuRegs.GPR.n.t1.UD[0] = UINT64_C(0x8000000100000002);
			cpuRegs.GPR.n.t2.UD[0] = UINT64_C(0x123456789ABCDEF0);
			cpuRegs.GPR.n.t3.UD[0] = UINT64_C(0xFEDCBA9876543210);
			cpuRegs.GPR.n.t4.UD[0] = UINT64_C(0x0000000080000000);
			cpuRegs.GPR.n.t5.UD[0] = UINT64_C(0xFFFFFFFFFFFFFFFF);
			cpuRegs.GPR.n.t6.SD[0] = -12345;
			cpuRegs.GPR.n.t7.SD[0] = 67890;
			cpuRegs.GPR.n.t8.UD[0] = UINT64_C(0xFFFFFFFF00000000); // hi=-1, lo=0 -> both 31
			cpuRegs.GPR.n.t9.UD[0] = UINT64_C(0x7FFFFFFF80000000); // hi=0x7FFFFFFF, lo=0x80000000 -> both 0
			cpuRegs.GPR.n.a1.UD[0] = UINT64_C(0xFFFFFFFE00000001); // hi=-2, lo=1 -> both 30
			cpuRegs.GPR.n.a2.UD[0] = UINT64_C(0xFFFF00000000FFFF); // both 15
			cpuRegs.GPR.n.a3.UD[0] = UINT64_C(0xFFFF800000010000); // hi=16, lo=15
		},
		{}, mem_win);

	EXPECT_EQ(res.oracle.regs.GPR.r[0].UD[0], 0u);
	EXPECT_EQ(res.oracle.regs.GPR.n.s6.UD[0], UINT64_C(0xDEADBEEFCAFEBABE));
	EXPECT_EQ(res.oracle.regs.GPR.n.s7.UD[0], UINT64_C(0x8000000100000002));
	EXPECT_EQ(res.oracle.regs.GPR.n.k0.UL[0], 31u);
	EXPECT_EQ(res.oracle.regs.GPR.n.k0.UL[1], 31u);
	EXPECT_EQ(res.oracle.regs.GPR.n.k1.UL[0], 0u);
	EXPECT_EQ(res.oracle.regs.GPR.n.k1.UL[1], 0u);
	EXPECT_EQ(res.oracle.regs.GPR.n.gp.UL[0], 30u);
	EXPECT_EQ(res.oracle.regs.GPR.n.gp.UL[1], 30u);
	EXPECT_EQ(res.oracle.regs.GPR.n.sp.UL[0], 15u);
	EXPECT_EQ(res.oracle.regs.GPR.n.sp.UL[1], 15u);
	EXPECT_EQ(res.oracle.regs.GPR.n.s8.UL[0], 14u);
	EXPECT_EQ(res.oracle.regs.GPR.n.s8.UL[1], 16u);
	EXPECT_GT(NoJITImprovements::GetTapeSpecializedOpCountForTest(), 0u);
	EXPECT_GT(NoJITImprovements::GetTapeMmiOpCountForTest(), 0u);
}

TEST(EeInterpBlockCache, SkipMpegHackMatchesInCachedAndStepInterpreter)
{
	const ScopedInterpCacheEnv env;
	struct ScopedSkipMpeg
	{
		bool prev;
		explicit ScopedSkipMpeg(bool on) : prev(EmuConfig.Gamefixes.SkipMPEGHack) { EmuConfig.Gamefixes.SkipMPEGHack = on; }
		~ScopedSkipMpeg() { EmuConfig.Gamefixes.SkipMPEGHack = prev; }
	};
	const ScopedSkipMpeg skip_guard(false);

	constexpr u32 kFnPc = kProgPc + 0x100u;
	constexpr u32 kFlagPtr = kScratch + 0x80u;
	constexpr u32 kNaturalV0 = 0x0EADBEEFu;
	constexpr u64 kT0Sentinel = UINT64_C(0xCAFEBABEDEADBEEF);

	LoadWords(kFnPc, {
		LW(reg::t0, 0x40, reg::a0),
		JR(reg::ra),
		LW(reg::v0, 0, reg::t0),
	});
	// Near-miss with offset 0x44 must never be skipped.
	constexpr u32 kNearMissPc = kProgPc + 0x200u;
	LoadWords(kNearMissPc, {
		LW(reg::t0, 0x44, reg::a0),
		JR(reg::ra),
		LW(reg::v0, 0, reg::t0),
	});
	// Caller that calls kFnPc via JAL (exercises chaining and non-zero s_issue entry).
	constexpr u32 kCallerPc = kProgPc;
	LoadWords(kCallerPc, {
		JAL(kFnPc),
		NOP,
		JR(reg::k0),
		NOP,
	});

	auto seed = [&](u32 entry, u32 a0_val) {
		ResetAndSeedBase(entry);
		memWrite32(kScratch + 0x40u, kFlagPtr);
		memWrite32(kScratch + 0x44u, kFlagPtr);
		memWrite32(kFlagPtr, kNaturalV0);
		cpuRegs.GPR.n.a0.UD[0] = a0_val;
		cpuRegs.GPR.n.t0.UD[0] = kT0Sentinel;
		cpuRegs.GPR.n.v0.UD[0] = 0;
		cpuRegs.GPR.n.k0.UD[0] = kParkingPc;
	};

	auto run_step = [&](u32 entry, u32 a0_val) {
		seed(entry, a0_val);
		for (u32 i = 0; i < 64 && cpuRegs.pc != kParkingPc; ++i)
			intCpu.Step();
		EXPECT_EQ(cpuRegs.pc, kParkingPc);
	};

	auto run_cached = [&](u32 entry, u32 a0_val) {
		seed(entry, a0_val);
		const u64 iters = intEeExecuteCachedForTest(kParkingPc, 64);
		EXPECT_LT(iters, 64u);
		EXPECT_EQ(cpuRegs.pc, kParkingPc);
	};

	// 1. SkipMPEGHack = false: both step and cached execute normally.
	intCpu.Reset();
	EmuConfig.Gamefixes.SkipMPEGHack = false;
	run_step(kFnPc, kScratch);
	EXPECT_EQ(cpuRegs.GPR.n.v0.UD[0], static_cast<u64>(kNaturalV0));
	EXPECT_EQ(cpuRegs.GPR.n.t0.UL[0], kFlagPtr);

	run_cached(kCallerPc, kScratch);
	EXPECT_EQ(cpuRegs.GPR.n.v0.UD[0], static_cast<u64>(kNaturalV0));
	EXPECT_EQ(cpuRegs.GPR.n.t0.UL[0], kFlagPtr);

	// 2. Toggle SkipMPEGHack = true WITHOUT resetting intCpu: cache must invalidate,
	//    v0 becomes 1, and [a0+0x40] is never read (even when a0 is unmapped).
	EmuConfig.Gamefixes.SkipMPEGHack = true;
	run_step(kFnPc, kUnmapped);
	EXPECT_EQ(cpuRegs.GPR.n.v0.UD[0], 1u);
	EXPECT_EQ(cpuRegs.GPR.n.t0.UD[0], kT0Sentinel);

	run_cached(kCallerPc, kUnmapped);
	EXPECT_EQ(cpuRegs.GPR.n.v0.UD[0], 1u);
	EXPECT_EQ(cpuRegs.GPR.n.t0.UD[0], kT0Sentinel);

	run_cached(kFnPc, kUnmapped);
	EXPECT_EQ(cpuRegs.GPR.n.v0.UD[0], 1u);
	EXPECT_EQ(cpuRegs.GPR.n.t0.UD[0], kT0Sentinel);

	// 3. Near-miss still executes normally when SkipMPEGHack = true.
	run_step(kNearMissPc, kScratch);
	EXPECT_EQ(cpuRegs.GPR.n.v0.UD[0], static_cast<u64>(kNaturalV0));
	run_cached(kNearMissPc, kScratch);
	EXPECT_EQ(cpuRegs.GPR.n.v0.UD[0], static_cast<u64>(kNaturalV0));

	// 4. Toggle SkipMPEGHack back to false WITHOUT resetting intCpu: cached block must rebuild.
	EmuConfig.Gamefixes.SkipMPEGHack = false;
	run_cached(kCallerPc, kScratch);
	EXPECT_EQ(cpuRegs.GPR.n.v0.UD[0], static_cast<u64>(kNaturalV0));
	EXPECT_EQ(cpuRegs.GPR.n.t0.UL[0], kFlagPtr);

	// 5. Delay slot at kFnPc with SkipMPEGHack = true must NOT trigger the skip (cpuRegs.branch != 0).
	EmuConfig.Gamefixes.SkipMPEGHack = true;
	constexpr u32 kBranchBeforeFn = kFnPc - 4u;
	LoadWords(kBranchBeforeFn, {BEQ(reg::zero, reg::zero, 1)});
	// With offset 1 from kBranchBeforeFn, branch target is kFnPc + 4 (JR ra -> park),
	// while delay slot is kFnPc (lw t0, 0x40(a0)).
	seed(kBranchBeforeFn, kScratch);
	cpuRegs.GPR.n.ra.UD[0] = kParkingPc;
	intCpu.Step(); // BEQ executes delay slot at kFnPc with cpuRegs.branch != 0
	EXPECT_EQ(cpuRegs.GPR.n.t0.UL[0], kFlagPtr);
	EXPECT_EQ(cpuRegs.GPR.n.v0.UD[0], 0u);
}

TEST(EeInterpBlockCache, IntResetAndShutdownZeroBlockCycles)
{
	const ScopedInterpCacheEnv env;
	constexpr u32 kAluPc = kProgPc;
	constexpr u32 kBranchPc = kProgPc + 0x100u;

	std::vector<u32> alu(32, ADDIU(reg::t0, reg::t0, 1));
	LoadWords(kAluPc, alu);
	LoadWords(kBranchPc, {BEQ(reg::zero, reg::zero, 1), NOP, NOP});

	// Baseline: clean cpuBlockCycles == 0.
	intCpu.Reset();
	DrainBlockCycles();
	ResetAndSeedBase(kBranchPc);
	const u64 clean_start = cpuRegs.cycle;
	intCpu.Step();
	const u64 clean_delta = cpuRegs.cycle - clean_start;
	ASSERT_GT(clean_delta, 0u);

	auto dirty_block_cycles = [&]() {
		ResetAndSeedBase(kAluPc);
		for (u32 i = 0; i < 32; ++i)
			intCpu.Step();
	};

	dirty_block_cycles();
	intCpu.Reset();
	ResetAndSeedBase(kBranchPc);
	const u64 reset_start = cpuRegs.cycle;
	intCpu.Step();
	EXPECT_EQ(cpuRegs.cycle - reset_start, clean_delta) << "intReset leaked stale cpuBlockCycles";

	dirty_block_cycles();
	intCpu.Shutdown();
	ResetAndSeedBase(kBranchPc);
	const u64 shutdown_start = cpuRegs.cycle;
	intCpu.Step();
	EXPECT_EQ(cpuRegs.cycle - shutdown_start, clean_delta) << "intShutdown leaked stale cpuBlockCycles";
}

TEST(EeInterpBlockCache, NonChopFpuConfigForcesChopZeroOnInterpreterThread)
{
	const ScopedInterpCacheEnv env;
	const FPControlRegister saved_cfg_fpcr = EmuConfig.Cpu.FPUFPCR;
	const FPControlRegister saved_host_fpcr = FPControlRegister::GetCurrent();
	const bool saved_ee_rec = EmuConfig.Cpu.Recompiler.EnableEE;

	FPControlRegister nearest_no_ftz = FPControlRegister::GetDefault();
	nearest_no_ftz = nearest_no_ftz.SetDenormalsAreZero(false);
	nearest_no_ftz = nearest_no_ftz.SetFlushToZero(false);
	nearest_no_ftz.SetRoundMode(FPRoundMode::Nearest);

	EmuConfig.Cpu.Recompiler.EnableEE = false;
	EmuConfig.Cpu.FPUFPCR = nearest_no_ftz;
	VMManager::Internal::ApplyEEThreadFPCR();

	const FPControlRegister host_now = FPControlRegister::GetCurrent();
	EXPECT_EQ(host_now.GetRoundMode(), FPRoundMode::ChopZero);
	EXPECT_TRUE(host_now.GetFlushToZero());
	// EmuConfig.Cpu.FPUFPCR itself must stay intact for GameDB/recompiler parity.
	EXPECT_EQ(EmuConfig.Cpu.FPUFPCR.bitmask, nearest_no_ftz.bitmask);

	// CVT.S.W on |w| > 2^24 (2^30 + 127 = 0x4000007F): Nearest rounds up to 0x4E800001;
	// PS2 hardware and ChopZero truncate to 0x4E800000.
	const std::vector<u32> prog = {
		LUI(reg::t0, 0x4000),
		ORI(reg::t0, reg::t0, 0x007Fu),
		MTC1(reg::t0, 2),
		CVT_S_W(4, 2),
		MFC1(reg::v0, 4),
		JR(reg::ra),
		NOP,
	};
	const RunResult res = RunAndCompare(kProgPc, prog);
	EXPECT_EQ(res.oracle.regs.GPR.n.v0.UL[0], 0x4E800000u);
	EXPECT_EQ(res.cached_warm.regs.GPR.n.v0.UL[0], 0x4E800000u);

	EmuConfig.Cpu.Recompiler.EnableEE = true;
	VMManager::Internal::ApplyEEThreadFPCR();
	EXPECT_EQ(FPControlRegister::GetCurrent().bitmask, nearest_no_ftz.bitmask);

	EmuConfig.Cpu.Recompiler.EnableEE = saved_ee_rec;
	EmuConfig.Cpu.FPUFPCR = saved_cfg_fpcr;
	FPControlRegister::SetCurrent(saved_host_fpcr);
}

TEST(EeInterpBlockCache, TapeLdlLdrAndSdlSdrFusionExact)
{
	const ScopedInterpCacheEnv env;

	// Part A: LDL+LDR / LDR+LDL / SDL+SDR / SDR+SDL across all 8 byte alignments,
	// plus non-fusion cases (rt == rs load, rt == $zero load, mismatched offsets)
	// and valid fusion for rt == rs / rt == $zero stores.
	{
		std::vector<u32> prog = {
			LUI(reg::a0, kScratch >> 16),
			ORI(reg::a1, reg::a0, 0x100), // SDL+SDR base
			ORI(reg::a2, reg::a0, 0x200), // SDR+SDL base
		};
		// Store all 8 alignments via SDL+SDR and SDR+SDL, load back via LDL+LDR and LDR+LDL.
		const u32 scratch_regs[8] = {reg::t0, reg::t1, reg::t2, reg::t3, reg::t4, reg::t5, reg::t6, reg::t7};
		for (u32 off = 0; off < 8; ++off)
		{
			const s16 immR1 = static_cast<s16>(off * 16u + off);
			const s16 immL1 = static_cast<s16>(immR1 + 7);
			prog.push_back(SDL(scratch_regs[off], immL1, reg::a1));
			prog.push_back(SDR(scratch_regs[off], immR1, reg::a1));

			const s16 immR2 = static_cast<s16>(off * 16u + off);
			const s16 immL2 = static_cast<s16>(immR2 + 7);
			prog.push_back(SDR(scratch_regs[off], immR2, reg::a2));
			prog.push_back(SDL(scratch_regs[off], immL2, reg::a2));
		}
		for (u32 off = 0; off < 8; ++off)
		{
			const s16 immR = static_cast<s16>(off * 16u + off);
			const s16 immL = static_cast<s16>(immR + 7);
			prog.push_back(LDL(reg::s0 + off, immL, reg::a1));
			prog.push_back(LDR(reg::s0 + off, immR, reg::a1));
			// Test LDR+LDL order into a different temp pair.
			const u32 tmp = (off < 4) ? (reg::v0 + (off & 1u)) : reg::k0;
			prog.push_back(LDR(tmp, immR, reg::a2));
			prog.push_back(LDL(tmp, immL, reg::a2));
			prog.push_back(SD(tmp, static_cast<s16>(0x300 + off * 8u), reg::a0));
		}
		// Valid store fusions with rt == rs and rt == $zero.
		prog.push_back(SDL(reg::zero, 0x387, reg::a0));
		prog.push_back(SDR(reg::zero, 0x380, reg::a0));
		prog.push_back(SDL(reg::k1, 0x007, reg::k1));
		prog.push_back(SDR(reg::k1, 0x000, reg::k1));

		// Non-fusing loads: rt == $zero, mismatched offset (immL != immR + 7), and rt == rs.
		prog.push_back(LDL(reg::zero, 0x007, reg::a1));
		prog.push_back(LDR(reg::zero, 0x000, reg::a1));
		prog.push_back(LDL(reg::v0, 0x006, reg::a1));
		prog.push_back(LDR(reg::v0, 0x000, reg::a1));
		prog.push_back(LDL(reg::s7, 0x007, reg::s7));
		prog.push_back(LDR(reg::s7, 0x000, reg::s7));

		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const std::vector<MemWindow> mem_win = {{kScratch, std::vector<u8>(0x400)}};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				for (u32 off = 0; off < 0x400; off += 4)
					memWrite32(kScratch + off, 0xA5A55A5Au ^ (off * 0x01010101u));
				for (u32 i = 0; i < 8; ++i)
					cpuRegs.GPR.r[reg::t0 + i].UD[0] = 0x0123456789ABCDEFULL ^ (0x1111111111111111ULL * i);
				cpuRegs.GPR.n.k1.UD[0] = kScratch + 0x390u;
				cpuRegs.GPR.n.s7.UD[0] = kScratch + 0x100u;
				memWrite64(kScratch + 0x100u, kScratch + 0x200u);
			},
			{}, mem_win);

		for (u32 off = 0; off < 8; ++off)
			EXPECT_EQ(res.cached_cold.regs.GPR.r[reg::s0 + off].UD[0], cpuRegs.GPR.r[reg::s0 + off].UD[0]);
	}

	// Part B: Page-edge 0xFF8 (inside page), 0xFF9..0xFFF (page crossing), and TLB miss on op2.
	{
		constexpr u32 kCrossBase = 0x00020000u;
		constexpr u32 kFaultBase = 0x00080000u;

		struct ScopedUnmapHighPage
		{
			ScopedUnmapHighPage() { vtlb_VMapUnmap(kFaultBase + 0x1000u, 0x1000u); }
			~ScopedUnmapHighPage() { vtlb_VMap(kFaultBase + 0x1000u, kFaultBase + 0x1000u, 0x1000u); }
		} unmap_guard;

		const std::vector<u32> tlb_handler = {
			MFC0(reg::k0, kCp0Epc),
			MFC0(reg::k1, 8), // BadVAddr
			SLL(reg::v0, reg::s6, 3),
			ADDU(reg::v0, reg::a0, reg::v0),
			SW(reg::k0, 0x00, reg::v0),
			SW(reg::k1, 0x04, reg::v0),
			ADDIU(reg::k0, reg::k0, 4),
			MTC0(reg::k0, kCp0Epc),
			ADDIU(reg::s6, reg::s6, 1),
			ERET,
		};
		const ScopedVectorHandler tlb_guard(kTlbVector, tlb_handler);

		std::vector<u32> prog = {
			LUI(reg::a0, kScratch >> 16),
			LUI(reg::a1, kCrossBase >> 16),
			LUI(reg::a2, kFaultBase >> 16),
			// 0xFF8: stays in page (fast fused path).
			SDL(reg::t0, 0x0FFF, reg::a1),
			SDR(reg::t0, 0x0FF8, reg::a1),
			LDL(reg::s0, 0x0FFF, reg::a1),
			LDR(reg::s0, 0x0FF8, reg::a1),
		};
		// 0xFF9..0xFFF: cross page boundary (Slow_PairFallback).
		for (u32 off = 0xFF9u; off <= 0xFFFu; ++off)
		{
			const s16 immR = static_cast<s16>(off);
			const s16 immL = static_cast<s16>(off + 7u);
			prog.push_back(SDL(reg::t1, immL, reg::a1));
			prog.push_back(SDR(reg::t1, immR, reg::a1));
			prog.push_back(LDL(reg::s1, immL, reg::a1));
			prog.push_back(LDR(reg::s1, immR, reg::a1));
			prog.push_back(SD(reg::s1, static_cast<s16>(0x20 + (off - 0xFF9u) * 8u), reg::a0));
		}
		const u32 fault_ldr_idx = static_cast<u32>(prog.size()) + 1u;
		prog.push_back(LDL(reg::s2, 0x1002, reg::a2)); // op1: 0x00081002 -> unmapped -> EPC = fault_ldr_idx - 1
		prog.push_back(LDR(reg::s2, 0x0FFB, reg::a2)); // op2: 0x00080FFB -> mapped
		const u32 fault_sdl_idx = static_cast<u32>(prog.size()) + 1u;
		prog.push_back(SDR(reg::t0, 0x0FFC, reg::a2)); // op1: mapped
		prog.push_back(SDL(reg::t0, 0x1003, reg::a2)); // op2: unmapped -> EPC = fault_sdl_idx
		prog.push_back(JR(reg::ra));
		prog.push_back(NOP);

		const std::vector<MemWindow> mem_win = {
			{kScratch, std::vector<u8>(0x80)},
			{kCrossBase + 0x0FF0u, std::vector<u8>(0x20)},
			{kFaultBase + 0x0FF8u, std::vector<u8>(8)},
		};
		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[]() {
				cpuRegs.GPR.n.t0.UD[0] = 0x1122334455667788ULL;
				cpuRegs.GPR.n.t1.UD[0] = 0x99AABBCCDDEEFF00ULL;
				memWrite64(kFaultBase + 0x0FF8u, 0xCAFEBABEDEADBEEFULL);
			},
			{}, mem_win);

		EXPECT_EQ(res.cached_cold.regs.GPR.n.s6.UL[0], 2u);
		EXPECT_EQ(memRead32(kScratch + 0x00), kProgPc + (fault_ldr_idx - 1u) * 4u);
		EXPECT_EQ(memRead32(kScratch + 0x04), kFaultBase + 0x1000u);
		EXPECT_EQ(memRead32(kScratch + 0x08), kProgPc + fault_sdl_idx * 4u);
		EXPECT_EQ(memRead32(kScratch + 0x0C), kFaultBase + 0x1000u);
	}

	// Part C: Intra-pair SMC where SDL #1 overwrites SDR #2 in the same code page.
	{
		const u32 patch_op2 = ADDIU(reg::s0, reg::zero, 99);
		const std::vector<u32> prog = {
			LUI(reg::a0, kProgPc >> 16),
			ADDIU(reg::a1, reg::a0, 0x10),
			NOP,
			NOP,
			SDL(reg::t2, 0x07, reg::a1), // overwrites idx 4..5 (patch_op2 lands at idx 5)
			SDR(reg::t2, 0x00, reg::a1),
			JR(reg::ra),
			NOP,
		};

		const RunResult res = RunAndCompare(
			kProgPc, prog,
			[&]() {
				cpuRegs.GPR.n.t2.UD[0] = static_cast<u64>(prog[4]) | (static_cast<u64>(patch_op2) << 32);
			},
			[&]() { LoadWords(kProgPc, prog); });

		EXPECT_EQ(res.cached_cold.regs.GPR.n.s0.UL[0], 99u);
		EXPECT_EQ(res.cached_warm.regs.GPR.n.s0.UL[0], 99u);
	}
}
