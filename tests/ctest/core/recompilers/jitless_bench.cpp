// SPDX-FileCopyrightText: 2026 ARMSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "harness/MipsEncode.h"
#include "harness/RecompilerTestEnvironment.h"
#include "harness/VuEncode.h"

#include "Config.h"
#include "Gif_Unit.h"
#include "IopCounters.h"
#include "IopMem.h"
#include "MTVU.h"
#include "Memory.h"
#include "R3000A.h"
#include "R5900.h"
#include "VU.h"
#include "VUmicro.h"
#include "common/FPControl.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern s32 psxNextDeltaCounter;
extern u64 psxNextStartCounter;
extern s32 nextDeltaCounter;
extern u64 nextStartCounter;

namespace {

using recompiler_tests::RecompilerTestEnvironment;

constexpr u32 kProgramPc = RecompilerTestEnvironment::kProgramPc;
constexpr u32 kParkingPc = RecompilerTestEnvironment::kParkingPc;

constexpr int kWarmupReps = 3;
constexpr int kTimedReps = 5;

constexpr u64 kFnvOffset = UINT64_C(0xcbf29ce484222325);
constexpr u64 kFnvPrime = UINT64_C(0x100000001b3);

u64 HashU64(u64 h, u64 v)
{
	for (int i = 0; i < 8; ++i)
	{
		h ^= (v >> (i * 8)) & 0xFFu;
		h *= kFnvPrime;
	}
	return h;
}

u64 HashU32(u64 h, u32 v)
{
	for (int i = 0; i < 4; ++i)
	{
		h ^= (v >> (i * 8)) & 0xFFu;
		h *= kFnvPrime;
	}
	return h;
}

u64 HashBytes(u64 h, const void* data, size_t len)
{
	const u8* p = static_cast<const u8*>(data);
	for (size_t i = 0; i < len; ++i)
	{
		h ^= p[i];
		h *= kFnvPrime;
	}
	return h;
}

u32 FloatToBits(float f)
{
	u32 bits = 0;
	std::memcpy(&bits, &f, sizeof(bits));
	return bits;
}

void ResetEeRegsForRun()
{
	std::memset(&cpuRegs, 0, sizeof(cpuRegs));
	std::memset(&fpuRegs, 0, sizeof(fpuRegs));
	fpuRegs.fprc[0] = 0x00002e30;
	cpuRegs.CP0.n.Status.val = (1u << 28) | (1u << 29);
	cpuRegs.GPR.n.ra.UD[0] = static_cast<s64>(static_cast<s32>(kParkingPc));
	cpuRegs.pc = kProgramPc;
	psxRegs.pc = kParkingPc;
	nextStartCounter = 0;
	nextDeltaCounter = 0x7FFFFFFF;
	psxNextStartCounter = 0;
	psxNextDeltaCounter = 0x7FFFFFFF;
	eeFprSyncSlotFormat();
}

void LoadEeProgram(const std::vector<u32>& code)
{
	intCpu.Reset();
	for (size_t i = 0; i < code.size(); ++i)
		memWrite32(kProgramPc + static_cast<u32>(i * 4), code[i]);
}

void LoadIopProgram(const std::vector<u32>& code)
{
	psxInt.Reset();
	for (size_t i = 0; i < code.size(); ++i)
		iopMemWrite32(kProgramPc + static_cast<u32>(i * 4), code[i]);
}

void ResetVuForRun(int idx)
{
	VURegs& vu = vuRegs[idx];
	u8* live_mem = vu.Mem;
	u8* live_micro = vu.Micro;
	std::memset(&vu, 0, sizeof(VURegs));
	vu.Mem = live_mem;
	vu.Micro = live_micro;
	vu.idx = static_cast<uint>(idx);
	vu.VF[0].f.w = 1.0f;
	vu.q.F = 1.0f;
	vu.VI[REG_Q].F = 1.0f;

	const u32 run_bit = (idx == 0) ? 0x1u : 0x100u;
	vuRegs[0].VI[REG_VPU_STAT].UL = run_bit;
	vu.VI[REG_VPU_STAT].UL = run_bit;
}

void LoadVuProgram(int idx, const std::vector<vu::VuOp>& ops)
{
	VURegs& vu = vuRegs[idx];
	const u32 prog_size = (idx == 0) ? VU0_PROGSIZE : VU1_PROGSIZE;
	std::memset(vu.Micro, 0, prog_size);
	for (size_t i = 0; i < ops.size(); ++i)
	{
		const u32 off = static_cast<u32>(i * 8u);
		std::memcpy(vu.Micro + off + 0, &ops[i].lower, 4);
		std::memcpy(vu.Micro + off + 4, &ops[i].upper, 4);
	}
}

void WriteVuMemQuad(int idx, u32 qword_idx, float x, float y, float z, float w)
{
	const float q[4] = {x, y, z, w};
	std::memcpy(vuRegs[idx].Mem + qword_idx * 16u, q, sizeof(q));
}

struct KernelSpec
{
	const char* name;
	u64 guest_insns;
	void (*setup_program)();
	void (*prepare_rep)();
	void (*run)();
	u64 (*checksum)();
};

// 1. ee_alu_loop: 12-insn EE integer ALU + BNE loop (~10M guest insns).
namespace k_ee_alu {

constexpr u32 kIters = 833333;
constexpr u64 kGuestInsns = static_cast<u64>(kIters) * 12u + 2u;

void SetupProgram()
{
	using namespace mips;
	using namespace mips::reg;
	const std::vector<u32> prog = {
		ADDU(t1, t1, t2),
		XOR(t2, t2, t3),
		SLL(t5, t1, 3),
		SRL(t6, t2, 5),
		ADDU(t3, t3, t5),
		SUBU(t4, t4, t6),
		OR(t5, t3, t4),
		AND(t6, t1, t2),
		ADDIU(t4, t4, 0x1357),
		ADDIU(t0, t0, -1),
		BNE(t0, zero, -11),
		XOR(t1, t1, t5),
		JR(ra),
		NOP,
	};
	LoadEeProgram(prog);
}

void PrepareRep()
{
	ResetEeRegsForRun();
	cpuRegs.GPR.n.t0.UD[0] = kIters;
	cpuRegs.GPR.n.t1.UD[0] = 0x12345678u;
	cpuRegs.GPR.n.t2.UD[0] = 0x9ABCDEF0u;
	cpuRegs.GPR.n.t3.UD[0] = 0x0F0F0F0Fu;
	cpuRegs.GPR.n.t4.UD[0] = 0x55AA55AAu;
}

void Run()
{
	const u64 iters = intEeExecuteCachedForTest(kParkingPc, kIters * 4u + 64u);
	if (cpuRegs.pc != kParkingPc || iters >= kIters * 4u + 64u)
	{
		std::fprintf(stderr, "ee_alu_loop failed to park (pc=0x%08x, iters=%" PRIu64 ")\n", cpuRegs.pc, iters);
		std::abort();
	}
}

u64 Checksum()
{
	u64 h = kFnvOffset;
	h = HashU64(h, cpuRegs.GPR.n.t1.UD[0]);
	h = HashU64(h, cpuRegs.GPR.n.t2.UD[0]);
	h = HashU64(h, cpuRegs.GPR.n.t3.UD[0]);
	h = HashU64(h, cpuRegs.GPR.n.t4.UD[0]);
	return h;
}

} // namespace k_ee_alu

// 2. ee_mem_copy: EE LW/SW + LQ/SQ streaming copy across 64 KB RAM (~5M guest insns).
namespace k_ee_mem {

constexpr u32 kSrcAddr = 0x00100000u;
constexpr u32 kDstAddr = 0x00110000u;
constexpr u32 kBytes = 65536u;
constexpr u32 kInnerIters = kBytes / 64u;
constexpr u32 kOuterIters = 272u;
constexpr u64 kGuestInsns = static_cast<u64>(kOuterIters) * (3u + static_cast<u64>(kInnerIters) * 18u + 3u) + 2u;

void SetupProgram()
{
	using namespace mips;
	using namespace mips::ee;
	using namespace mips::reg;
	const std::vector<u32> prog = {
		OR(a0, s0, zero),
		OR(a1, s1, zero),
		OR(t0, s2, zero),
		LW(t2, 0, a0),
		LW(t3, 4, a0),
		LW(t4, 8, a0),
		LW(t5, 12, a0),
		SW(t2, 0, a1),
		SW(t3, 4, a1),
		SW(t4, 8, a1),
		SW(t5, 12, a1),
		LQ(t6, 16, a0),
		LQ(t7, 32, a0),
		LQ(t8, 48, a0),
		SQ(t6, 16, a1),
		SQ(t7, 32, a1),
		SQ(t8, 48, a1),
		ADDIU(a0, a0, 64),
		ADDIU(t0, t0, -1),
		BNE(t0, zero, -17),
		ADDIU(a1, a1, 64),
		ADDIU(t1, t1, -1),
		BNE(t1, zero, -23),
		ADDIU(t9, t9, 1),
		JR(ra),
		NOP,
	};
	LoadEeProgram(prog);

	u32 state = 0x2468ACE1u;
	for (u32 off = 0; off < kBytes; off += 4)
	{
		state = state * 1664525u + 1013904223u;
		memWrite32(kSrcAddr + off, state);
	}
}

void PrepareRep()
{
	ResetEeRegsForRun();
	for (u32 off = 0; off < kBytes; off += 4)
		memWrite32(kDstAddr + off, 0);
	cpuRegs.GPR.n.s0.UD[0] = kSrcAddr;
	cpuRegs.GPR.n.s1.UD[0] = kDstAddr;
	cpuRegs.GPR.n.s2.UD[0] = kInnerIters;
	cpuRegs.GPR.n.t1.UD[0] = kOuterIters;
}

void Run()
{
	const u32 max_iters = static_cast<u32>(kGuestInsns) + 1024u;
	const u64 iters = intEeExecuteCachedForTest(kParkingPc, max_iters);
	if (cpuRegs.pc != kParkingPc || iters >= max_iters)
	{
		std::fprintf(stderr, "ee_mem_copy failed to park (pc=0x%08x, iters=%" PRIu64 ")\n", cpuRegs.pc, iters);
		std::abort();
	}
}

u64 Checksum()
{
	u64 h = kFnvOffset;
	for (u32 off = 0; off < kBytes; off += 4)
	{
		const u32 src_w = memRead32(kSrcAddr + off);
		const u32 dst_w = memRead32(kDstAddr + off);
		if (src_w != dst_w)
		{
			std::fprintf(stderr, "ee_mem_copy mismatch at +0x%x (src=0x%08x dst=0x%08x)\n", off, src_w, dst_w);
			std::abort();
		}
		h = HashU32(h, dst_w);
	}
	h = HashU64(h, cpuRegs.GPR.n.t9.UD[0]);
	return h;
}

} // namespace k_ee_mem

// 3. ee_fpu_mmi: EE LWC1/ADD.S/MUL.S/MADD.S/SWC1 + PADDW/PMULTH loop (~4M guest insns).
namespace k_ee_fpu_mmi {

constexpr u32 kInAddr = 0x00120000u;
constexpr u32 kOutAddr = 0x00130000u;
constexpr u32 kInnerIters = 256u;
constexpr u32 kOuterIters = 1040u;
constexpr u64 kGuestInsns = static_cast<u64>(kOuterIters) * (3u + static_cast<u64>(kInnerIters) * 15u + 3u) + 2u;

void SetupProgram()
{
	using namespace mips;
	using namespace mips::ee;
	using namespace mips::reg;
	const std::vector<u32> prog = {
		OR(a0, s0, zero),
		OR(a1, s1, zero),
		OR(t0, s2, zero),
		LWC1(0, 0, a0),
		LWC1(1, 4, a0),
		LWC1(2, 8, a0),
		LWC1(3, 12, a0),
		MUL_S(4, 0, 1),
		ADD_S(5, 4, 2),
		MADD_S(6, 5, 3),
		SWC1(6, 0, a1),
		PADDW(t2, t2, t3),
		PMULTH(t4, t2, t5),
		PADDW(t3, t3, t4),
		ADDIU(a0, a0, 16),
		ADDIU(t0, t0, -1),
		BNE(t0, zero, -14),
		ADDIU(a1, a1, 4),
		ADDIU(t1, t1, -1),
		BNE(t1, zero, -20),
		PADDW(t5, t5, t6),
		JR(ra),
		NOP,
	};
	LoadEeProgram(prog);

	for (u32 i = 0; i < kInnerIters * 4u; ++i)
	{
		const float val = 0.25f + static_cast<float>((i * 37u + 11u) & 0xFFu) * (1.0f / 256.0f);
		memWrite32(kInAddr + i * 4u, FloatToBits(val));
	}
}

void PrepareRep()
{
	ResetEeRegsForRun();
	for (u32 i = 0; i < kInnerIters; ++i)
		memWrite32(kOutAddr + i * 4u, 0);

	cpuRegs.GPR.n.s0.UD[0] = kInAddr;
	cpuRegs.GPR.n.s1.UD[0] = kOutAddr;
	cpuRegs.GPR.n.s2.UD[0] = kInnerIters;
	cpuRegs.GPR.n.t1.UD[0] = kOuterIters;
	cpuRegs.GPR.n.t2.UD[0] = UINT64_C(0x0011002200330044);
	cpuRegs.GPR.n.t2.UD[1] = UINT64_C(0x0055006600770088);
	cpuRegs.GPR.n.t3.UD[0] = UINT64_C(0x0102030405060708);
	cpuRegs.GPR.n.t3.UD[1] = UINT64_C(0x090A0B0C0D0E0F10);
	cpuRegs.GPR.n.t5.UD[0] = UINT64_C(0x000300050007000B);
	cpuRegs.GPR.n.t5.UD[1] = UINT64_C(0x000D001100130017);
	cpuRegs.GPR.n.t6.UD[0] = UINT64_C(0x0001000200030004);
	cpuRegs.GPR.n.t6.UD[1] = UINT64_C(0x0005000600070008);
	fpuRegs.ACC.SetWord(FloatToBits(0.5f));
}

void Run()
{
	const u32 max_iters = static_cast<u32>(kGuestInsns) + 1024u;
	const u64 iters = intEeExecuteCachedForTest(kParkingPc, max_iters);
	if (cpuRegs.pc != kParkingPc || iters >= max_iters)
	{
		std::fprintf(stderr, "ee_fpu_mmi failed to park (pc=0x%08x, iters=%" PRIu64 ")\n", cpuRegs.pc, iters);
		std::abort();
	}
}

u64 Checksum()
{
	u64 h = kFnvOffset;
	for (u32 i = 0; i < kInnerIters; ++i)
		h = HashU32(h, memRead32(kOutAddr + i * 4u));
	h = HashU64(h, cpuRegs.GPR.n.t2.UD[0]);
	h = HashU64(h, cpuRegs.GPR.n.t2.UD[1]);
	h = HashU64(h, cpuRegs.GPR.n.t3.UD[0]);
	h = HashU64(h, cpuRegs.GPR.n.t3.UD[1]);
	h = HashU64(h, cpuRegs.GPR.n.t4.UD[0]);
	h = HashU64(h, cpuRegs.GPR.n.t4.UD[1]);
	h = HashU64(h, cpuRegs.GPR.n.t5.UD[0]);
	h = HashU64(h, cpuRegs.GPR.n.t5.UD[1]);
	h = HashU32(h, fpuRegs.fpr[6].Word());
	return h;
}

} // namespace k_ee_fpu_mmi

// 4. vu1_micro_skin: 4x4 matrix-vector transform + MAC/clip on VU1 (~2M pairs).
namespace k_vu1_skin {

constexpr u32 kVerts = 256u;
constexpr u32 kOuterIters = 781u;
constexpr u32 kSrcQword = 16u;
constexpr u32 kDstQword = 272u;
constexpr u64 kGuestPairs = 5u + static_cast<u64>(kOuterIters) * (4u + static_cast<u64>(kVerts) * 10u + 2u) + 2u;

void SetupProgram()
{
	using namespace vu;
	const u32 nop_l = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	const std::vector<VuOp> prog = {
		{VLQ_L(mask::xyzw, vf::vf1, vi::vi0, 0), VNOP_U()},
		{VLQ_L(mask::xyzw, vf::vf2, vi::vi0, 1), VNOP_U()},
		{VLQ_L(mask::xyzw, vf::vf3, vi::vi0, 2), VNOP_U()},
		{VLQ_L(mask::xyzw, vf::vf4, vi::vi0, 3), VNOP_U()},
		{VIADDIU_L(vi::vi5, vi::vi0, kOuterIters), VNOP_U()},
		{VIADDI_L(vi::vi5, vi::vi5, -1), VNOP_U()},
		{VIADDIU_L(vi::vi1, vi::vi0, kSrcQword), VNOP_U()},
		{VIADDIU_L(vi::vi2, vi::vi0, kDstQword), VNOP_U()},
		{VIADDIU_L(vi::vi3, vi::vi0, kVerts), VNOP_U()},
		{VLQI_L(mask::xyzw, vf::vf5, vi::vi1), VNOP_U()},
		{VIADDI_L(vi::vi3, vi::vi3, -1), VMULAx_U(mask::xyzw, vf::vf1, vf::vf5)},
		{nop_l, VMADDAy_U(mask::xyzw, vf::vf2, vf::vf5)},
		{nop_l, VMADDAz_U(mask::xyzw, vf::vf3, vf::vf5)},
		{nop_l, VMADDw_U(mask::xyzw, vf::vf6, vf::vf4, vf::vf5)},
		{nop_l, VCLIP_U(vf::vf6, vf::vf6)},
		{VSQI_L(mask::xyzw, vf::vf6, vi::vi2), VADD_U(mask::xyzw, vf::vf7, vf::vf6, vf::vf1)},
		{VFCGET_L(vi::vi4), VMUL_U(mask::xyzw, vf::vf8, vf::vf7, vf::vf2)},
		{VIBNE_L(vi::vi3, vi::vi0, -9), VMAX_U(mask::xyzw, vf::vf9, vf::vf8, vf::vf6)},
		{VIADD_L(vi::vi6, vi::vi6, vi::vi4), VMINI_U(mask::xyzw, vf::vf10, vf::vf9, vf::vf7)},
		{VIBNE_L(vi::vi5, vi::vi0, -15), VNOP_U()},
		{nop_l, VNOP_U()},
		EBit(NopPair()),
		NopPair(),
	};
	LoadVuProgram(1, prog);
}

void PrepareRep()
{
	ResetVuForRun(1);
	std::memset(VU1.Mem, 0, VU1_MEMSIZE);
	WriteVuMemQuad(1, 0, 0.85f, 0.15f, -0.10f, 0.0f);
	WriteVuMemQuad(1, 1, -0.15f, 0.90f, 0.12f, 0.0f);
	WriteVuMemQuad(1, 2, 0.10f, -0.12f, 0.95f, 0.0f);
	WriteVuMemQuad(1, 3, 0.25f, -0.50f, 1.25f, 1.0f);
	for (u32 i = 0; i < kVerts; ++i)
	{
		const float base = static_cast<float>(i) * 0.01f - 1.28f;
		WriteVuMemQuad(1, kSrcQword + i, base, base * 0.75f + 0.3f, -base * 0.5f + 0.6f, 1.0f);
	}
	CpuIntVU1.Reset();
	CpuIntVU1.SetStartPC(0);
}

void Run()
{
	CpuIntVU1.Execute(static_cast<u32>(kGuestPairs) * 4u);
	if ((VU0.VI[REG_VPU_STAT].UL & 0x100u) != 0 || VU1.cycle < kGuestPairs)
	{
		std::fprintf(stderr, "vu1_micro_skin failed to terminate (stat=0x%x cycle=%" PRIu64 ")\n",
			VU0.VI[REG_VPU_STAT].UL, VU1.cycle);
		std::abort();
	}
}

u64 Checksum()
{
	u64 h = kFnvOffset;
	h = HashBytes(h, VU1.Mem + kDstQword * 16u, kVerts * 16u);
	for (u32 r = 6; r <= 10; ++r)
		h = HashBytes(h, &VU1.VF[r], 16u);
	h = HashU32(h, VU1.VI[6].UL & 0xFFFFu);
	h = HashU32(h, VU1.VI[REG_CLIP_FLAG].UL);
	h = HashU32(h, VU1.VI[REG_MAC_FLAG].UL);
	return h;
}

} // namespace k_vu1_skin

// 5. vu0_micro_transform: 4x4 transform + cross/sub/add microprogram on VU0 (~2M pairs).
namespace k_vu0_transform {

constexpr u32 kVerts = 64u;
constexpr u32 kOuterIters = 3125u;
constexpr u32 kSrcQword = 16u;
constexpr u32 kDstQword = 80u;
constexpr u64 kGuestPairs = 5u + static_cast<u64>(kOuterIters) * (4u + static_cast<u64>(kVerts) * 10u + 2u) + 2u;

void SetupProgram()
{
	using namespace vu;
	const u32 nop_l = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	const std::vector<VuOp> prog = {
		{VLQ_L(mask::xyzw, vf::vf1, vi::vi0, 0), VNOP_U()},
		{VLQ_L(mask::xyzw, vf::vf2, vi::vi0, 1), VNOP_U()},
		{VLQ_L(mask::xyzw, vf::vf3, vi::vi0, 2), VNOP_U()},
		{VLQ_L(mask::xyzw, vf::vf4, vi::vi0, 3), VNOP_U()},
		{VIADDIU_L(vi::vi5, vi::vi0, kOuterIters), VNOP_U()},
		{VIADDI_L(vi::vi5, vi::vi5, -1), VNOP_U()},
		{VIADDIU_L(vi::vi1, vi::vi0, kSrcQword), VNOP_U()},
		{VIADDIU_L(vi::vi2, vi::vi0, kDstQword), VNOP_U()},
		{VIADDIU_L(vi::vi3, vi::vi0, kVerts), VNOP_U()},
		{VLQI_L(mask::xyzw, vf::vf5, vi::vi1), VNOP_U()},
		{VIADDI_L(vi::vi3, vi::vi3, -1), VMULAx_U(mask::xyzw, vf::vf1, vf::vf5)},
		{nop_l, VMADDAy_U(mask::xyzw, vf::vf2, vf::vf5)},
		{nop_l, VMADDAz_U(mask::xyzw, vf::vf3, vf::vf5)},
		{nop_l, VMADDw_U(mask::xyzw, vf::vf6, vf::vf4, vf::vf5)},
		{nop_l, VOPMULA_U(mask::xyz, vf::vf6, vf::vf1)},
		{VSQI_L(mask::xyzw, vf::vf6, vi::vi2), VOPMSUB_U(mask::xyz, vf::vf7, vf::vf1, vf::vf6)},
		{VFMOR_L(vi::vi4, vi::vi0), VSUB_U(mask::xyzw, vf::vf8, vf::vf6, vf::vf7)},
		{VIBNE_L(vi::vi3, vi::vi0, -9), VADD_U(mask::xyzw, vf::vf9, vf::vf8, vf::vf4)},
		{VIADD_L(vi::vi6, vi::vi6, vi::vi4), VMUL_U(mask::xyzw, vf::vf10, vf::vf9, vf::vf3)},
		{VIBNE_L(vi::vi5, vi::vi0, -15), VNOP_U()},
		{nop_l, VNOP_U()},
		EBit(NopPair()),
		NopPair(),
	};
	LoadVuProgram(0, prog);
}

void PrepareRep()
{
	ResetVuForRun(0);
	std::memset(VU0.Mem, 0, VU0_MEMSIZE);
	WriteVuMemQuad(0, 0, 0.92f, -0.18f, 0.14f, 0.0f);
	WriteVuMemQuad(0, 1, 0.18f, 0.88f, -0.22f, 0.0f);
	WriteVuMemQuad(0, 2, -0.14f, 0.22f, 0.91f, 0.0f);
	WriteVuMemQuad(0, 3, -0.35f, 0.45f, 0.75f, 1.0f);
	for (u32 i = 0; i < kVerts; ++i)
	{
		const float base = static_cast<float>(i) * 0.03f - 0.96f;
		WriteVuMemQuad(0, kSrcQword + i, base, -base * 0.6f + 0.25f, base * 0.8f + 0.5f, 1.0f);
	}
	CpuIntVU0.Reset();
	CpuIntVU0.SetStartPC(0);
}

void Run()
{
	CpuIntVU0.Execute(static_cast<u32>(kGuestPairs) * 4u);
	if ((VU0.VI[REG_VPU_STAT].UL & 0x1u) != 0 || VU0.cycle < kGuestPairs)
	{
		std::fprintf(stderr, "vu0_micro_transform failed to terminate (stat=0x%x cycle=%" PRIu64 ")\n",
			VU0.VI[REG_VPU_STAT].UL, VU0.cycle);
		std::abort();
	}
}

u64 Checksum()
{
	u64 h = kFnvOffset;
	h = HashBytes(h, VU0.Mem + kDstQword * 16u, kVerts * 16u);
	for (u32 r = 6; r <= 10; ++r)
		h = HashBytes(h, &VU0.VF[r], 16u);
	h = HashU32(h, VU0.VI[6].UL & 0xFFFFu);
	h = HashU32(h, VU0.VI[REG_MAC_FLAG].UL);
	return h;
}

} // namespace k_vu0_transform

// 6. iop_alu_mem: psxInt.ExecuteBlock integer + load/store kernel (~10M IOP insns).
namespace k_iop_alu_mem {

constexpr u32 kBufAddr = 0x00040000u;
constexpr u32 kInnerIters = 256u;
constexpr u32 kOuterIters = 2439u;
constexpr u64 kGuestInsns = static_cast<u64>(kOuterIters) * (2u + static_cast<u64>(kInnerIters) * 16u + 3u) + 2u;

void SetupProgram()
{
	using namespace mips;
	using namespace mips::reg;
	const std::vector<u32> prog = {
		OR(a0, s0, zero),
		OR(t0, s1, zero),
		LW(t2, 0, a0),
		LW(t3, 4, a0),
		LW(t4, 8, a0),
		LW(t5, 12, a0),
		ADDU(t6, t6, t2),
		XOR(t3, t3, t6),
		SLL(t7, t3, 3),
		SRL(t8, t4, 5),
		ADDU(t4, t4, t7),
		SUBU(t5, t5, t8),
		SW(t3, 4, a0),
		SW(t4, 8, a0),
		SW(t5, 12, a0),
		ADDIU(t0, t0, -1),
		BNE(t0, zero, -15),
		ADDIU(a0, a0, 16),
		ADDIU(t1, t1, -1),
		BNE(t1, zero, -20),
		ADDIU(t6, t6, 1),
		JR(ra),
		NOP,
	};
	LoadIopProgram(prog);
}

void PrepareRep()
{
	std::memset(&psxRegs, 0, sizeof(psxRegs));
	psxRegs.pc = kProgramPc;
	psxRegs.GPR.n.ra = kParkingPc;
	psxRegs.GPR.n.s0 = kBufAddr;
	psxRegs.GPR.n.s1 = kInnerIters;
	psxRegs.GPR.n.t1 = kOuterIters;
	psxRegs.GPR.n.t6 = 0x13579BDFu;
	psxNextStartCounter = 0;
	psxNextDeltaCounter = 0x7FFFFFFF;
	psxRegs.iopNextEventCycle = 0x7FFFFFFF;

	u32 state = 0x31415926u;
	for (u32 i = 0; i < kInnerIters * 4u; ++i)
	{
		state = state * 1664525u + 1013904223u;
		iopMemWrite32(kBufAddr + i * 4u, state);
	}
}

void Run()
{
	const s32 ee_cycles = static_cast<s32>(kGuestInsns * 8u);
	psxInt.ExecuteBlock(ee_cycles);
	if (psxRegs.pc != kParkingPc || psxRegs.cycle != kGuestInsns)
	{
		std::fprintf(stderr, "iop_alu_mem mismatch (pc=0x%08x cycle=%" PRIu64 " expected=%" PRIu64 ")\n",
			psxRegs.pc, static_cast<u64>(psxRegs.cycle), kGuestInsns);
		std::abort();
	}
}

u64 Checksum()
{
	u64 h = kFnvOffset;
	for (u32 i = 0; i < kInnerIters * 4u; ++i)
		h = HashU32(h, iopMemRead32(kBufAddr + i * 4u));
	h = HashU32(h, psxRegs.GPR.n.t6);
	return h;
}

} // namespace k_iop_alu_mem

// 7. ee_vu1_mtvu_overlap: alternating EE ALU slices + VU1 skinning kicks,
// comparing synchronous single-thread execution against concurrent MTVU.
namespace k_ee_vu1_mtvu_overlap {

constexpr u32 kSlices = 16u;
constexpr u32 kEeSliceIters = 52083u;
constexpr u32 kVuVerts = 256u;
constexpr u32 kVuOuterIters = 50u;
constexpr u32 kSrcQword = 16u;
constexpr u32 kDstQword = 272u;
constexpr u64 kEeInsnsPerSlice = static_cast<u64>(kEeSliceIters) * 12u + 2u;
constexpr u64 kVuPairsPerSlice = 5u + static_cast<u64>(kVuOuterIters) * (4u + static_cast<u64>(kVuVerts) * 10u + 2u) + 2u;
constexpr u64 kTotalOps = static_cast<u64>(kSlices) * (kEeInsnsPerSlice + kVuPairsPerSlice);

void SetupPrograms()
{
	k_ee_alu::SetupProgram();

	using namespace vu;
	const u32 nop_l = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	const std::vector<VuOp> prog = {
		{VLQ_L(mask::xyzw, vf::vf1, vi::vi0, 0), VNOP_U()},
		{VLQ_L(mask::xyzw, vf::vf2, vi::vi0, 1), VNOP_U()},
		{VLQ_L(mask::xyzw, vf::vf3, vi::vi0, 2), VNOP_U()},
		{VLQ_L(mask::xyzw, vf::vf4, vi::vi0, 3), VNOP_U()},
		{VIADDIU_L(vi::vi5, vi::vi0, kVuOuterIters), VNOP_U()},
		{VIADDI_L(vi::vi5, vi::vi5, -1), VNOP_U()},
		{VIADDIU_L(vi::vi1, vi::vi0, kSrcQword), VNOP_U()},
		{VIADDIU_L(vi::vi2, vi::vi0, kDstQword), VNOP_U()},
		{VIADDIU_L(vi::vi3, vi::vi0, kVuVerts), VNOP_U()},
		{VLQI_L(mask::xyzw, vf::vf5, vi::vi1), VNOP_U()},
		{VIADDI_L(vi::vi3, vi::vi3, -1), VMULAx_U(mask::xyzw, vf::vf1, vf::vf5)},
		{nop_l, VMADDAy_U(mask::xyzw, vf::vf2, vf::vf5)},
		{nop_l, VMADDAz_U(mask::xyzw, vf::vf3, vf::vf5)},
		{nop_l, VMADDw_U(mask::xyzw, vf::vf6, vf::vf4, vf::vf5)},
		{nop_l, VCLIP_U(vf::vf6, vf::vf6)},
		{VSQI_L(mask::xyzw, vf::vf6, vi::vi2), VADD_U(mask::xyzw, vf::vf7, vf::vf6, vf::vf1)},
		{VFCGET_L(vi::vi4), VMUL_U(mask::xyzw, vf::vf8, vf::vf7, vf::vf2)},
		{VIBNE_L(vi::vi3, vi::vi0, -9), VMAX_U(mask::xyzw, vf::vf9, vf::vf8, vf::vf6)},
		{VIADD_L(vi::vi6, vi::vi6, vi::vi4), VMINI_U(mask::xyzw, vf::vf10, vf::vf9, vf::vf7)},
		{VIBNE_L(vi::vi5, vi::vi0, -15), VNOP_U()},
		{nop_l, VNOP_U()},
		EBit(NopPair()),
		NopPair(),
	};
	LoadVuProgram(1, prog);
}

void PrepareRep()
{
	if (vu1Thread.IsOpen())
	{
		vu1Thread.WaitVU();
		vu1Thread.Get_MTVUChanges();
		vu1Thread.Reset();
	}
	gifUnit.Reset();

	ResetEeRegsForRun();
	cpuRegs.GPR.n.t1.UD[0] = 0x12345678u;
	cpuRegs.GPR.n.t2.UD[0] = 0x9ABCDEF0u;
	cpuRegs.GPR.n.t3.UD[0] = 0x0F0F0F0Fu;
	cpuRegs.GPR.n.t4.UD[0] = 0x55AA55AAu;

	ResetVuForRun(1);
	std::memset(VU1.Mem, 0, VU1_MEMSIZE);
	WriteVuMemQuad(1, 0, 0.85f, 0.15f, -0.10f, 0.0f);
	WriteVuMemQuad(1, 1, -0.15f, 0.90f, 0.12f, 0.0f);
	WriteVuMemQuad(1, 2, 0.10f, -0.12f, 0.95f, 0.0f);
	WriteVuMemQuad(1, 3, 0.25f, -0.50f, 1.25f, 1.0f);
	for (u32 i = 0; i < kVuVerts; ++i)
	{
		const float base = static_cast<float>(i) * 0.01f - 1.28f;
		WriteVuMemQuad(1, kSrcQword + i, base, base * 0.75f + 0.3f, -base * 0.5f + 0.6f, 1.0f);
	}
	CpuIntVU1.Reset();
	CpuIntVU1.SetStartPC(0);
}

void RunEeSlice()
{
	cpuRegs.pc = kProgramPc;
	cpuRegs.GPR.n.t0.UD[0] = kEeSliceIters;
	const u64 iters = intEeExecuteCachedForTest(kParkingPc, kEeSliceIters * 4u + 64u);
	if (cpuRegs.pc != kParkingPc || iters >= kEeSliceIters * 4u + 64u)
	{
		std::fprintf(stderr, "ee_vu1_mtvu_overlap EE slice failed to park\n");
		std::abort();
	}
}

void RunMode(bool useMtvu)
{
	EmuConfig.Speedhacks.vuThread = useMtvu;
	EmuConfig.Speedhacks.vu1Instant = true;
	CpuVU1 = &CpuIntVU1;

	if (useMtvu)
	{
		if (!vu1Thread.IsOpen())
			vu1Thread.Open();
		for (u32 s = 0; s < kSlices; ++s)
		{
			vu1Thread.ExecuteVU(0, 0, 0, 0);
			RunEeSlice();
		}
		vu1Thread.WaitVU();
		vu1Thread.Get_MTVUChanges();
	}
	else
	{
		for (u32 s = 0; s < kSlices; ++s)
		{
			VU0.VI[REG_VPU_STAT].UL |= 0x100u;
			VU1.VI[REG_TPC].UL = 0;
			CpuIntVU1.SetStartPC(0);
			CpuIntVU1.Execute(static_cast<u32>(kVuPairsPerSlice) * 4u);
			RunEeSlice();
		}
	}
}

u64 Checksum()
{
	u64 h = k_ee_alu::Checksum();
	h = HashBytes(h, VU1.Mem + kDstQword * 16u, kVuVerts * 16u);
	for (u32 r = 6; r <= 10; ++r)
		h = HashBytes(h, &VU1.VF[r], 16u);
	h = HashU32(h, VU1.VI[6].UL & 0xFFFFu);
	h = HashU32(h, VU1.VI[REG_CLIP_FLAG].UL);
	h = HashU32(h, VU1.VI[REG_MAC_FLAG].UL);
	return h;
}

void RunBenchmark()
{
	SetupPrograms();
	const bool savedVuThread = EmuConfig.Speedhacks.vuThread;
	const bool savedVu1Instant = EmuConfig.Speedhacks.vu1Instant;

	auto measure = [](bool useMtvu, u64& outChecksum) {
		for (int w = 0; w < kWarmupReps; ++w)
		{
			PrepareRep();
			RunMode(useMtvu);
			const u64 csum = Checksum();
			if (w == 0)
				outChecksum = csum;
			else if (csum != outChecksum)
			{
				std::fprintf(stderr, "ee_vu1_mtvu_overlap (%s) warmup mismatch\n", useMtvu ? "mtvu" : "sync");
				std::abort();
			}
		}

		std::array<double, kTimedReps> elapsed_ms{};
		for (int r = 0; r < kTimedReps; ++r)
		{
			PrepareRep();
			const auto t0 = std::chrono::steady_clock::now();
			RunMode(useMtvu);
			const auto t1 = std::chrono::steady_clock::now();
			if (Checksum() != outChecksum)
			{
				std::fprintf(stderr, "ee_vu1_mtvu_overlap (%s) timed mismatch\n", useMtvu ? "mtvu" : "sync");
				std::abort();
			}
			elapsed_ms[r] = std::chrono::duration<double, std::milli>(t1 - t0).count();
		}
		std::sort(elapsed_ms.begin(), elapsed_ms.end());
		return elapsed_ms;
	};

	u64 syncChecksum = 0;
	u64 mtvuChecksum = 0;
	const auto syncMs = measure(false, syncChecksum);
	const auto mtvuMs = measure(true, mtvuChecksum);

	if (syncChecksum != mtvuChecksum)
	{
		std::fprintf(stderr, "ee_vu1_mtvu_overlap sync vs mtvu checksum mismatch (0x%016" PRIx64 " vs 0x%016" PRIx64 ")\n",
			syncChecksum, mtvuChecksum);
		std::abort();
	}

	const double syncMedian = syncMs[kTimedReps / 2];
	const double mtvuMedian = mtvuMs[kTimedReps / 2];
	const double speedup = syncMedian / mtvuMedian;
	const double mtvuMips = (static_cast<double>(kTotalOps) / 1.0e6) / (mtvuMedian / 1.0e3);
	const double nsPerOp = (mtvuMedian * 1.0e6) / static_cast<double>(kTotalOps);

	std::printf("ee_vu1_mtvu_overlap, %.3f, %.3f, %.3f, %.2f, %.2f, 0x%016" PRIx64 " (sync_ms=%.3f, mtvu_ms=%.3f, speedup=%.2fx)\n",
		mtvuMedian, mtvuMs.front(), mtvuMs.back(), mtvuMips, nsPerOp, mtvuChecksum,
		syncMedian, mtvuMedian, speedup);
	std::fflush(stdout);

	EmuConfig.Speedhacks.vuThread = savedVuThread;
	EmuConfig.Speedhacks.vu1Instant = savedVu1Instant;
}

} // namespace k_ee_vu1_mtvu_overlap

// 8. ee_mmi_packed: 128-bit packed MMI loop across 64 KB RAM (~4.46M guest insns).
namespace k_ee_mmi_packed {

constexpr u32 kSrcAddr = 0x00140000u;
constexpr u32 kDstAddr = 0x00150000u;
constexpr u32 kBytes = 65536u;
constexpr u32 kInnerIters = kBytes / 32u;
constexpr u32 kOuterIters = 128u;
constexpr u64 kGuestInsns = static_cast<u64>(kOuterIters) * (3u + static_cast<u64>(kInnerIters) * 17u + 3u) + 2u;

void SetupProgram()
{
	using namespace mips;
	using namespace mips::ee;
	using namespace mips::reg;
	const std::vector<u32> prog = {
		OR(a0, s0, zero),
		OR(a1, s1, zero),
		OR(t0, s2, zero),
		LQ(t2, 0, a0),
		LQ(t3, 16, a0),
		PADDSH(t4, t2, t3),
		PADDUB(t5, t2, t3),
		PMAXH(t6, t4, t5),
		PEXTLH(t7, t6, t2),
		PPACB(t8, t7, t5),
		PAND(t4, t8, s3),
		PSLLH(t5, t4, 3),
		PMULTH(t6, t5, t3),
		PABSW(t7, t6),
		SQ(t7, 0, a1),
		SQ(t8, 16, a1),
		ADDIU(a0, a0, 32),
		ADDIU(t0, t0, -1),
		BNE(t0, zero, -16),
		ADDIU(a1, a1, 32),
		ADDIU(t1, t1, -1),
		BNE(t1, zero, -22),
		PADDW(s3, s3, s4),
		JR(ra),
		NOP,
	};
	LoadEeProgram(prog);

	u32 state = 0x13579BDFu;
	for (u32 off = 0; off < kBytes; off += 4)
	{
		state = state * 1664525u + 1013904223u;
		memWrite32(kSrcAddr + off, state);
	}
}

void PrepareRep()
{
	ResetEeRegsForRun();
	for (u32 off = 0; off < kBytes; off += 4)
		memWrite32(kDstAddr + off, 0);
	cpuRegs.GPR.n.s0.UD[0] = kSrcAddr;
	cpuRegs.GPR.n.s1.UD[0] = kDstAddr;
	cpuRegs.GPR.n.s2.UD[0] = kInnerIters;
	cpuRegs.GPR.n.t1.UD[0] = kOuterIters;
	cpuRegs.GPR.n.s3.UD[0] = UINT64_C(0x7FFF55AA33CC11EE);
	cpuRegs.GPR.n.s3.UD[1] = UINT64_C(0xAA55CC33EE117FFF);
	cpuRegs.GPR.n.s4.UD[0] = UINT64_C(0x0001000300050007);
	cpuRegs.GPR.n.s4.UD[1] = UINT64_C(0x000B000D00110013);
}

void Run()
{
	const u32 max_iters = static_cast<u32>(kGuestInsns) + 1024u;
	const u64 iters = intEeExecuteCachedForTest(kParkingPc, max_iters);
	if (cpuRegs.pc != kParkingPc || iters >= max_iters)
	{
		std::fprintf(stderr, "ee_mmi_packed failed to park (pc=0x%08x, iters=%" PRIu64 ")\n", cpuRegs.pc, iters);
		std::abort();
	}
}

u64 Checksum()
{
	u64 h = kFnvOffset;
	for (u32 off = 0; off < kBytes; off += 4)
		h = HashU32(h, memRead32(kDstAddr + off));
	h = HashU64(h, cpuRegs.GPR.n.t6.UD[0]);
	h = HashU64(h, cpuRegs.GPR.n.t6.UD[1]);
	h = HashU64(h, cpuRegs.GPR.n.t7.UD[0]);
	h = HashU64(h, cpuRegs.GPR.n.t7.UD[1]);
	h = HashU64(h, cpuRegs.GPR.n.s3.UD[0]);
	h = HashU64(h, cpuRegs.GPR.n.s3.UD[1]);
	h = HashU64(h, cpuRegs.HI.UD[0]);
	h = HashU64(h, cpuRegs.HI.UD[1]);
	h = HashU64(h, cpuRegs.LO.UD[0]);
	h = HashU64(h, cpuRegs.LO.UD[1]);
	return h;
}

} // namespace k_ee_mmi_packed

void RunBenchmark(const KernelSpec& spec)
{
	spec.setup_program();

	u64 expected_checksum = 0;
	for (int w = 0; w < kWarmupReps; ++w)
	{
		spec.prepare_rep();
		spec.run();
		const u64 csum = spec.checksum();
		if (w == 0)
		{
			expected_checksum = csum;
			if (expected_checksum == 0)
			{
				std::fprintf(stderr, "%s produced zero checksum\n", spec.name);
				std::abort();
			}
		}
		else if (csum != expected_checksum)
		{
			std::fprintf(stderr, "%s warmup %d checksum mismatch (0x%016" PRIx64 " vs 0x%016" PRIx64 ")\n",
				spec.name, w, csum, expected_checksum);
			std::abort();
		}
	}

	std::array<double, kTimedReps> elapsed_ms{};
	for (int r = 0; r < kTimedReps; ++r)
	{
		spec.prepare_rep();
		const auto t0 = std::chrono::steady_clock::now();
		spec.run();
		const auto t1 = std::chrono::steady_clock::now();
		const u64 csum = spec.checksum();
		if (csum != expected_checksum)
		{
			std::fprintf(stderr, "%s timed %d checksum mismatch (0x%016" PRIx64 " vs 0x%016" PRIx64 ")\n",
				spec.name, r, csum, expected_checksum);
			std::abort();
		}
		elapsed_ms[r] = std::chrono::duration<double, std::milli>(t1 - t0).count();
	}

	std::sort(elapsed_ms.begin(), elapsed_ms.end());
	const double min_ms = elapsed_ms.front();
	const double median_ms = elapsed_ms[kTimedReps / 2];
	const double max_ms = elapsed_ms.back();
	const double guest_mips = (static_cast<double>(spec.guest_insns) / 1.0e6) / (median_ms / 1.0e3);
	const double ns_per_insn = (median_ms * 1.0e6) / static_cast<double>(spec.guest_insns);

	std::printf("%s, %.3f, %.3f, %.3f, %.2f, %.2f, 0x%016" PRIx64 "\n",
		spec.name, median_ms, min_ms, max_ms, guest_mips, ns_per_insn, expected_checksum);
	std::fflush(stdout);
}

} // namespace

