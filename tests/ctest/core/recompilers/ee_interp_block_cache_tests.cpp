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

#include "Cache.h"
#include "Config.h"
#include "Counters.h"
#include "EECycleRate.h"
#include "Hw.h"
#include "Memory.h"
#include "R3000A.h"
#include "R5900.h"
#include "VU.h"
#include "common/FPControl.h"
#include "ee_divtrace.h"
#include "no-jit-improvements.h"
#include "vtlb.h"

#include <gtest/gtest.h>

#include <cstring>
#include <functional>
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

void DrainBlockCycles()
{
	intUpdateCPUCycles();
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

		// 15,000 * 40 slots = 600,000 > 524,288 forces pool wraparound.
		for (u32 iter = 0; iter < 15000; ++iter)
		{
			NoJITImprovements::InvalidateHostRange(&eeMem->Main[kProgPc], sizeof(u32));
			const auto* const blk = NoJITImprovements::LookupOrBuildEEBlock(kProgPc);
			ASSERT_NE(blk, nullptr);
			ASSERT_EQ(blk->instruction_count, 39u);
		}

		DrainBlockCycles();
		ResetAndSeedBase(kProgPc);
		const u64 iters = intEeExecuteCachedForTest(kParkingPc, 128);
		EXPECT_LT(iters, 128u);
		EXPECT_EQ(cpuRegs.pc, kParkingPc);
		EXPECT_EQ(cpuRegs.GPR.n.v0.UL[0], 38u);
	}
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