int main(int argc, char** argv)
{
	const char* filter = (argc >= 3 && std::strcmp(argv[1], "--filter") == 0) ? argv[2] : nullptr;

	if (!RecompilerTestEnvironment::Initialize())
	{
		std::fprintf(stderr, "RecompilerTestEnvironment::Initialize() failed\n");
		return 1;
	}

	EmuConfig.Cpu.Recompiler.EnableEE = false;
	EmuConfig.Cpu.Recompiler.EnableIOP = false;
	EmuConfig.Cpu.Recompiler.EnableVU0 = false;
	EmuConfig.Cpu.Recompiler.EnableVU1 = false;
	EmuConfig.Cpu.Recompiler.EnableEECache = false;
	FPControlRegister::SetCurrent(EmuConfig.Cpu.FPUFPCR);

	const KernelSpec kernels[] = {
		{"ee_alu_loop", k_ee_alu::kGuestInsns, k_ee_alu::SetupProgram, k_ee_alu::PrepareRep, k_ee_alu::Run, k_ee_alu::Checksum},
		{"ee_mem_copy", k_ee_mem::kGuestInsns, k_ee_mem::SetupProgram, k_ee_mem::PrepareRep, k_ee_mem::Run, k_ee_mem::Checksum},
		{"ee_fpu_mmi", k_ee_fpu_mmi::kGuestInsns, k_ee_fpu_mmi::SetupProgram, k_ee_fpu_mmi::PrepareRep, k_ee_fpu_mmi::Run, k_ee_fpu_mmi::Checksum},
		{"vu1_micro_skin", k_vu1_skin::kGuestPairs, k_vu1_skin::SetupProgram, k_vu1_skin::PrepareRep, k_vu1_skin::Run, k_vu1_skin::Checksum},
		{"vu0_micro_transform", k_vu0_transform::kGuestPairs, k_vu0_transform::SetupProgram, k_vu0_transform::PrepareRep, k_vu0_transform::Run, k_vu0_transform::Checksum},
		{"iop_alu_mem", k_iop_alu_mem::kGuestInsns, k_iop_alu_mem::SetupProgram, k_iop_alu_mem::PrepareRep, k_iop_alu_mem::Run, k_iop_alu_mem::Checksum},
		{"ee_mmi_packed", k_ee_mmi_packed::kGuestInsns, k_ee_mmi_packed::SetupProgram, k_ee_mmi_packed::PrepareRep, k_ee_mmi_packed::Run, k_ee_mmi_packed::Checksum},
	};

	std::printf("kernel, median_ms, min_ms, max_ms, guest_mips, ns_per_insn, checksum\n");
	for (const KernelSpec& k : kernels)
	{
		if (filter && std::strstr(k.name, filter) == nullptr)
			continue;
		RunBenchmark(k);
	}
	if (!filter || std::strstr("ee_vu1_mtvu_overlap", filter) != nullptr)
		k_ee_vu1_mtvu_overlap::RunBenchmark();

	RecompilerTestEnvironment::Shutdown();
	return 0;
}
