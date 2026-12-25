// SPDX-FileCopyrightText: 2026 ARMSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "harness/RecompilerTestEnvironment.h"
#include "harness/VuEncode.h"
#include "harness/VuSnapshot.h"

#include "Config.h"
#include "Gif_Unit.h"
#include "SaveState.h"
#include "VU.h"
#include "VUmicro.h"
#include "VuCachedInterp.h"
#include "vu_packed_add_programs.h"

#include <array>
#include <cstring>
#include <functional>
#include <gtest/gtest.h>
#include <random>
#include <vector>

namespace recompiler_tests
{
namespace
{
using namespace vu;

class ScopedCachedEnable
{
public:
	explicit ScopedCachedEnable(bool on)
		: m_saved(VuCachedInterp::IsEnabled())
	{
		VuCachedInterp::SetEnabled(on);
	}
	~ScopedCachedEnable() { VuCachedInterp::SetEnabled(m_saved); }

private:
	bool m_saved;
};

class VuMicroFreezeState final : public SaveStateBase
{
public:
	VuMicroFreezeState(VmStateBuffer& buf, bool saving)
		: SaveStateBase(buf)
		, m_saving(saving)
	{
	}

	bool FreezeVuMicro() { return vuMicroFreeze(); }

	void FreezeMem(void* data, int size) override
	{
		if (!size)
			return;
		if (m_saving)
		{
			if (static_cast<u32>(m_idx + size) > m_memory.size())
				m_memory.resize(static_cast<u32>(m_idx + size));
			std::memcpy(&m_memory[m_idx], data, size);
		}
		else
		{
			ASSERT_LE(static_cast<u32>(m_idx + size), m_memory.size());
			std::memcpy(data, &m_memory[m_idx], size);
		}
		m_idx += size;
	}

	bool IsSaving() const override { return m_saving; }

private:
	bool m_saving;
};

BaseVUmicroCPU& GetInterp(int vuIdx)
{
	return vuIdx == 0 ? static_cast<BaseVUmicroCPU&>(CpuIntVU0)
	                  : static_cast<BaseVUmicroCPU&>(CpuIntVU1);
}

u32 ProgSize(int vuIdx) { return vuIdx == 0 ? VU0_PROGSIZE : VU1_PROGSIZE; }
u32 MemSize(int vuIdx) { return vuIdx == 0 ? VU0_MEMSIZE : VU1_MEMSIZE; }
u32 RunBit(int vuIdx) { return vuIdx == 0 ? 0x1u : 0x100u; }

void ResetVuFresh(int vuIdx)
{
	VuSnapshot::ZeroGlobals(vuIdx);
	std::memset(vuRegs[vuIdx].Mem, 0, MemSize(vuIdx));
	vuRegs[vuIdx].q.F = 1.0f;
	vuRegs[vuIdx].VI[REG_Q].F = 1.0f;
	vuRegs[vuIdx].p.F = 0.0f;
	vuRegs[vuIdx].VI[REG_P].F = 0.0f;
	vuRegs[vuIdx].VI[REG_TPC].UL = 0;
	vuRegs[vuIdx].start_pc = 0;

	constexpr u32 kXgkickInFlight = 1u << 12;
	vuRegs[0].VI[REG_VPU_STAT].UL =
		(vuRegs[0].VI[REG_VPU_STAT].UL & ~(0xFFFu | kXgkickInFlight)) | RunBit(vuIdx);
	vuRegs[vuIdx].VI[REG_VPU_STAT].UL = vuRegs[0].VI[REG_VPU_STAT].UL;
}

void UploadProgram(int vuIdx, u32 basePc, const std::vector<VuOp>& ops, bool zeroAll = true)
{
	u8* micro = vuRegs[vuIdx].Micro;
	if (zeroAll)
		std::memset(micro, 0, ProgSize(vuIdx));
	const u32 mask = ProgSize(vuIdx) - 1u;
	for (size_t i = 0; i < ops.size(); ++i)
	{
		const u32 off = (basePc + static_cast<u32>(i * 8u)) & mask;
		std::memcpy(micro + off + 0, &ops[i].lower, 4);
		std::memcpy(micro + off + 4, &ops[i].upper, 4);
	}
}

void WriteQuad(int vuIdx, u32 qwordIdx, float x, float y, float z, float w)
{
	const float q[4] = {x, y, z, w};
	std::memcpy(vuRegs[vuIdx].Mem + qwordIdx * 16u, q, sizeof(q));
}

void WriteQuadU32(int vuIdx, u32 qwordIdx, u32 x, u32 y, u32 z, u32 w)
{
	const u32 q[4] = {x, y, z, w};
	std::memcpy(vuRegs[vuIdx].Mem + qwordIdx * 16u, q, sizeof(q));
}

struct ParityState
{
	VURegs regs;
	std::vector<u8> mem;
	std::vector<u8> path1;
	u32 vpuStat = 0;
};

// The uncached interpreter has no flag hack, so parity runs pin it off.
ParityState RunSinglePass(int vuIdx, const std::vector<VuOp>& prog,
	const std::function<void()>& seedFn, u32 budget, bool cached, bool flagHack = false)
{
	ScopedCachedEnable mode(cached);
	const bool savedEnableVu1 = EmuConfig.Cpu.Recompiler.EnableVU1;
	const bool savedFlagHack = EmuConfig.Speedhacks.vuFlagHack;
	EmuConfig.Cpu.Recompiler.EnableVU1 = false;
	EmuConfig.Speedhacks.vuFlagHack = flagHack;

	ParityState out{};
	std::vector<u8> path1Sink;
	gif_test_hooks::g_path1_sink = &path1Sink;

	ResetVuFresh(vuIdx);
	UploadProgram(vuIdx, 0, prog);
	GetInterp(vuIdx).Reset();
	GetInterp(vuIdx).SetStartPC(0);
	if (seedFn)
		seedFn();
	GetInterp(vuIdx).Execute(budget);

	out.regs = vuRegs[vuIdx];
	out.mem.assign(vuRegs[vuIdx].Mem, vuRegs[vuIdx].Mem + MemSize(vuIdx));
	out.path1 = std::move(path1Sink);
	out.vpuStat = vuRegs[0].VI[REG_VPU_STAT].UL;

	gif_test_hooks::g_path1_sink = nullptr;
	EmuConfig.Speedhacks.vuFlagHack = savedFlagHack;
	EmuConfig.Cpu.Recompiler.EnableVU1 = savedEnableVu1;
	return out;
}

void AssertExactParity(int vuIdx, const char* label, const std::vector<VuOp>& prog,
	const std::function<void()>& seedFn, u32 budget = 20000)
{
	SCOPED_TRACE(label);
	const ParityState ref = RunSinglePass(vuIdx, prog, seedFn, budget, false);
	const ParityState got = RunSinglePass(vuIdx, prog, seedFn, budget, true);

	EXPECT_EQ(got.regs.cycle, ref.regs.cycle) << "cycle mismatch";
	EXPECT_EQ(got.vpuStat & RunBit(vuIdx), ref.vpuStat & RunBit(vuIdx)) << "running bit mismatch";
	for (int r = 0; r < 32; ++r)
	{
		for (int l = 0; l < 4; ++l)
		{
			EXPECT_EQ(got.regs.VF[r].UL[l], ref.regs.VF[r].UL[l])
				<< "VF[" << r << "].lane" << l;
		}
	}
	for (int l = 0; l < 4; ++l)
		EXPECT_EQ(got.regs.ACC.UL[l], ref.regs.ACC.UL[l]) << "ACC.lane" << l;

	for (int r = 0; r < 16; ++r)
		EXPECT_EQ(got.regs.VI[r].US[0], ref.regs.VI[r].US[0]) << "VI[" << r << "]";

	EXPECT_EQ(got.regs.VI[REG_STATUS_FLAG].UL & 0xFFFu, ref.regs.VI[REG_STATUS_FLAG].UL & 0xFFFu)
		<< "STATUS";
	EXPECT_EQ(got.regs.VI[REG_MAC_FLAG].UL & 0xFFFFu, ref.regs.VI[REG_MAC_FLAG].UL & 0xFFFFu)
		<< "MAC";
	EXPECT_EQ(got.regs.VI[REG_CLIP_FLAG].UL & 0xFFFFFFu, ref.regs.VI[REG_CLIP_FLAG].UL & 0xFFFFFFu)
		<< "CLIP";
	EXPECT_EQ(got.regs.VI[REG_Q].UL, ref.regs.VI[REG_Q].UL) << "Q";
	if (vuIdx == 1)
		EXPECT_EQ(got.regs.VI[REG_P].UL, ref.regs.VI[REG_P].UL) << "P";
	EXPECT_EQ(got.regs.VI[REG_I].UL, ref.regs.VI[REG_I].UL) << "I";
	EXPECT_EQ(got.regs.VI[REG_R].UL, ref.regs.VI[REG_R].UL) << "R";
	EXPECT_EQ(got.regs.VI[REG_TPC].UL, ref.regs.VI[REG_TPC].UL) << "TPC";
	EXPECT_EQ(got.mem, ref.mem) << "VU data memory mismatch";
	EXPECT_EQ(got.path1, ref.path1) << "XGKICK Path 1 packet mismatch";
}

} // namespace

TEST(VuCachedInterp, SmcClearInvalidatesCachedProgram)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	ScopedCachedEnable mode(true);

	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);

	// Program A: loop 8 times adding vf2 into vf5.
	const std::vector<VuOp> progA = {
		{VIADDIU_L(vi::vi1, vi::vi0, 8), VNOP_U()},
		{nopL, VNOP_U()},
		{nopL, VNOP_U()},
		{VIADDI_L(vi::vi1, vi::vi1, -1), VADD_U(mask::xyzw, vf::vf5, vf::vf5, vf::vf2)},
		{nopL, VNOP_U()},
		{VIBNE_L(vi::vi1, vi::vi0, -3), VNOP_U()},
		{nopL, VNOP_U()},
		{VSQ_L(mask::xyzw, vf::vf5, vi::vi0, 0), VNOP_U()},
		EBitNopPair(),
		NopPair(),
	};

	// Program B at the SAME PC 0: loop 8 times multiplying vf5 by vf3.
	const std::vector<VuOp> progB = {
		{VIADDIU_L(vi::vi1, vi::vi0, 8), VNOP_U()},
		{nopL, VNOP_U()},
		{nopL, VNOP_U()},
		{VIADDI_L(vi::vi1, vi::vi1, -1), VMUL_U(mask::xyzw, vf::vf5, vf::vf5, vf::vf3)},
		{nopL, VNOP_U()},
		{VIBNE_L(vi::vi1, vi::vi0, -3), VNOP_U()},
		{nopL, VNOP_U()},
		{VSQ_L(mask::xyzw, vf::vf5, vi::vi0, 0), VNOP_U()},
		EBitNopPair(),
		NopPair(),
	};

	CpuIntVU1.Reset();
	VuCachedInterp::ResetStats(1);

	auto seed = []() {
		ResetVuFresh(1);
		VU1.VF[2].f = {1.5f, -2.0f, 0.25f, 4.0f};
		VU1.VF[3].f = {2.0f, 0.5f, 2.0f, 1.0f};
		VU1.VF[5].f = {1.0f, 1.0f, 1.0f, 1.0f};
	};

	// Run Program A twice to populate cache and prove hits occur.
	UploadProgram(1, 0, progA);
	seed();
	CpuIntVU1.Execute(4096);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.x, 1.0f + 8.0f * 1.5f);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.y, 1.0f + 8.0f * -2.0f);

	const auto statsAfterA1 = VuCachedInterp::GetStats(1);
	EXPECT_GT(statsAfterA1.blockCompiles, 0u) << "cached path must compile blocks";
	EXPECT_GT(statsAfterA1.cacheHits, 0u) << "loop iterations must hit cached blocks";

	seed();
	CpuIntVU1.Execute(4096);
	const auto statsAfterA2 = VuCachedInterp::GetStats(1);
	EXPECT_EQ(statsAfterA2.blockCompiles, statsAfterA1.blockCompiles)
		<< "second run of unchanged program must not recompile";
	EXPECT_GT(statsAfterA2.cacheHits, statsAfterA1.cacheHits);

	// Overwrite VU1.Micro at PC 0 with Program B and notify via Clear().
	UploadProgram(1, 0, progB, false);
	CpuIntVU1.Clear(0, static_cast<u32>(progB.size() * 8u));
	const auto statsAfterClear = VuCachedInterp::GetStats(1);
	EXPECT_GT(statsAfterClear.invalidations, 0u);

	seed();
	CpuIntVU1.Execute(4096);
	// 1.0 * 2^8 = 256.0, 1.0 * 0.5^8 = 1/256
	EXPECT_FLOAT_EQ(VU1.VF[5].f.x, 256.0f);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.y, 1.0f / 256.0f);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.z, 256.0f);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.w, 1.0f);

	const auto statsAfterB1 = VuCachedInterp::GetStats(1);
	EXPECT_GT(statsAfterB1.blockCompiles, statsAfterA2.blockCompiles);
	EXPECT_GT(statsAfterB1.cacheHits, statsAfterA2.cacheHits);
}

namespace
{
// Program "add vf2 into vf5 `trips` times", then store vf5 and end.
std::vector<VuOp> AddLoopProgram(s32 trips)
{
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	return {
		{VIADDIU_L(vi::vi1, vi::vi0, trips), VNOP_U()},
		{nopL, VNOP_U()},
		{nopL, VNOP_U()},
		{VIADDI_L(vi::vi1, vi::vi1, -1), VADD_U(mask::xyzw, vf::vf5, vf::vf5, vf::vf2)},
		{nopL, VNOP_U()},
		{VIBNE_L(vi::vi1, vi::vi0, -3), VNOP_U()},
		{nopL, VNOP_U()},
		{VSQ_L(mask::xyzw, vf::vf5, vi::vi0, 0), VNOP_U()},
		EBitNopPair(),
		NopPair(),
	};
}

// The VIF and MTVU upload paths clear before they copy the new words in.
void ClearThenUpload(const std::vector<VuOp>& prog)
{
	CpuIntVU1.Clear(0, static_cast<u32>(prog.size() * 8u));
	UploadProgram(1, 0, prog, false);
}

void SeedAddLoop()
{
	ResetVuFresh(1);
	VU1.VF[2].f = {1.5f, -2.0f, 0.25f, 4.0f};
	VU1.VF[5].f = {1.0f, 1.0f, 1.0f, 1.0f};
}
} // namespace

TEST(VuCachedInterp, ReuploadedProgramRunsWithoutRecompiling)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	ScopedCachedEnable mode(true);

	const std::vector<VuOp> progA = AddLoopProgram(8);
	const std::vector<VuOp> progB = AddLoopProgram(3);

	CpuIntVU1.Reset();
	VuCachedInterp::ResetStats(1);

	UploadProgram(1, 0, progA);
	SeedAddLoop();
	CpuIntVU1.Execute(4096);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.x, 1.0f + 8.0f * 1.5f);
	const auto afterA = VuCachedInterp::GetStats(1);

	ClearThenUpload(progB);
	SeedAddLoop();
	CpuIntVU1.Execute(4096);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.x, 1.0f + 3.0f * 1.5f);
	const auto afterB = VuCachedInterp::GetStats(1);
	EXPECT_GT(afterB.blockCompiles, afterA.blockCompiles) << "B differs from A, so B compiles";

	// SotC cycles 40 distinct uploads through the same addresses hundreds of times a frame.
	ClearThenUpload(progA);
	SeedAddLoop();
	CpuIntVU1.Execute(4096);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.x, 1.0f + 8.0f * 1.5f);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.y, 1.0f + 8.0f * -2.0f);
	const auto afterA2 = VuCachedInterp::GetStats(1);
	EXPECT_EQ(afterA2.blockCompiles, afterB.blockCompiles) << "A's words are back, so A's blocks must be reused";

	// The same words uploaded again over themselves.
	ClearThenUpload(progA);
	SeedAddLoop();
	CpuIntVU1.Execute(4096);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.x, 1.0f + 8.0f * 1.5f);
	EXPECT_EQ(VuCachedInterp::GetStats(1).blockCompiles, afterA2.blockCompiles);
}

TEST(VuCachedInterp, ReuploadDifferingInOneWordCompilesAfresh)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	ScopedCachedEnable mode(true);

	CpuIntVU1.Reset();
	VuCachedInterp::ResetStats(1);

	UploadProgram(1, 0, AddLoopProgram(8));
	SeedAddLoop();
	CpuIntVU1.Execute(4096);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.x, 1.0f + 8.0f * 1.5f);

	// Only the loop count's immediate changes; every other word is A's.
	for (s32 trips : {5, 8, 5})
	{
		SCOPED_TRACE(trips);
		ClearThenUpload(AddLoopProgram(trips));
		SeedAddLoop();
		CpuIntVU1.Execute(4096);
		EXPECT_FLOAT_EQ(VU1.VF[5].f.x, 1.0f + static_cast<float>(trips) * 1.5f);
		EXPECT_FLOAT_EQ(VU1.VF[5].f.w, 1.0f + static_cast<float>(trips) * 4.0f);
		std::array<float, 4> stored;
		std::memcpy(stored.data(), VU1.Mem, sizeof(stored));
		EXPECT_FLOAT_EQ(stored[0], 1.0f + static_cast<float>(trips) * 1.5f);
	}
}

TEST(VuCachedInterp, HazardAndPipelineParityAgainstUncached)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);

	// 1. Evil branch (B in IBNE delay slot).
	{
		const std::vector<VuOp> prog = {
			{VIADDIU_L(vi::vi1, vi::vi0, 1), VNOP_U()},
			{VIADDIU_L(vi::vi2, vi::vi0, 2), VNOP_U()},
			{VIBNE_L(vi::vi1, vi::vi2, 2), VNOP_U()},     // PC 0x10: taken -> PC 0x28
			{VB_L(3), VIADD_L(vi::vi0, vi::vi0, vi::vi0) & 0u | VNOP_U()}, // PC 0x18: evil B -> PC 0x38
			{VIADDIU_L(vi::vi5, vi::vi0, 0x11), VNOP_U()}, // PC 0x20: skipped
			{VIADDIU_L(vi::vi6, vi::vi0, 0x22), VNOP_U()}, // PC 0x28: delay target of IBNE!
			{VIADDIU_L(vi::vi7, vi::vi0, 0x33), VNOP_U()}, // PC 0x30: skipped by evil B
			{VIADDIU_L(vi::vi8, vi::vi0, 0x44), VNOP_U()}, // PC 0x38: evil B target!
			EBitNopPair(),
			NopPair(),
		};
		AssertExactParity(1, "vu1_evil_branch", prog, nullptr);
		AssertExactParity(0, "vu0_evil_branch", prog, nullptr);
	}

	// 2. Upper/lower VF WAW, RAW, and cross-swap backupVF hazards.
	{
		const std::vector<VuOp> prog = {
			// RAW: upper writes vf3, lower reads vf3 (must read OLD vf3!)
			{VMOVE_L(mask::xyzw, vf::vf4, vf::vf3), VADD_U(mask::xyzw, vf::vf3, vf::vf1, vf::vf2)},
			// Cross-swap backupVF: upper writes vf5 reading vf6, lower writes vf6 reading vf5!
			{VMOVE_L(mask::xyzw, vf::vf6, vf::vf5), VADD_U(mask::xyzw, vf::vf5, vf::vf6, vf::vf1)},
			// WAW: upper writes vf7, lower LQ writes vf7 (upper wins)
			{VLQ_L(mask::xyzw, vf::vf7, vi::vi0, 0), VMUL_U(mask::xyzw, vf::vf7, vf::vf1, vf::vf2)},
			// Upper writes vf8, lower SQ stores vf8 (must store OLD vf8!)
			{VSQ_L(mask::xyzw, vf::vf8, vi::vi0, 1), VSUB_U(mask::xyzw, vf::vf8, vf::vf2, vf::vf1)},
			EBitNopPair(),
			NopPair(),
		};
		auto seed = [](int idx) {
			WriteQuad(idx, 0, 99.0f, 88.0f, 77.0f, 66.0f);
			vuRegs[idx].VF[1].f = {1.5f, -2.5f, 3.0f, 0.5f};
			vuRegs[idx].VF[2].f = {4.0f, 1.0f, -2.0f, 8.0f};
			vuRegs[idx].VF[3].f = {10.0f, 20.0f, 30.0f, 40.0f};
			vuRegs[idx].VF[5].f = {5.0f, 6.0f, 7.0f, 8.0f};
			vuRegs[idx].VF[6].f = {-1.0f, -2.0f, -3.0f, -4.0f};
			vuRegs[idx].VF[8].f = {11.0f, 22.0f, 33.0f, 44.0f};
		};
		AssertExactParity(1, "vu1_vf_hazards", prog, [&]() { seed(1); });
		AssertExactParity(0, "vu0_vf_hazards", prog, [&]() { seed(0); });
	}

	// 3. backupVI: IADDIU immediately before IBNE (sees OLD vi1!).
	{
		const std::vector<VuOp> prog = {
			{VIADDIU_L(vi::vi1, vi::vi0, 3), VNOP_U()},
			{nopL, VNOP_U()},
			{nopL, VNOP_U()},
			// Loop: IADDI -1 immediately before IBNE -> branch sees PRE-decrement vi1!
			{VIADDI_L(vi::vi1, vi::vi1, -1), VADD_U(mask::xyzw, vf::vf5, vf::vf5, vf::vf1)},
			{VIBNE_L(vi::vi1, vi::vi0, -2), VNOP_U()},
			{VIADDIU_L(vi::vi2, vi::vi2, 1), VNOP_U()},
			EBitNopPair(),
			NopPair(),
		};
		auto seed = [](int idx) {
			vuRegs[idx].VF[1].f = {1.0f, 2.0f, 3.0f, 4.0f};
			vuRegs[idx].VF[5].f = {0.0f, 0.0f, 0.0f, 0.0f};
		};
		AssertExactParity(1, "vu1_backup_vi", prog, [&]() { seed(1); });
		AssertExactParity(0, "vu0_backup_vi", prog, [&]() { seed(0); });
	}

	// 4. DIV / SQRT / RSQRT + WAITQ + div-by-zero / invalid sticky STATUS flags + E-bit Q flush.
	{
		const std::vector<VuOp> prog = {
			{VDIV_L(vf::vf1, 0, vf::vf2, 0), VNOP_U()},
			{VWAITQ_L(), VNOP_U()},
			{nopL, VADDq_U(mask::xyzw, vf::vf4, vf::vf1)},
			// Divide by zero -> sets D cause+sticky, saturates Q
			{VDIV_L(vf::vf1, 0, vf::vf3, 0), VNOP_U()},
			{VWAITQ_L(), VNOP_U()},
			{VFSAND_L(vi::vi4, 0xFFF), VADD_U(mask::xyzw, vf::vf5, vf::vf1, vf::vf2)},
			// Negative SQRT -> sets I cause+sticky
			{VSQRT_L(vf::vf2, 1), VNOP_U()},
			{VWAITQ_L(), VNOP_U()},
			{VFSAND_L(vi::vi5, 0xFFF), VNOP_U()},
			// Clean RSQRT -> clears cause D/I, keeps sticky D/I, E-bit with Q in flight!
			{VRSQRT_L(vf::vf1, 0, vf::vf2, 0), VNOP_U()},
			EBitNopPair(),
			NopPair(),
		};
		auto seed = [](int idx) {
			vuRegs[idx].VF[1].f = {6.0f, -3.0f, 2.0f, 1.0f};
			vuRegs[idx].VF[2].f = {4.0f, -9.0f, 1.0f, 2.0f};
			vuRegs[idx].VF[3].f = {0.0f, 0.0f, 0.0f, 0.0f};
		};
		AssertExactParity(1, "vu1_div_sqrt_rsqrt", prog, [&]() { seed(1); });
		AssertExactParity(0, "vu0_div_sqrt_rsqrt", prog, [&]() { seed(0); });
	}

	// 5. VU1 EFU + WAITP + MFP + E-bit P flush.
	{
		const std::vector<VuOp> prog = {
			{VESADD_L(vf::vf1), VNOP_U()},
			{VWAITP_L(), VNOP_U()},
			{VMFP_L(mask::xyzw, vf::vf4), VNOP_U()},
			{VELENG_L(vf::vf1), VNOP_U()},
			{VWAITP_L(), VNOP_U()},
			{VMFP_L(mask::x, vf::vf5), VNOP_U()},
			{VERSQRT_L(vf::vf2, 0), VNOP_U()},
			{VWAITP_L(), VNOP_U()},
			{VMFP_L(mask::y, vf::vf5), VNOP_U()},
			// E-bit while ESIN is still in flight
			{VESIN_L(vf::vf2, 1), VNOP_U()},
			EBitNopPair(),
			NopPair(),
		};
		AssertExactParity(1, "vu1_efu_p_pipe", prog, []() {
			VU1.VF[1].f = {3.0f, 4.0f, 0.0f, 1.0f};
			VU1.VF[2].f = {9.0f, 0.5f, 1.0f, 2.0f};
		});
	}

	// 6. VU1 XGKICK drain (kick, store to different qword, second kick, E-bit flush).
	{
		const std::vector<VuOp> prog = {
			{VIADDIU_L(vi::vi1, vi::vi0, 0), VNOP_U()},
			{VIADDIU_L(vi::vi2, vi::vi0, 4), VNOP_U()},
			{VXGKICK_L(vi::vi1), VADD_U(mask::xyzw, vf::vf3, vf::vf1, vf::vf2)},
			{VSQ_L(mask::xyzw, vf::vf3, vi::vi0, 8), VNOP_U()},
			{nopL, VNOP_U()},
			{VXGKICK_L(vi::vi2), VNOP_U()},
			EBitNopPair(),
			NopPair(),
		};
		AssertExactParity(1, "vu1_xgkick_drain", prog, []() {
			// Packet 1 at qword 0: EOP PACKED tag, NLOOP=1, NREG=1 (A+D)
			WriteQuadU32(1, 0, 0x00008001u, (1u << 28), 0x0000000Eu, 0u);
			WriteQuadU32(1, 1, 0x11223344u, 0x55667788u, 0x00000010u, 0u);
			// Packet 2 at qword 4: EOP-only tag
			WriteQuadU32(1, 4, 0x00008000u, 0u, 0u, 0u);
			VU1.VF[1].f = {1.0f, 2.0f, 3.0f, 4.0f};
			VU1.VF[2].f = {5.0f, 6.0f, 7.0f, 8.0f};
		});
	}

	// 7. Flag pipelines (CLIP/FC*, MAC/FM*, STATUS/FSSET) + OPMULA/OPMSUB/FTOI/ITOF/MAX/MINI/ABS.
	{
		const std::vector<VuOp> prog = {
			{VFSSET_L(0), VCLIP_U(vf::vf1, vf::vf2)},
			{nopL, VOPMULA_U(mask::xyz, vf::vf1, vf::vf2)},
			{nopL, VOPMSUB_U(mask::xyz, vf::vf3, vf::vf2, vf::vf1)},
			{nopL, VABS_U(mask::xyzw, vf::vf4, vf::vf1)},
			{VFCGET_L(vi::vi1), VFTOI4_U(mask::xyzw, vf::vf5, vf::vf3)},
			{VFMOR_L(vi::vi2, vi::vi0), VITOF4_U(mask::xyzw, vf::vf6, vf::vf5)},
			{VFSAND_L(vi::vi3, 0xFFF), VMAX_U(mask::xyzw, vf::vf7, vf::vf1, vf::vf2)},
			{VMR32_L(mask::xyzw, vf::vf8, vf::vf7), VMINI_U(mask::xyzw, vf::vf9, vf::vf1, vf::vf2)},
			EBitNopPair(),
			NopPair(),
		};
		auto seed = [](int idx) {
			vuRegs[idx].VF[1].f = {-5.25f, 3.5f, -1.75f, 2.0f};
			vuRegs[idx].VF[2].f = {2.0f, -4.0f, 6.0f, 3.0f};
		};
		AssertExactParity(1, "vu1_flags_and_ops", prog, [&]() { seed(1); });
		AssertExactParity(0, "vu0_flags_and_ops", prog, [&]() { seed(0); });
	}
}

TEST(VuCachedInterp, Vu0ExactClockNeverOvershoots)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);

	// 12-iteration stall-free VU0 loop (~60 cycles total, 1 cycle/pair).
	const std::vector<VuOp> prog = {
		{VIADDIU_L(vi::vi1, vi::vi0, 12), VNOP_U()},
		{nopL, VNOP_U()},
		{nopL, VNOP_U()},
		{VIADDI_L(vi::vi1, vi::vi1, -1), VADD_U(mask::xyzw, vf::vf3, vf::vf3, vf::vf1)},
		{nopL, VMUL_U(mask::xyzw, vf::vf4, vf::vf4, vf::vf2)},
		{VIBNE_L(vi::vi1, vi::vi0, -3), VSUB_U(mask::xyzw, vf::vf5, vf::vf5, vf::vf1)},
		{VIADDIU_L(vi::vi2, vi::vi2, 1), VNOP_U()},
		EBitNopPair(),
		NopPair(),
	};

	const u32 budgets[] = {1, 2, 3, 5, 7};
	for (u32 k : budgets)
	{
		SCOPED_TRACE(::testing::Message() << "budget k=" << k);

		auto initVu0 = [&]() {
			ResetVuFresh(0);
			UploadProgram(0, 0, prog);
			CpuIntVU0.Reset();
			CpuIntVU0.SetStartPC(0);
			VU0.VF[1].f = {0.5f, -0.25f, 1.25f, 0.75f};
			VU0.VF[2].f = {1.1f, 0.9f, -1.2f, 1.0f};
			VU0.VF[3].f = {1.0f, 2.0f, 3.0f, 4.0f};
		};

		// Collect step-by-step reference trace from scalar uncached interpreter.
		struct StepSnap
		{
			u64 cycle;
			u32 tpc;
			u32 vpuStat;
			u16 vi1, vi2;
			u32 vf3[4], vf4[4], vf5[4];
		};
		std::vector<StepSnap> refTrace;
		{
			ScopedCachedEnable off(false);
			initVu0();
			for (int step = 0; step < 200 && (VU0.VI[REG_VPU_STAT].UL & 0x1u); ++step)
			{
				const u64 before = VU0.cycle;
				CpuIntVU0.Execute(k);
				ASSERT_LE(VU0.cycle - before, k) << "scalar overshot budget";
				StepSnap s{};
				s.cycle = VU0.cycle;
				s.tpc = VU0.VI[REG_TPC].UL;
				s.vpuStat = VU0.VI[REG_VPU_STAT].UL & 0x1u;
				s.vi1 = VU0.VI[1].US[0];
				s.vi2 = VU0.VI[2].US[0];
				std::memcpy(s.vf3, VU0.VF[3].UL, 16);
				std::memcpy(s.vf4, VU0.VF[4].UL, 16);
				std::memcpy(s.vf5, VU0.VF[5].UL, 16);
				refTrace.push_back(s);
			}
			ASSERT_EQ(VU0.VI[REG_VPU_STAT].UL & 0x1u, 0u);
		}

		// Run cached interpreter with the exact same k-cycle chunks and verify ZERO overshoot
		// plus exact mid-program state parity at every step!
		{
			ScopedCachedEnable on(true);
			initVu0();
			size_t stepIdx = 0;
			while (stepIdx < refTrace.size() && (VU0.VI[REG_VPU_STAT].UL & 0x1u))
			{
				const u64 before = VU0.cycle;
				CpuIntVU0.Execute(k);
				EXPECT_LE(VU0.cycle - before, k)
					<< "VU0 cached interpreter overshot budget k=" << k
					<< " at step " << stepIdx;

				const StepSnap& r = refTrace[stepIdx];
				EXPECT_EQ(VU0.cycle, r.cycle) << "step " << stepIdx;
				EXPECT_EQ(VU0.VI[REG_TPC].UL, r.tpc) << "step " << stepIdx;
				EXPECT_EQ(VU0.VI[REG_VPU_STAT].UL & 0x1u, r.vpuStat) << "step " << stepIdx;
				EXPECT_EQ(VU0.VI[1].US[0], r.vi1) << "step " << stepIdx;
				EXPECT_EQ(VU0.VI[2].US[0], r.vi2) << "step " << stepIdx;
				for (int l = 0; l < 4; ++l)
				{
					EXPECT_EQ(VU0.VF[3].UL[l], r.vf3[l]) << "step " << stepIdx << " vf3." << l;
					EXPECT_EQ(VU0.VF[4].UL[l], r.vf4[l]) << "step " << stepIdx << " vf4." << l;
					EXPECT_EQ(VU0.VF[5].UL[l], r.vf5[l]) << "step " << stepIdx << " vf5." << l;
				}
				++stepIdx;
			}
			EXPECT_EQ(stepIdx, refTrace.size());
			EXPECT_EQ(VU0.VI[REG_VPU_STAT].UL & 0x1u, 0u);
		}
	}
}

namespace
{
struct SliceSnap
{
	VURegs r;
	std::vector<u8> mem;
};

SliceSnap TakeSliceSnap()
{
	VuCachedInterp::SettleVu0();
	return {VU0, std::vector<u8>(VU0.Mem, VU0.Mem + VU0_MEMSIZE)};
}

// Runs prog on VU0 in slices of `slice` cycles until the E-bit, and returns the state after each slice.
std::vector<SliceSnap> RunVu0Slices(const std::vector<VuOp>& prog, const std::function<void()>& seed, u32 slice,
	bool cached)
{
	ScopedCachedEnable mode(cached);
	ResetVuFresh(0);
	UploadProgram(0, 0, prog);
	CpuIntVU0.Reset();
	CpuIntVU0.SetStartPC(0);
	if (seed)
		seed();
	std::vector<SliceSnap> snaps;
	for (int n = 0; n < 400 && (VU0.VI[REG_VPU_STAT].UL & 0x1u); ++n)
	{
		CpuIntVU0.Execute(slice);
		snaps.push_back(TakeSliceSnap());
	}
	return snaps;
}

void ExpectSlicesEqual(const std::vector<SliceSnap>& got, const std::vector<SliceSnap>& want)
{
	ASSERT_EQ(got.size(), want.size()) << "slice count";
	for (size_t n = 0; n < got.size(); ++n)
	{
		const VURegs& g = got[n].r;
		const VURegs& w = want[n].r;
		SCOPED_TRACE(::testing::Message() << "after slice " << n);
#define SLICE_EQ(field) EXPECT_EQ(g.field, w.field) << #field
		for (int r = 0; r < 32; ++r)
		{
			for (int c = 0; c < 4; ++c)
				SLICE_EQ(VF[r].UL[c]) << " r=" << r << " c=" << c;
			SLICE_EQ(VI[r].UL) << " r=" << r;
		}
		for (int c = 0; c < 4; ++c)
		{
			SLICE_EQ(ACC.UL[c]);
			SLICE_EQ(micro_macflags[c]);
			SLICE_EQ(micro_clipflags[c]);
			SLICE_EQ(micro_statusflags[c]);
		}
		// A branch reads the backup only while VIBackupCycles is above VI_BACKUP_BRANCH. The write records, and a
		// window at 2 or less, feed only the next VI write's search; the two VI rewrite programs cover that path.
		EXPECT_EQ(g.VIBackupCycles > 2, w.VIBackupCycles > 2) << "VIBackupCycles as a branch sees it";
		if (w.VIBackupCycles > 2)
		{
			SLICE_EQ(VIBackupCycles);
			SLICE_EQ(VIOldValue);
			SLICE_EQ(VIRegNumber);
		}
		SLICE_EQ(q.UL);
		SLICE_EQ(p.UL);
		SLICE_EQ(cycle);
		SLICE_EQ(flags);
		SLICE_EQ(start_pc);
		SLICE_EQ(branch);
		if (w.branch != 0)
			SLICE_EQ(branchpc);
		SLICE_EQ(takedelaybranch);
		if (w.takedelaybranch)
			SLICE_EQ(delaybranchpc);
		SLICE_EQ(ebit);
		SLICE_EQ(pending_q);
		SLICE_EQ(pending_p);
		SLICE_EQ(macflag);
		SLICE_EQ(statusflag);
		SLICE_EQ(clipflag);
		SLICE_EQ(nextBlockCycles);
		SLICE_EQ(fmaccount);
		SLICE_EQ(fdiv.enable);
		if (w.fdiv.enable)
		{
			SLICE_EQ(fdiv.reg.UL);
			SLICE_EQ(fdiv.statusflag);
			EXPECT_EQ(g.fdiv.sCycle + g.fdiv.Cycle, w.fdiv.sCycle + w.fdiv.Cycle) << "fdiv end";
		}
		SLICE_EQ(efu.enable);
		if (w.efu.enable)
		{
			SLICE_EQ(efu.reg.UL);
			EXPECT_EQ(g.efu.sCycle + g.efu.Cycle, w.efu.sCycle + w.efu.Cycle) << "efu end";
		}
		SLICE_EQ(ialucount);
		// Pipe slots outside the live range are stale, and the ring may sit rotated, so the live slots are compared
		// in order from each side's read position. Every reader of a slot uses its end cycle.
		for (u32 i = 0; i < w.fmaccount && i < 4; ++i)
		{
			const fmacPipe& gp = g.fmac[(g.fmacreadpos + i) & 3u];
			const fmacPipe& wp = w.fmac[(w.fmacreadpos + i) & 3u];
			SCOPED_TRACE(::testing::Message() << "fmac live slot " << i);
			EXPECT_EQ(gp.regupper, wp.regupper);
			EXPECT_EQ(gp.reglower, wp.reglower);
			EXPECT_EQ(gp.flagreg, wp.flagreg);
			// Without a VF to write, the lanes are never set and never read.
			if (wp.regupper)
				EXPECT_EQ(gp.xyzwupper, wp.xyzwupper);
			if (wp.reglower)
				EXPECT_EQ(gp.xyzwlower, wp.xyzwlower);
			EXPECT_EQ(gp.sCycle + gp.Cycle, wp.sCycle + wp.Cycle);
			EXPECT_EQ(gp.macflag, wp.macflag);
			EXPECT_EQ(gp.statusflag, wp.statusflag);
			EXPECT_EQ(gp.clipflag, wp.clipflag);
		}
		for (u32 i = 0; i < w.ialucount && i < 4; ++i)
		{
			const ialuPipe& gp = g.ialu[(g.ialureadpos + i) & 3u];
			const ialuPipe& wp = w.ialu[(w.ialureadpos + i) & 3u];
			SCOPED_TRACE(::testing::Message() << "ialu live slot " << i);
			EXPECT_EQ(gp.reg, wp.reg);
			EXPECT_EQ(gp.sCycle + gp.Cycle, wp.sCycle + wp.Cycle);
		}
#undef SLICE_EQ
		EXPECT_EQ(got[n].mem, want[n].mem) << "VU0 data memory";
		if (::testing::Test::HasFailure())
			return;
	}
}
} // namespace

// Once InterpVU0::Execute steps, the rest of the slice may go back to the tape. Every VU0 program of the hazard
// test, and a loop that writes a VI every two pairs, run in slices of 1 to 40 cycles must match the stepping
// interpreter after every slice.
TEST(VuCachedInterp, SteppedSliceReentersTapeExact)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	struct Case
	{
		const char* name;
		std::vector<VuOp> prog;
		std::function<void()> seed;
	};
	const std::vector<Case> cases = {
		{"evil_branch",
			{
				{VIADDIU_L(vi::vi1, vi::vi0, 1), VNOP_U()},
				{VIADDIU_L(vi::vi2, vi::vi0, 2), VNOP_U()},
				{VIBNE_L(vi::vi1, vi::vi2, 2), VNOP_U()},
				{VB_L(3), VNOP_U()},
				{VIADDIU_L(vi::vi5, vi::vi0, 0x11), VNOP_U()},
				{VIADDIU_L(vi::vi6, vi::vi0, 0x22), VNOP_U()},
				{VIADDIU_L(vi::vi7, vi::vi0, 0x33), VNOP_U()},
				{VIADDIU_L(vi::vi8, vi::vi0, 0x44), VNOP_U()},
				EBitNopPair(),
				NopPair(),
			},
			nullptr},
		{"vf_hazards",
			{
				{VMOVE_L(mask::xyzw, vf::vf4, vf::vf3), VADD_U(mask::xyzw, vf::vf3, vf::vf1, vf::vf2)},
				{VMOVE_L(mask::xyzw, vf::vf6, vf::vf5), VADD_U(mask::xyzw, vf::vf5, vf::vf6, vf::vf1)},
				{VLQ_L(mask::xyzw, vf::vf7, vi::vi0, 0), VMUL_U(mask::xyzw, vf::vf7, vf::vf1, vf::vf2)},
				{VSQ_L(mask::xyzw, vf::vf8, vi::vi0, 1), VSUB_U(mask::xyzw, vf::vf8, vf::vf2, vf::vf1)},
				EBitNopPair(),
				NopPair(),
			},
			[]() {
				WriteQuad(0, 0, 99.0f, 88.0f, 77.0f, 66.0f);
				VU0.VF[1].f = {1.5f, -2.5f, 3.0f, 0.5f};
				VU0.VF[2].f = {4.0f, 1.0f, -2.0f, 8.0f};
				VU0.VF[3].f = {10.0f, 20.0f, 30.0f, 40.0f};
				VU0.VF[5].f = {5.0f, 6.0f, 7.0f, 8.0f};
				VU0.VF[6].f = {-1.0f, -2.0f, -3.0f, -4.0f};
				VU0.VF[8].f = {11.0f, 22.0f, 33.0f, 44.0f};
			}},
		{"backup_vi",
			{
				{VIADDIU_L(vi::vi1, vi::vi0, 3), VNOP_U()},
				{nopL, VNOP_U()},
				{nopL, VNOP_U()},
				{VIADDI_L(vi::vi1, vi::vi1, -1), VADD_U(mask::xyzw, vf::vf5, vf::vf5, vf::vf1)},
				{VIBNE_L(vi::vi1, vi::vi0, -2), VNOP_U()},
				{VIADDIU_L(vi::vi2, vi::vi2, 1), VNOP_U()},
				EBitNopPair(),
				NopPair(),
			},
			[]() { VU0.VF[1].f = {1.0f, 2.0f, 3.0f, 4.0f}; }},
		{"vi_rewrite_after_another",
			{
				{VIADDIU_L(vi::vi1, vi::vi0, 3), VNOP_U()},
				{VIADDIU_L(vi::vi2, vi::vi0, 7), VNOP_U()},
				{VIADDIU_L(vi::vi1, vi::vi0, 9), VNOP_U()},
				{VIBNE_L(vi::vi1, vi::vi0, 2), VNOP_U()},
				{nopL, VNOP_U()},
				{VIADDIU_L(vi::vi4, vi::vi0, 1), VNOP_U()},
				{VIADDIU_L(vi::vi5, vi::vi0, 1), VNOP_U()},
				EBitNopPair(),
				NopPair(),
			},
			nullptr},
		{"vi_rewrite_in_open_window",
			{
				{VIADDIU_L(vi::vi2, vi::vi0, 7), VNOP_U()},
				{VIADDIU_L(vi::vi1, vi::vi0, 9), VNOP_U()},
				{nopL, VNOP_U()},
				{nopL, VNOP_U()},
				{VIADDIU_L(vi::vi1, vi::vi0, 5), VNOP_U()},
				{VIBNE_L(vi::vi1, vi::vi0, 2), VNOP_U()},
				{nopL, VNOP_U()},
				{VIADDIU_L(vi::vi4, vi::vi0, 1), VNOP_U()},
				{VIADDIU_L(vi::vi5, vi::vi0, 1), VNOP_U()},
				EBitNopPair(),
				NopPair(),
			},
			nullptr},
		{"div_sqrt_rsqrt",
			{
				{VDIV_L(vf::vf1, 0, vf::vf2, 0), VNOP_U()},
				{VWAITQ_L(), VNOP_U()},
				{nopL, VADDq_U(mask::xyzw, vf::vf4, vf::vf1)},
				{VDIV_L(vf::vf1, 0, vf::vf3, 0), VNOP_U()},
				{VWAITQ_L(), VNOP_U()},
				{VFSAND_L(vi::vi4, 0xFFF), VADD_U(mask::xyzw, vf::vf5, vf::vf1, vf::vf2)},
				{VSQRT_L(vf::vf2, 1), VNOP_U()},
				{VWAITQ_L(), VNOP_U()},
				{VFSAND_L(vi::vi5, 0xFFF), VNOP_U()},
				{VRSQRT_L(vf::vf1, 0, vf::vf2, 0), VNOP_U()},
				EBitNopPair(),
				NopPair(),
			},
			[]() {
				VU0.VF[1].f = {6.0f, -3.0f, 2.0f, 1.0f};
				VU0.VF[2].f = {4.0f, -9.0f, 1.0f, 2.0f};
			}},
		{"flags_and_ops",
			{
				{VFSSET_L(0), VCLIP_U(vf::vf1, vf::vf2)},
				{nopL, VOPMULA_U(mask::xyz, vf::vf1, vf::vf2)},
				{nopL, VOPMSUB_U(mask::xyz, vf::vf3, vf::vf2, vf::vf1)},
				{nopL, VABS_U(mask::xyzw, vf::vf4, vf::vf1)},
				{VFCGET_L(vi::vi1), VFTOI4_U(mask::xyzw, vf::vf5, vf::vf3)},
				{VFMOR_L(vi::vi2, vi::vi0), VITOF4_U(mask::xyzw, vf::vf6, vf::vf5)},
				{VFSAND_L(vi::vi3, 0xFFF), VMAX_U(mask::xyzw, vf::vf7, vf::vf1, vf::vf2)},
				{VMR32_L(mask::xyzw, vf::vf8, vf::vf7), VMINI_U(mask::xyzw, vf::vf9, vf::vf1, vf::vf2)},
				EBitNopPair(),
				NopPair(),
			},
			[]() {
				VU0.VF[1].f = {-5.25f, 3.5f, -1.75f, 2.0f};
				VU0.VF[2].f = {2.0f, -4.0f, 6.0f, 3.0f};
			}},
		{"vi_every_two_pairs",
			{
				{VIADDIU_L(vi::vi1, vi::vi0, 10), VNOP_U()},
				{VIADDI_L(vi::vi2, vi::vi2, 1), VADD_U(mask::xyzw, vf::vf3, vf::vf3, vf::vf1)},
				{nopL, VMUL_U(mask::xyzw, vf::vf4, vf::vf4, vf::vf2)},
				{VIADDI_L(vi::vi3, vi::vi3, 3), VSUB_U(mask::xyzw, vf::vf5, vf::vf5, vf::vf1)},
				{nopL, VNOP_U()},
				{VIADDI_L(vi::vi1, vi::vi1, -1), VNOP_U()},
				{VIBNE_L(vi::vi1, vi::vi0, -6), VNOP_U()},
				{VIADDIU_L(vi::vi4, vi::vi4, 1), VNOP_U()},
				EBitNopPair(),
				NopPair(),
			},
			[]() {
				VU0.VF[1].f = {0.5f, -0.25f, 1.25f, 0.75f};
				VU0.VF[2].f = {1.1f, 0.9f, -1.2f, 1.0f};
				VU0.VF[3].f = {1.0f, 2.0f, 3.0f, 4.0f};
			}},
	};

	const u64 before = InterpVU0TapeReentriesForTest();
	for (const Case& c : cases)
	{
		for (u32 slice = 1; slice <= 40; ++slice)
		{
			SCOPED_TRACE(::testing::Message() << c.name << " slice " << slice);
			const std::vector<SliceSnap> want = RunVu0Slices(c.prog, c.seed, slice, false);
			const std::vector<SliceSnap> got = RunVu0Slices(c.prog, c.seed, slice, true);
			ExpectSlicesEqual(got, want);
			ASSERT_FALSE(HasFailure());
		}
	}
	EXPECT_GT(InterpVU0TapeReentriesForTest() - before, 0u) << "no slice went back to the tape after a step";
}

TEST(VuCachedInterp, SavestateFreezeRoundTrip)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);

	const std::vector<VuOp> prog = {
		{VIADDIU_L(vi::vi1, vi::vi0, 16), VNOP_U()},
		{VDIV_L(vf::vf1, 0, vf::vf2, 0), VNOP_U()},
		{VWAITQ_L(), VNOP_U()},
		{VIADDI_L(vi::vi1, vi::vi1, -1), VMULAq_U(mask::xyzw, vf::vf3)},
		{nopL, VMADD_U(mask::xyzw, vf::vf3, vf::vf1, vf::vf2)},
		{VFMOR_L(vi::vi4, vi::vi4), VCLIP_U(vf::vf3, vf::vf2) | mask::xyz},
		{VIBNE_L(vi::vi1, vi::vi0, -4), VADD_U(mask::xyzw, vf::vf4, vf::vf4, vf::vf3)},
		{VSQI_L(mask::xyzw, vf::vf4, vi::vi2), VNOP_U()},
		EBitNopPair(),
		NopPair(),
	};

	for (int vuIdx : {1, 0})
	{
		SCOPED_TRACE(::testing::Message() << "VU" << vuIdx);
		auto seed = [vuIdx]() {
			vuRegs[vuIdx].VF[1].f = {3.0f, -1.5f, 2.5f, 1.0f};
			vuRegs[vuIdx].VF[2].f = {2.0f, 0.5f, -1.0f, 4.0f};
			vuRegs[vuIdx].VF[3].f = {0.25f, 0.5f, 0.75f, 1.0f};
			vuRegs[vuIdx].VF[4].f = {0.0f, 0.0f, 0.0f, 0.0f};
			vuRegs[vuIdx].VI[2].US[0] = 0;
			vuRegs[vuIdx].VI[4].US[0] = 0;
		};

		// Uninterrupted scalar reference.
		const ParityState ref = RunSinglePass(vuIdx, prog, seed, 20000, false);

		// Cached run paused mid-program, frozen, wiped, restored, and resumed.
		ScopedCachedEnable on(true);
		ResetVuFresh(vuIdx);
		UploadProgram(vuIdx, 0, prog);
		GetInterp(vuIdx).Reset();
		GetInterp(vuIdx).SetStartPC(0);
		seed();

		// Execute part of the program (enough to run several cached loop iterations, not finish).
		GetInterp(vuIdx).Execute(40);
		ASSERT_NE(vuRegs[0].VI[REG_VPU_STAT].UL & RunBit(vuIdx), 0u)
			<< "program should still be mid-loop after 40 cycles";

		// Save micro regs + data mem + micro mem.
		SaveStateBase::VmStateBuffer stateBuf;
		{
			VuMicroFreezeState saver(stateBuf, true);
			ASSERT_TRUE(saver.FreezeVuMicro());
		}
		std::vector<u8> savedMem(vuRegs[vuIdx].Mem, vuRegs[vuIdx].Mem + MemSize(vuIdx));
		std::vector<u8> savedMicro(vuRegs[vuIdx].Micro, vuRegs[vuIdx].Micro + ProgSize(vuIdx));
		const u32 savedVpuStat = vuRegs[0].VI[REG_VPU_STAT].UL;

		// Corrupt state and reset caches.
		ResetVuFresh(vuIdx);
		std::memset(vuRegs[vuIdx].Micro, 0xCC, ProgSize(vuIdx));
		std::memset(vuRegs[vuIdx].Mem, 0xDD, MemSize(vuIdx));
		GetInterp(vuIdx).Reset();

		// Restore from savestate and resume.
		{
			VuMicroFreezeState loader(stateBuf, false);
			ASSERT_TRUE(loader.FreezeVuMicro());
		}
		std::memcpy(vuRegs[vuIdx].Mem, savedMem.data(), savedMem.size());
		std::memcpy(vuRegs[vuIdx].Micro, savedMicro.data(), savedMicro.size());
		vuRegs[0].VI[REG_VPU_STAT].UL = savedVpuStat;

		GetInterp(vuIdx).Execute(20000);
		EXPECT_EQ(vuRegs[0].VI[REG_VPU_STAT].UL & RunBit(vuIdx), 0u)
			<< "program should terminate after savestate resume";

		EXPECT_EQ(vuRegs[vuIdx].cycle, ref.regs.cycle);
		for (int r = 0; r < 32; ++r)
			for (int l = 0; l < 4; ++l)
				EXPECT_EQ(vuRegs[vuIdx].VF[r].UL[l], ref.regs.VF[r].UL[l])
					<< "VF[" << r << "]." << l;
		for (int l = 0; l < 4; ++l)
			EXPECT_EQ(vuRegs[vuIdx].ACC.UL[l], ref.regs.ACC.UL[l]);
		for (int r = 0; r < 16; ++r)
			EXPECT_EQ(vuRegs[vuIdx].VI[r].US[0], ref.regs.VI[r].US[0]) << "VI[" << r << "]";
		EXPECT_EQ(vuRegs[vuIdx].VI[REG_STATUS_FLAG].UL & 0xFFFu, ref.regs.VI[REG_STATUS_FLAG].UL & 0xFFFu);
		EXPECT_EQ(vuRegs[vuIdx].VI[REG_MAC_FLAG].UL & 0xFFFFu, ref.regs.VI[REG_MAC_FLAG].UL & 0xFFFFu);
		EXPECT_EQ(vuRegs[vuIdx].VI[REG_CLIP_FLAG].UL & 0xFFFFFFu, ref.regs.VI[REG_CLIP_FLAG].UL & 0xFFFFFFu);
		EXPECT_EQ(vuRegs[vuIdx].VI[REG_Q].UL, ref.regs.VI[REG_Q].UL);
		std::vector<u8> gotMem(vuRegs[vuIdx].Mem, vuRegs[vuIdx].Mem + MemSize(vuIdx));
		EXPECT_EQ(gotMem, ref.mem);
	}
}

TEST(VuCachedInterp, FlagHackDropsTheStatusOfAnFmacNothingReads)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	// Only the second ADD's status reaches the block end; nothing reads the first one's.
	const std::vector<VuOp> prog = {
		{nopL, VADD_U(mask::x, vf::vf3, vf::vf1, vf::vf1)},
		{nopL, VNOP_U()},
		{nopL, VNOP_U()},
		{nopL, VNOP_U()},
		{nopL, VNOP_U()},
		{nopL, VADD_U(mask::x, vf::vf4, vf::vf2, vf::vf2)},
		EBitNopPair(),
		NopPair(),
	};
	const auto seed = [] {
		VU1.VF[1].f = {-1.0f, 0.0f, 0.0f, 0.0f};
		VU1.VF[2].f = {1.0f, 0.0f, 0.0f, 0.0f};
	};
	constexpr u32 kSignSticky = 0x80u;

	const ParityState ref = RunSinglePass(1, prog, seed, 20000, false);
	ASSERT_EQ(ref.regs.VI[REG_STATUS_FLAG].UL & 0xFFFu, kSignSticky);

	const ParityState off = RunSinglePass(1, prog, seed, 20000, true, false);
	EXPECT_EQ(off.regs.VI[REG_STATUS_FLAG].UL & 0xFFFu, kSignSticky) << "hack off computes every flag";

	const ParityState on = RunSinglePass(1, prog, seed, 20000, true, true);
	EXPECT_EQ(on.regs.VI[REG_STATUS_FLAG].UL & 0xFFFu, 0u) << "hack on skips the first ADD's status, as the JIT does";
	EXPECT_EQ(on.regs.VF[3].UL[0], ref.regs.VF[3].UL[0]);
	EXPECT_EQ(on.regs.VF[4].UL[0], ref.regs.VF[4].UL[0]);
}

// Random FMAC programs with flag readers, a loop, and FSSET, DIV or both, whole and in slices, against the stepping
// interpreter. Operands include zeros, denormals and the largest exponents.
TEST(VuCachedInterp, StickyOnlyFmacsKeepTheStatusExact)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	std::mt19937 rng(0x57A7u);
	const auto pick = [&rng](u32 n) { return static_cast<u32>(rng() % n); };
	const auto operand = [&]() -> u32 {
		const u32 r = rng();
		switch (pick(10))
		{
			case 0: return r & 0x80000000u;
			case 1: return r & 0x807FFFFFu;
			case 2: return r | 0x7F000000u;
			case 3: return (r & 0x80FFFFFFu) | 0x01000000u;
			default: return (r & 0x83FFFFFFu) | 0x3C000000u;
		}
	};
	const auto fmac = [&]() -> u32 {
		static constexpr u8 kOps[] = {0x00, 0x04, 0x08, 0x0C, 0x18, 0x1C, 0x1E, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25,
			0x26, 0x27, 0x28, 0x29, 0x2A, 0x2C, 0x2D};
		static constexpr u8 kAccOps[][2] = {{0, 0}, {1, 1}, {2, 2}, {3, 3}, {6, 0}, {7, 0}, {7, 2}, {8, 0}, {8, 1},
			{8, 2}, {8, 3}, {9, 0}, {9, 1}, {9, 2}, {9, 3}, {10, 0}, {10, 1}, {10, 2}, {11, 0}, {11, 1}};
		const u32 fs = pick(21), ft = pick(21), fd = pick(13), m = 1u + pick(15);
		const u32 mask = (m & 1u ? mask::x : 0u) | (m & 2u ? mask::y : 0u) | (m & 4u ? mask::z : 0u) | (m & 8u ? mask::w : 0u);
		switch (pick(12))
		{
			case 0: return VOPMULA_U(mask::xyz, fs, ft);
			case 1: return VOPMSUB_U(mask::xyz, fd, fs, ft);
			case 2: case 3: case 4: case 5:
			{
				const auto& op = kAccOps[pick(std::size(kAccOps))];
				return UpperFD(mask, ft, fs, op[0], op[0] < 7 ? pick(4) : op[1]);
			}
			default:
			{
				const u32 op = kOps[pick(std::size(kOps))];
				return Upper(mask, ft, fs, fd, op < 0x1C ? op + pick(4) : op);
			}
		}
	};
	const auto lower = [&](u32 reads, u32 kind) -> u32 {
		const u32 it = 4u + pick(8);
		const bool div = (kind == 2) ? pick(2) : kind;
		if (pick(100) >= reads)
			return pick(3) ? nopL : VLQ_L(mask::xyzw, 13u + pick(8), vi::vi0, static_cast<s16>(pick(64)));
		switch (pick(10))
		{
			case 0: case 1: case 2: return VFSAND_L(it, 0xFFF);
			case 3: return VFSEQ_L(it, pick(0x1000));
			case 4: return VFSOR_L(it, pick(0x1000));
			case 5: return VFMAND_L(it, vi::vi2);
			case 6: case 7: return div ? VDIV_L(13u + pick(8), pick(4), 13u + pick(8), pick(4)) : VFSSET_L(pick(0x1000));
			case 8: return div ? VSQRT_L(13u + pick(8), pick(4)) : VFSSET_L(0);
			default: return VWAITQ_L();
		}
	};

	VuCachedInterp::ResetStats(0);
	VuCachedInterp::ResetStats(1);
	for (u32 n = 0; n < 2000; ++n)
	{
		const u32 reads = std::array{0u, 5u, 15u, 40u}[n & 3u];
		const u32 kind = (n >> 2) % 3u; // FSSET, DIV, both
		std::vector<VuOp> prog = {{VIADDIU_L(vi::vi1, vi::vi0, 3), VNOP_U()}, {VIADDIU_L(vi::vi2, vi::vi0, 0x7FFF), VNOP_U()}};
		const u32 body = 4u + pick(30);
		for (u32 i = 0; i < body; ++i)
			prog.push_back({lower(reads, kind), pick(5) ? fmac() : VNOP_U()});
		prog.push_back({VIADDI_L(vi::vi1, vi::vi1, -1), fmac()});
		prog.push_back({nopL, VNOP_U()});
		prog.push_back({VIBNE_L(vi::vi1, vi::vi0, -static_cast<s32>(body) - 3), fmac()});
		prog.push_back({lower(reads, kind), fmac()});
		for (u32 i = pick(8); i > 0; --i)
			prog.push_back({lower(reads, kind), fmac()});
		prog.push_back(EBitNopPair());
		prog.push_back(NopPair());

		std::array<u32, 64 * 4> quads;
		for (u32& q : quads)
			q = operand();
		const u32 status = pick(0x1000) | (pick(2) ? 0xC0u : 0u); // the tape has handlers for sticky Z and S set
		for (int vuIdx : {1, 0})
		{
			const auto seed = [&] {
				VURegs& vu = vuRegs[vuIdx];
				std::memcpy(vu.Mem, quads.data(), sizeof(quads));
				std::memcpy(&vu.VF[1], quads.data() + 4, 20 * 16);
				std::memcpy(&vu.ACC, quads.data() + 100, 16);
				vu.VI[REG_I].UL = quads[104];
				vu.VI[REG_STATUS_FLAG].UL = vu.statusflag = status;
			};
			AssertExactParity(vuIdx, "whole", prog, seed);

			const ParityState ref = RunSinglePass(vuIdx, prog, seed, 20000, false);
			RunSinglePass(vuIdx, prog, seed, 5u + n % 60u, true);
			for (u32 i = 0; i < 500 && (VU0.VI[REG_VPU_STAT].UL & RunBit(vuIdx)); ++i)
				GetInterp(vuIdx).Execute(5u + n % 60u);
			EXPECT_EQ(vuRegs[vuIdx].VI[REG_STATUS_FLAG].UL & 0xFFFu, ref.regs.VI[REG_STATUS_FLAG].UL & 0xFFFu);
			EXPECT_EQ(vuRegs[vuIdx].VI[REG_MAC_FLAG].UL & 0xFFFFu, ref.regs.VI[REG_MAC_FLAG].UL & 0xFFFFu);
			for (int r = 0; r < 16; ++r)
				EXPECT_EQ(vuRegs[vuIdx].VI[r].US[0], ref.regs.VI[r].US[0]) << "VI[" << r << "] in slices";
			ASSERT_FALSE(HasFailure()) << "program " << n << " on VU" << vuIdx;
		}
	}
	EXPECT_GT(VuCachedInterp::GetStats(0).stickyFmacs, 0u);
	EXPECT_GT(VuCachedInterp::GetStats(1).stickyFmacs, 0u);
}

// A divide, then an FMAC that waits on the one before it: the flags can land 1 to 3 cycles into the wait, and the
// status reads after that see them at the same cycle the stepper does, on the tape.
TEST(VuCachedInterp, ADivideLandingInsideAStallStaysOnTheTape)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	std::mt19937 rng(0xD1F1u);
	const auto pick = [&rng](u32 n) { return static_cast<u32>(rng() % n); };
	const auto anyMask = [&]() {
		const u32 m = 1u + pick(15);
		return (m & 1u ? mask::x : 0u) | (m & 2u ? mask::y : 0u) | (m & 4u ? mask::z : 0u) | (m & 8u ? mask::w : 0u);
	};
	const auto read = [&]() -> u32 {
		const u32 it = 4u + pick(8);
		switch (pick(5))
		{
			case 0: return VFSEQ_L(it, pick(0x1000));
			case 1: return VFSOR_L(it, pick(0x1000));
			case 2: return VFSSET_L(pick(0x1000));
			default: return VFSAND_L(it, 0xFFF);
		}
	};
	const auto divide = [&]() -> u32 {
		const u32 fs = 13u + pick(4), ft = 13u + pick(4);
		switch (pick(3))
		{
			case 0: return VSQRT_L(ft, pick(4));
			case 1: return VRSQRT_L(fs, pick(4), ft, pick(4));
			default: return VDIV_L(fs, pick(4), ft, pick(4));
		}
	};

	u64 fallbacks = 0;
	for (u32 n = 0; n < 3000; ++n)
	{
		std::vector<VuOp> prog;
		u32 last = 1u + pick(8);
		for (u32 round = 1u + pick(4); round > 0; --round)
		{
			// The FMAC in the divide's pair, then up to two pairs, then one that waits on it.
			prog.push_back({divide(), VADD_U(anyMask(), last, 1u + pick(8), 1u + pick(8))});
			for (u32 gap = pick(3); gap > 0; --gap)
				prog.push_back({pick(2) ? read() : nopL, pick(2) ? VMUL_U(anyMask(), 9u + pick(3), 1u + pick(8), 1u + pick(8)) : VNOP_U()});
			const u32 next = 1u + pick(8);
			prog.push_back({pick(2) ? read() : nopL, VMUL_U(mask::xyzw, next, last, 1u + pick(8))});
			last = next;
			for (u32 tail = pick(6); tail > 0; --tail)
				prog.push_back({pick(3) ? read() : nopL, pick(3) ? VMADDq_U(anyMask(), 9u + pick(3), 1u + pick(8)) : VNOP_U()});
		}
		for (u32 i = 0; i < 6; ++i)
			prog.push_back({read(), VNOP_U()});
		prog.push_back(EBitNopPair());
		prog.push_back(NopPair());

		std::array<u32, 20 * 4> quads;
		for (u32& q : quads)
		{
			const u32 r = rng();
			q = pick(4) ? (r & 0x807FFFFFu) | 0x3F000000u : (pick(2) ? 0u : r & 0x80000000u);
		}
		const u32 status = pick(0x1000);
		for (int vuIdx : {1, 0})
		{
			const auto seed = [&] {
				VURegs& vu = vuRegs[vuIdx];
				std::memcpy(&vu.VF[1], quads.data(), sizeof(quads));
				vu.VI[REG_STATUS_FLAG].UL = vu.statusflag = status;
			};
			VuCachedInterp::ResetStats(vuIdx);
			AssertExactParity(vuIdx, "whole", prog, seed);
			fallbacks += VuCachedInterp::GetStats(vuIdx).scalarFallbacks;

			const ParityState ref = RunSinglePass(vuIdx, prog, seed, 20000, false);
			RunSinglePass(vuIdx, prog, seed, 3u + n % 40u, true);
			for (u32 i = 0; i < 500 && (VU0.VI[REG_VPU_STAT].UL & RunBit(vuIdx)); ++i)
				GetInterp(vuIdx).Execute(3u + n % 40u);
			EXPECT_EQ(vuRegs[vuIdx].VI[REG_STATUS_FLAG].UL & 0xFFFu, ref.regs.VI[REG_STATUS_FLAG].UL & 0xFFFu);
			EXPECT_EQ(vuRegs[vuIdx].VI[REG_Q].UL, ref.regs.VI[REG_Q].UL);
			for (int r = 0; r < 16; ++r)
				EXPECT_EQ(vuRegs[vuIdx].VI[r].US[0], ref.regs.VI[r].US[0]) << "VI[" << r << "] in slices";
			for (int r = 9; r < 12; ++r)
				for (int l = 0; l < 4; ++l)
					EXPECT_EQ(vuRegs[vuIdx].VF[r].UL[l], ref.regs.VF[r].UL[l]) << "VF[" << r << "] in slices";
			ASSERT_FALSE(HasFailure()) << "program " << n << " on VU" << vuIdx;
		}
	}
	EXPECT_EQ(fallbacks, 0u);
}

// The tape divides on the host where the exponents are ordinary and the answer is kept; the stepper's run keeps it.
TEST(VuCachedInterp, DivMatchesAtTheEdgesOfTheHostsRange)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const std::vector<VuOp> prog = {{VDIV_L(vf::vf1, 0, vf::vf2, 0), VNOP_U()}, {VWAITQ_L(), VNOP_U()}, EBitNopPair(), NopPair()};
	static constexpr u32 kExps[] = {0, 1, 2, 64, 125, 126, 127, 128, 129, 253, 254, 255};
	static constexpr u32 kFracs[] = {0, 1, 0x2AAAAB, 0x7FFFFF};
	for (u32 n = 0; n < std::size(kExps) * std::size(kExps) * 16u; ++n)
	{
		const u32 fs = 0x80000000u | (kExps[n / 16u % std::size(kExps)] << 23) | kFracs[n & 3u];
		const u32 ft = (kExps[n / 16u / std::size(kExps)] << 23) | kFracs[(n >> 2) & 3u];
		AssertExactParity(1, "div", prog, [&] {
			VU1.VF[1].UL[0] = fs;
			VU1.VF[2].UL[0] = ft;
		});
		ASSERT_FALSE(HasFailure()) << std::hex << fs << " / " << ft;
	}
}

// The database's VU round modes are for the recompilers: 1 + 0.75 ulp rounds down, on the tape too.
TEST(VuCachedInterp, RoundsTowardZeroInEveryRoundMode)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const std::vector<VuOp> prog = {{VIADD_L(vi::vi0, vi::vi0, vi::vi0), VMADD_U(mask::xyzw, vf::vf3, vf::vf1, vf::vf2)}, EBitNopPair(), NopPair()};
	for (int vuIdx : {0, 1})
	{
		FPControlRegister& fpcr = vuIdx ? EmuConfig.Cpu.VU1FPCR : EmuConfig.Cpu.VU0FPCR;
		const FPControlRegister saved = fpcr;
		for (const FPRoundMode mode : {FPRoundMode::Nearest, FPRoundMode::PositiveInfinity, FPRoundMode::ChopZero})
		{
			fpcr.SetRoundMode(mode);
			const auto seed = [&] {
				vuRegs[vuIdx].ACC.f = {1.0f, 1.0f, 1.0f, 1.0f};
				vuRegs[vuIdx].VF[1].f = {0.75f, 0.75f, 0.75f, 0.75f};
				for (u32& lane : vuRegs[vuIdx].VF[2].UL)
					lane = 0x34000000u; // 2^-23
			};
			for (const bool tape : {false, true})
				EXPECT_EQ(RunSinglePass(vuIdx, prog, seed, 20000, tape).regs.VF[3].UL[0], 0x3F800000u) << "VU" << vuIdx << " tape " << tape;
		}
		fpcr = saved;
	}
}

// Fast VU1 math clamps a product as the JIT does, to the largest finite float; the PS2, and VU0, give 0x7FFFFFFF.
TEST(VuCachedInterp, Vu1FastMathClampsAndVu0StaysExact)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const std::vector<VuOp> prog = {{VIADD_L(vi::vi0, vi::vi0, vi::vi0), VMUL_U(mask::xyzw, vf::vf3, vf::vf1, vf::vf2)}, EBitNopPair(), NopPair()};
	const bool saved = EmuConfig.Speedhacks.vu1FastMath;
	EmuConfig.Speedhacks.vu1FastMath = true;
	for (int vuIdx : {0, 1})
	{
		const auto seed = [&] {
			for (u32& lane : vuRegs[vuIdx].VF[1].UL)
				lane = 0x7F7FFFFFu;
			vuRegs[vuIdx].VF[2].f = {2.0f, 2.0f, 2.0f, 2.0f};
		};
		EXPECT_EQ(RunSinglePass(vuIdx, prog, seed, 20000, true).regs.VF[3].UL[0], vuIdx ? 0x7F7FFFFFu : 0x7FFFFFFFu) << "VU" << vuIdx;
	}
	EmuConfig.Speedhacks.vu1FastMath = false;
	EXPECT_EQ(RunSinglePass(1, prog, [] {
		for (u32& lane : VU1.VF[1].UL)
			lane = 0x7F7FFFFFu;
		VU1.VF[2].f = {2.0f, 2.0f, 2.0f, 2.0f};
	}, 20000, true).regs.VF[3].UL[0], 0x7FFFFFFFu);
	EmuConfig.Speedhacks.vu1FastMath = saved;
}

// The adds that pack an integer into a float keep the PS2's guard bit under fast VU1 math too, in every shape and round
// mode, and the sums of the other adds stay the host's.
TEST(VuCachedInterp, Vu1FastMathPacksIntegersAsTheConsole)
{
	using namespace packed;
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const bool saved = EmuConfig.Speedhacks.vu1FastMath;
	const FPControlRegister savedFpcr = EmuConfig.Cpu.VU1FPCR;
	EmuConfig.Speedhacks.vu1FastMath = true;
	const auto limited = [](std::vector<VuOp> p, u32 limit) {
		p.insert(p.end(), {LoadI(limit), U(VMINIi_U(mask::xyzw, 8, 7)), EBit(Nop())});
		return p;
	};
	const std::vector<VuOp> sums[] = {
		{U(VADD_U(mask::xyzw, 7, 31, 6))},
		{U(VADD_U(mask::xyzw, 7, 6, 31))},
		{U(VSUB_U(mask::xyzw, 7, 31, 16))},
		{U(VADDAx_U(mask::xyzw, 31, 0)), U(VMADD_U(mask::xyzw, 7, 30, 6))},
		{U(VADDAx_U(mask::xyzw, 31, 0)), U(VMSUB_U(mask::xyzw, 7, 30, 16))},
		{U(VADDAx_U(mask::xyzw, 31, 0)), U(VMADDw_U(mask::xyzw, 7, 6, 0))},
	};
	for (const std::vector<VuOp>& sum : sums)
	{
		SCOPED_TRACE(::testing::Message() << "sum " << (&sum - sums));
		for (const u32 limit : {kLimit, kPlain})
		{
			VuTestHarness h(1);
			SeedPacked(h);
			h.LoadProgram(limited(sum, limit));
			h.RunInterpOnly();
			for (u32 l = 0; l < 4; l++)
				EXPECT_EQ(h.GetVfBitsInterp(7, "xyzw"[l]), limit == kLimit ? kSum[l] : kSumTowardZero - (l == 3)) << "lane " << l << " limit " << std::hex << limit;
		}
	}
	for (const FPRoundMode mode : {FPRoundMode::Nearest, FPRoundMode::PositiveInfinity, FPRoundMode::ChopZero})
	{
		EmuConfig.Cpu.VU1FPCR.SetRoundMode(mode);
		VuTestHarness h(1);
		SeedPacked(h);
		h.LoadProgram(limited(sums[0], kLimit));
		h.RunInterpOnly();
		EXPECT_EQ(h.GetVfBitsInterp(7, 'x'), kBias);
	}
	EmuConfig.Cpu.VU1FPCR = savedFpcr;

	for (const auto& build : {+[](u32 n) { return PipelinedLoop(n); }, +[](u32 n) { return ConstantFromAnEarlierBlock(n); },
			 +[](u32 n) { return ConstantFromTheEndOfTheLoop(n + 1); }})
	{
		for (const u32 passes : {1u, 2u, 3u, 9u})
		{
			std::vector<u32> words[2];
			for (const bool fast : {false, true})
			{
				EmuConfig.Speedhacks.vu1FastMath = fast;
				VuTestHarness h(1);
				SeedPacked(h);
				h.LoadProgram(build(passes));
				h.RunInterpOnly();
				for (u32 at = 0x200; at < 0x300; at += 4)
					words[fast].push_back(h.GetMemU32Interp(at));
			}
			EXPECT_EQ(words[0], words[1]) << "passes " << passes;
		}
	}
	EmuConfig.Speedhacks.vu1FastMath = saved;
}

// Only the constant in the block after the add's changes: a limit that packs an integer comes and goes.
TEST(VuCachedInterp, Vu1FastMathFollowsTheLimitOfTheNextBlock)
{
	using namespace packed;
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	ScopedCachedEnable mode(true);
	const bool saved = EmuConfig.Speedhacks.vu1FastMath;
	EmuConfig.Speedhacks.vu1FastMath = true;
	std::vector<VuOp> prog = {U(VADD_U(mask::xyzw, 7, 31, 6)), L(VB_L(20 - 1 - 1)), Nop()};
	prog.resize(20, Nop());
	prog.insert(prog.end(), {LoadI(kPlain), U(VMINIi_U(mask::xyzw, 8, 7)), EBit(Nop()), Nop()});
	CpuIntVU1.Reset();
	for (const u32 limit : {kPlain, kLimit, kPlain, kLimit})
	{
		prog[20] = LoadI(limit);
		ClearThenUpload(prog);
		ResetVuFresh(1);
		for (u32 l = 0; l < 4; l++)
		{
			VU1.VF[31].UL[l] = kBias;
			VU1.VF[6].UL[l] = kColour[l];
		}
		CpuIntVU1.Execute(4096);
		EXPECT_EQ(VU1.VF[7].UL[0], limit == kLimit ? kBias : kSumTowardZero) << std::hex << limit;
	}
	EmuConfig.Speedhacks.vu1FastMath = saved;
	CpuIntVU1.Reset();
}

// New code after a block that packs nothing else leaves the block's tape as it is.
TEST(VuCachedInterp, Vu1FastMathKeepsBlocksBeforeNewCode)
{
	using namespace packed;
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	ScopedCachedEnable mode(true);
	const bool saved = EmuConfig.Speedhacks.vu1FastMath;
	EmuConfig.Speedhacks.vu1FastMath = true;
	std::vector<VuOp> prog = {U(VADD_U(mask::xyzw, 7, 31, 6)), L(VB_L(40 - 1 - 1)), Nop()};
	prog.resize(40, Nop());
	prog.insert(prog.end(), {LoadI(kLimit), U(VMINIi_U(mask::xyzw, 8, 7)), U(VADD_U(mask::xyzw, 9, 0, 0))});
	prog.resize(56, Nop()); // past the add, up to which the first block's flags depend on the code
	prog.insert(prog.end(), {LoadI(0), EBit(Nop()), Nop()});
	CpuIntVU1.Reset();
	VuCachedInterp::ResetStats(1);
	constexpr u32 uploads = 20;
	for (u32 i = 0; i < uploads; i++)
	{
		prog[56] = LoadI(0x3F800000u + i);
		ClearThenUpload(prog);
		ResetVuFresh(1);
		for (u32 l = 0; l < 4; l++)
		{
			VU1.VF[31].UL[l] = kBias;
			VU1.VF[6].UL[l] = kColour[l];
		}
		CpuIntVU1.Execute(4096);
		EXPECT_EQ(VU1.VF[7].UL[0], kBias);
	}
	EXPECT_EQ(VuCachedInterp::GetStats(1).blockCompiles, uploads + 1u);
	EmuConfig.Speedhacks.vu1FastMath = saved;
	CpuIntVU1.Reset();
}

// The limit's constant stays in I where a run stops and the next one goes on, whatever the length of the slices.
TEST(VuCachedInterp, Vu1FastMathPacksIntegersInSlices)
{
	using namespace packed;
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	ScopedCachedEnable mode(true);
	const bool saved = EmuConfig.Speedhacks.vu1FastMath;
	EmuConfig.Speedhacks.vu1FastMath = true;
	std::vector<VuOp> prog = {LoadI(kLimit), L(VB_L(1)), Nop()};
	prog.resize(20, Nop());
	prog.insert(prog.end(), {U(VADD_U(mask::xyzw, 7, 31, 6)), Nop(), Nop(), Nop(), U(VMINIi_U(mask::xyzw, 8, 7)), EBit(Nop()), Nop()});
	for (u32 slice = 2; slice < 40; slice++)
	{
		CpuIntVU1.Reset();
		ClearThenUpload(prog);
		ResetVuFresh(1);
		for (u32 l = 0; l < 4; l++)
		{
			VU1.VF[31].UL[l] = kBias;
			VU1.VF[6].UL[l] = kColour[l];
		}
		for (u32 i = 0; i < 100; i++)
			CpuIntVU1.Execute(slice);
		EXPECT_EQ(VU1.VF[7].UL[0], kBias) << "slice " << slice;
	}
	EmuConfig.Speedhacks.vu1FastMath = saved;
	CpuIntVU1.Reset();
}

// OPMULA and OPMSUB multiply lane w by I, with exact and with fast math.
TEST(VuCachedInterp, OuterProductsMultiplyLaneWByI)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const bool saved = EmuConfig.Speedhacks.vu1FastMath;
	const std::vector<VuOp> prog = {{0, VOPMULA_U(mask::xyzw, vf::vf1, vf::vf2)}, {0, VOPMSUB_U(mask::xyzw, vf::vf3, vf::vf2, vf::vf1)}, EBitNopPair(), NopPair()};
	const auto run = [&](int vuIdx, bool tape) {
		return RunSinglePass(vuIdx, prog, [vuIdx] {
			vuRegs[vuIdx].VF[1].f = {2.0f, 3.0f, 5.0f, 7.0f};
			vuRegs[vuIdx].VF[2].f = {11.0f, 13.0f, 17.0f, 19.0f};
			vuRegs[vuIdx].VI[REG_I].F = 3.0f;
		}, 20000, tape);
	};
	for (const bool fast : {false, true})
	{
		EmuConfig.Speedhacks.vu1FastMath = fast;
		for (int vuIdx : {0, 1})
		{
			for (const bool tape : {false, true})
			{
				const auto r = run(vuIdx, tape);
				EXPECT_EQ(r.regs.ACC.F[3], 21.0f) << "VU" << vuIdx << " fast " << fast << " tape " << tape;
				EXPECT_EQ(r.regs.VF[3].F[3], 21.0f - 57.0f) << "VU" << vuIdx << " fast " << fast << " tape " << tape;
				EXPECT_EQ(r.regs.VF[3].F[0], 3.0f * 17.0f - 13.0f * 5.0f);
			}
		}
	}
	EmuConfig.Speedhacks.vu1FastMath = saved;
}

// Every store first moves a kick that is under way on: it changes a quadword that has not left, not one that has.
TEST(VuCachedInterp, AStoreDuringAKickChangesOnlyWhatHasNotLeft)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	for (const s16 quad : {s16(1), s16(19)})
	{
		for (const u32 store : {VSQ_L(mask::xyzw, vf::vf1, vi::vi0, quad), VSQ_L(mask::x, vf::vf1, vi::vi0, quad),
				 VSQI_L(mask::xyzw, vf::vf1, vi::vi2), VSQD_L(mask::xyzw, vf::vf1, vi::vi3),
				 VISW_L(mask::xyzw, vi::vi3, vi::vi0, quad), VISWR_L(mask::xyzw, vi::vi3, vi::vi2)})
		{
			const std::vector<VuOp> prog = {
				{VIADDIU_L(vi::vi2, vi::vi0, quad), VNOP_U()},
				{VIADDIU_L(vi::vi3, vi::vi0, quad + 1), VNOP_U()},
				{VIADDIU_L(vi::vi1, vi::vi0, 3), VNOP_U()},
				{VXGKICK_L(vi::vi0), VNOP_U()},
				{VIADDI_L(vi::vi1, vi::vi1, -1), VNOP_U()},
				{nopL, VNOP_U()},
				{VIBNE_L(vi::vi1, vi::vi0, -3), VNOP_U()},
				{nopL, VNOP_U()},
				{store, VNOP_U()},
				EBitNopPair(),
				NopPair(),
			};
			AssertExactParity(1, "store", prog, [] {
				// An A+D packet of 20 quadwords.
				WriteQuadU32(1, 0, 0x00008014u, (1u << 28), 0x0000000Eu, 0u);
				for (u32 i = 1; i <= 20; ++i)
					WriteQuadU32(1, i, i, i, 0x0000000Fu, 0u);
				VU1.VF[1].f = {1.0f, 2.0f, 3.0f, 4.0f};
			});
			ASSERT_FALSE(HasFailure()) << std::hex << store << " to quadword " << quad;
		}
	}
}

// The tape works ahead on a broadcast ft and reuses that until the register, Q or I changes.
TEST(VuCachedInterp, BroadcastMultipliesSeeEveryWriteToFt)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	constexpr u32 kIBit = 0x80000000u;
	const u32 useFt = VMULx_U(mask::xyzw, 11, 4, 5);
	const VuOp writers[] = {
		{VLQ_L(mask::xyzw, 5, vi::vi0, 3), useFt},
		{VLQI_L(mask::x, 5, vi::vi1), useFt},
		{VLQD_L(mask::x, 5, vi::vi1), useFt},
		{VMOVE_L(mask::xyzw, 5, 6), useFt},
		{VMR32_L(mask::xyzw, 5, 6), useFt},
		{VMFIR_L(mask::xyzw, 5, vi::vi1), useFt},
		{VMOVE_L(mask::xyzw, 5, 11), useFt},
		{VLQ_L(mask::xyzw, 5, vi::vi0, 3), VMULx_U(mask::xyzw, 5, 4, 5)},
		{nopL, VMULx_U(mask::x, 5, 4, 5)},
		{nopL, VADD_U(mask::xyzw, 5, 4, 6)},
		{nopL, VMAX_U(mask::xyzw, 5, 4, 6)},
		{nopL, VABS_U(mask::xyzw, 5, 6)},
		{VDIV_L(4, 0, 6, 1), VMULq_U(mask::xyzw, 11, 4)},
		{0x40490FDBu, VMULi_U(mask::xyzw, 11, 4) | kIBit},
	};
	for (int vuIdx : {0, 1})
	{
		const auto seed = [&] {
			for (u32 r = 4; r < 7; ++r)
			{
				for (u32 l = 0; l < 4; ++l)
					vuRegs[vuIdx].VF[r].F[l] = -1.1f * static_cast<float>(r * 4 + l);
			}
			for (u32 q = 0; q < 4; ++q)
				WriteQuad(vuIdx, q, 7.3f + q, 2.0f, 3.0f, 4.0f);
			vuRegs[vuIdx].VI[vi::vi1].UL = 2;
			vuRegs[vuIdx].VI[REG_I].F = 1.7f;
		};
		for (const VuOp& writer : writers)
		{
			for (const u32 use : {VMULx_U(mask::xyzw, 0, 4, 5), VMADDx_U(mask::xyz, 0, 4, 5), VMULq_U(mask::xyzw, 0, 4), VMULi_U(mask::xyzw, 0, 4)})
			{
				const auto into = [&](u32 fd) { return VuOp{nopL, use | (fd << 6)}; };
				const VuOp waitQ = {VWAITQ_L(), VNOP_U()};
				const std::vector<VuOp> prog = {into(10), writer, into(12), waitQ, into(13), {VDIV_L(4, 1, 6, 2), VNOP_U()}, waitQ,
					{VDIV_L(4, 2, 6, 3), VNOP_U()}, waitQ, into(14), EBitNopPair(), NopPair()};
				AssertExactParity(vuIdx, "write to ft", prog, seed);
				ASSERT_FALSE(HasFailure()) << "writer " << (&writer - writers) << ", use " << std::hex << use << " on VU" << vuIdx;
			}
		}
	}
}

// San Andreas spins R this way to skip values.
TEST(VuCachedInterp, RnextIntoVf00MovesR)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const auto run = [](int vuIdx, u32 ft, bool cached) {
		const VuOp rnext = {BuildLowerT3(0x3C, 0x10, ft, 0, mask::xyzw), VNOP_U()};
		const std::vector<VuOp> prog = {rnext, rnext, rnext, EBitNopPair(), NopPair()};
		const ParityState got = RunSinglePass(vuIdx, prog, [&] { vuRegs[vuIdx].VI[REG_R].UL = 0x3F923456u; }, 20000, cached);
		EXPECT_EQ(got.regs.VF[0].UL[0], 0u);
		return got.regs.VI[REG_R].UL;
	};
	for (int vuIdx : {0, 1})
	{
		for (bool cached : {true, false})
			EXPECT_EQ(run(vuIdx, vf::vf0, cached), run(vuIdx, vf::vf4, cached)) << "VU" << vuIdx << " cached=" << cached;
	}
}

TEST(VuCachedInterp, RepeatedJumpStaysOnTheTape)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	// A loop of 100 trips that calls the last block with JALR; the block returns with JR.
	const std::vector<VuOp> prog = {
		{VIADDIU_L(vi::vi1, vi::vi0, 100), VNOP_U()},
		{VIADDIU_L(vi::vi2, vi::vi0, 11), VNOP_U()},
		{nopL, VNOP_U()},
		{VJALR_L(vi::vi3, vi::vi2), VNOP_U()},
		{VIADDI_L(vi::vi1, vi::vi1, -1), VNOP_U()},
		{nopL, VNOP_U()},
		{nopL, VNOP_U()},
		{VIBNE_L(vi::vi1, vi::vi0, -5), VNOP_U()},
		{nopL, VNOP_U()},
		EBitNopPair(),
		NopPair(),
		{nopL, VADD_U(mask::xyzw, vf::vf5, vf::vf5, vf::vf2)},
		{VJR_L(vi::vi3), VNOP_U()},
		{nopL, VNOP_U()},
	};
	for (int vuIdx : {1, 0})
	{
		const auto seed = [&] { vuRegs[vuIdx].VF[2].f = {1.0f, 2.0f, -1.0f, 0.5f}; };
		AssertExactParity(vuIdx, "call loop", prog, seed);
		VuCachedInterp::ResetStats(vuIdx);
		const ParityState got = RunSinglePass(vuIdx, prog, seed, 20000, true);
		EXPECT_EQ(got.regs.VF[5].f.x, 100.0f);
		EXPECT_LT(VuCachedInterp::GetStats(vuIdx).cacheHits, 10u) << "lookups on VU" << vuIdx;
	}
}

// The tape refuses the first block (CLIP with FCSET in one pair); the loop after it must not be stepped to the end.
TEST(VuCachedInterp, Vu1ReturnsToTheTapeAfterARefusedBlock)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	std::vector<VuOp> prog = {{VFCSET_L(0x123456), VCLIP_U(vf::vf1, vf::vf2)}};
	const std::vector<VuOp> loop = AddLoopProgram(50);
	prog.insert(prog.end(), loop.begin(), loop.end());
	const auto seed = [] {
		VU1.VF[1].f = {-5.0f, 3.0f, 1.0f, 1.0f};
		VU1.VF[2].f = {1.5f, -2.0f, 0.25f, 4.0f};
	};
	AssertExactParity(1, "refused then loop", prog, seed);
	VuCachedInterp::ResetStats(1);
	RunSinglePass(1, prog, seed, 20000, true);
	EXPECT_GT(VuCachedInterp::GetStats(1).blockCompiles, 0u);
}

// Random graphs of blocks one to six pairs long, joined by every kind of branch and full of flag readers, so reads
// of flag instances older than a block's entry are common. Whole runs and slices against the stepping interpreter.
TEST(VuCachedInterp, ShortBlocksSeeOlderFlagInstances)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	std::mt19937 rng(0xB10Cu);
	const auto pick = [&rng](u32 n) { return static_cast<u32>(rng() % n); };
	const auto upper = [&]() -> u32 {
		const u32 fs = 1u + pick(8), ft = 1u + pick(8), fd = 1u + pick(8);
		const u32 mask = std::array{mask::xyzw, mask::x, mask::xyz, mask::w}[pick(4)];
		switch (pick(6))
		{
			case 0: return VNOP_U();
			case 1: return VCLIP_U(fs, ft) | mask::xyz; // the field an assembler sets
			case 2: return VSUB_U(mask, fd, fs, ft);
			case 3: return VMUL_U(mask, fd, fs, ft);
			default: return VADD_U(mask, fd, fs, ft);
		}
	};
	const auto lower = [&]() -> u32 {
		const u32 it = 4u + pick(6);
		switch (pick(12))
		{
			case 0: return VFSAND_L(it, 0xFFF);
			case 1: return VFSEQ_L(it, pick(0x1000));
			case 2: return VFSOR_L(it, pick(0x1000));
			case 3: return VFCGET_L(it);
			case 4: return VFCAND_L(rng() & 0xFFFFFFu);
			case 5: return VFCOR_L(rng() & 0xFFFFFFu);
			case 6: return VIADD_L(it, it, vi::vi1);
			case 7: case 8: return VFMAND_L(it, vi::vi12 + pick(3));
			default: return nopL;
		}
	};

	for (u32 n = 0; n < 3000; ++n)
	{
		constexpr u32 kBlocks = 7; // vi10 to vi15 hold the starts of blocks 1 to 6
		std::array<u32, kBlocks> body;
		std::array<u32, kBlocks + 1> start;
		start[0] = 9;
		for (u32 b = 0; b < kBlocks; ++b)
		{
			body[b] = pick(5);
			start[b + 1] = start[b] + body[b] + 2;
		}
		std::vector<VuOp> prog = {{VIADDIU_L(vi::vi3, vi::vi0, 6), VNOP_U()}};
		for (u32 b = 1; b < kBlocks; ++b)
			prog.push_back({VIADDIU_L(9 + b, vi::vi0, start[b]), VNOP_U()});
		prog.push_back({VB_L(1), VNOP_U()});
		prog.push_back({nopL, VNOP_U()});
		for (u32 b = 0; b < kBlocks; ++b)
		{
			for (u32 i = 0; i < body[b]; ++i)
				prog.push_back({lower(), upper()});
			const u32 next = std::min(b + 1 + pick(3), kBlocks - 1);
			const s16 skip = static_cast<s16>(static_cast<s32>(start[std::max(next, b + 1)]) - static_cast<s32>(prog.size()) - 1);
			u32 branch = VIBNE_L(vi::vi4 + pick(6), vi::vi0, skip);
			const u32 kind = pick(5);
			if (kind == 0)
				branch = VB_L(skip);
			else if (kind <= 2 && b + 1 < kBlocks)
				branch = VJR_L(9 + std::max(next, b + 1));
			prog.push_back({branch, upper()});
			prog.push_back({lower(), upper()});
		}
		prog.push_back({VIADDI_L(vi::vi3, vi::vi3, -1), upper()});
		prog.push_back({lower(), upper()});
		prog.push_back({lower(), upper()});
		prog.push_back({VIBNE_L(vi::vi3, vi::vi0, static_cast<s16>(static_cast<s32>(start[0]) - static_cast<s32>(prog.size()) - 1)), upper()});
		prog.push_back({lower(), upper()});
		prog.push_back(EBitNopPair());
		prog.push_back(NopPair());

		std::array<float, 8 * 4> regs;
		for (float& f : regs)
			f = std::array{0.0f, 1.0f, -1.0f, 2.5f, -0.5f, 1.0e30f, -1.0e-30f, 3.0f}[pick(8)];
		for (int vuIdx : {1, 0})
		{
			const auto seed = [&] { std::memcpy(&vuRegs[vuIdx].VF[1], regs.data(), sizeof(regs)); };
			AssertExactParity(vuIdx, "whole", prog, seed);

			const ParityState ref = RunSinglePass(vuIdx, prog, seed, 20000, false);
			const u32 slice = 3u + n % 40u;
			RunSinglePass(vuIdx, prog, seed, slice, true);
			for (u32 i = 0; i < 2000 && (VU0.VI[REG_VPU_STAT].UL & RunBit(vuIdx)); ++i)
				GetInterp(vuIdx).Execute(slice);
			for (int r = 0; r < 16; ++r)
				EXPECT_EQ(vuRegs[vuIdx].VI[r].US[0], ref.regs.VI[r].US[0]) << "VI[" << r << "] in slices";
			for (u32 r : {REG_STATUS_FLAG, REG_MAC_FLAG, REG_CLIP_FLAG})
				EXPECT_EQ(vuRegs[vuIdx].VI[r].UL, ref.regs.VI[r].UL) << "VI[" << r << "] in slices";
			ASSERT_FALSE(HasFailure()) << "program " << n << " on VU" << vuIdx;
		}
	}
}

TEST(VuCachedInterp, ScalarFallbackCompilesStayBounded)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const ScopedCachedEnable cached(true);
	const auto vu0_saved = std::make_unique<VURegs>(vuRegs[0]);
	const auto vu1_saved = std::make_unique<VURegs>(vuRegs[1]);
	const bool saved_enable_vu1 = EmuConfig.Cpu.Recompiler.EnableVU1;
	const bool saved_vu_thread = EmuConfig.Speedhacks.vuThread;
	EmuConfig.Cpu.Recompiler.EnableVU1 = false;
	EmuConfig.Speedhacks.vuThread = false;
	CpuIntVU1.Reset();
	VuCachedInterp::ResetStats(1);

	for (u32 i = 0; i < 8500; ++i)
	{
		const VuOp pair = {VFCSET_L(i & 0xFFFFFFu), VCLIP_U(vf::vf1, vf::vf2)};
		std::memcpy(VU1.Micro, &pair.lower, 4);
		std::memcpy(VU1.Micro + 4, &pair.upper, 4);
		const VuOp ebit = EBitNopPair();
		std::memcpy(VU1.Micro + 8, &ebit.lower, 4);
		std::memcpy(VU1.Micro + 12, &ebit.upper, 4);
		CpuIntVU1.Clear(0, 16);
		VU1.VI[REG_TPC].UL = 0;
		VU0.VI[REG_VPU_STAT].UL = 0x100u;
		VU1.flags = 0;
		VU1.cycle = 0;
		CpuIntVU1.Execute(10);
	}

	EXPECT_GE(VuCachedInterp::GetStats(1).scalarFallbacks, 8500u);
	EXPECT_LE(VuCachedInterp::GetCachedBlockCountForTest(1), 8192u);
	CpuIntVU1.Reset();
	EmuConfig.Speedhacks.vuThread = saved_vu_thread;
	EmuConfig.Cpu.Recompiler.EnableVU1 = saved_enable_vu1;
	vuRegs[1] = *vu1_saved;
	vuRegs[0] = *vu0_saved;
}

TEST(VuCachedInterp, StandaloneVuMicroFreezeClearsSegmentsWithoutWipingPipes)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const auto vu0_saved = std::make_unique<VURegs>(vuRegs[0]);
	const auto vu1_saved = std::make_unique<VURegs>(vuRegs[1]);
	const bool saved_uses_handler = g_vu0MemUsesHandler;
	const u64 saved_ee_cycle = cpuRegs.cycle;
	BaseVUmicroCPU* const saved_vu0_cpu = CpuVU0;
	CpuVU0 = &CpuIntVU0;
	g_vu0MemUsesHandler = true;

	const auto write_micro = [](const std::vector<VuOp>& ops) {
		std::memset(VU0.Micro, 0, VU0_PROGSIZE);
		for (size_t i = 0; i < ops.size(); ++i)
		{
			std::memcpy(VU0.Micro + i * 8, &ops[i].lower, 4);
			std::memcpy(VU0.Micro + i * 8 + 4, &ops[i].upper, 4);
		}
	};

	// State B: Program B writes vf4 in pair 0 and has an in-flight fmac pipe entry.
	const std::vector<VuOp> progB = {
		{VMOVE_L(mask::xyzw, vf::vf4, vf::vf3), VNOP_U()},
		NopPair(),
		NopPair(),
		EBitNopPair(),
		NopPair(),
	};
	CpuIntVU0.Reset();
	write_micro(progB);
	VU0.VI[REG_TPC].UL = 0;
	VU0.VI[REG_VPU_STAT].UL = 1;
	VU0.flags = 0;
	VU0.cycle = 100;
	VU0.fmaccount = 1;
	VU0.fmacreadpos = 0;
	VU0.fmacwritepos = 1;
	VU0.fmac[0] = {98, 4, 5, 0, 0};
	for (u32 k = 0; k < 4; ++k)
	{
		VU0.VF[3].F[k] = 9.0f;
		VU0.VF[4].F[k] = 1.0f;
	}
	SaveStateBase::VmStateBuffer state_buf;
	{
		VuMicroFreezeState saver(state_buf, true);
		ASSERT_TRUE(saver.FreezeVuMicro());
	}

	// State A: Program A is pure NOPs so lookahead caches segment[0] and defers sync.
	const std::vector<VuOp> progA = {
		NopPair(),
		NopPair(),
		NopPair(),
		EBitNopPair(),
		NopPair(),
	};
	CpuIntVU0.Reset();
	write_micro(progA);
	VU0.VI[REG_TPC].UL = 0;
	VU0.VI[REG_VPU_STAT].UL = 1;
	VU0.flags = 0;
	VU0.cycle = 100;
	cpuRegs.cycle = 102;
	vu0SyncForTransfer(4, false);

	// Load State B via standalone vuMicroFreeze() (as savestate load does).
	write_micro(progB);
	{
		VuMicroFreezeState loader(state_buf, false);
		ASSERT_TRUE(loader.FreezeVuMicro());
	}
	EXPECT_EQ(VU0.fmaccount, 1u);

	// Stale s_segments[0] from Program A would defer instead of running Program B's VMOVE.
	cpuRegs.cycle = 102;
	vu0SyncForTransfer(4, false);
	EXPECT_EQ(VU0.VF[4].F[0], 9.0f);

	CpuIntVU0.Reset();
	CpuVU0 = saved_vu0_cpu;
	g_vu0MemUsesHandler = saved_uses_handler;
	cpuRegs.cycle = saved_ee_cycle;
	vuRegs[1] = *vu1_saved;
	vuRegs[0] = *vu0_saved;
}

TEST(VuCachedInterp, ClipOnlyRemapAndJumpChainsExact)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	// Block 0 sets vi1=10 and vi2=block2, jumps via JR to Block 1 (CLIP-only remap across branches/jumps
	// where next blocks read older clip instances 0..2 via FCAND/FCEQ/FCOR/FCGET).
	const std::vector<VuOp> prog = {
		{VIADDIU_L(vi::vi1, vi::vi0, 10), VNOP_U()},                     // 0
		{VIADDIU_L(vi::vi2, vi::vi0, 6), VNOP_U()},                      // 1
		{VFCSET_L(0x123456), VNOP_U()},                                  // 2
		{VJR_L(vi::vi2), VCLIP_U(vf::vf1, vf::vf2) | mask::xyz},         // 3
		{nopL, VCLIP_U(vf::vf3, vf::vf2) | mask::xyz},                   // 4
		NopPair(),                                                       // 5
		// Block at pair 6: reads older clip slots, loops via IBNE with ClipOnly remap, then EBit.
		{VFCAND_L(0x00003F), VCLIP_U(vf::vf1, vf::vf2) | mask::xyz},     // 6
		{VFCGET_L(vi::vi4), VNOP_U()},                                   // 7
		{VFCEQ_L(0x123456), VNOP_U()},                                   // 8
		{VFCOR_L(0xFFFFC0), VNOP_U()},                                   // 9
		{VIADDI_L(vi::vi1, vi::vi1, -1), VNOP_U()},                      // 10
		{VIBNE_L(vi::vi1, vi::vi0, -6), VNOP_U()},                       // 11
		{nopL, VNOP_U()},                                                // 12
		EBitNopPair(),                                                   // 13
		NopPair(),                                                       // 14
	};
	for (int vuIdx : {1, 0})
	{
		const auto seed = [&] {
			vuRegs[vuIdx].VF[1].f = {-5.0f, 3.0f, 1.0f, 2.0f};
			vuRegs[vuIdx].VF[2].f = {1.5f, -2.0f, 0.25f, 4.0f};
			vuRegs[vuIdx].VF[3].f = {8.0f, -9.0f, 0.5f, 1.0f};
		};
		AssertExactParity(vuIdx, "clip-only remap", prog, seed);
		// Also verify sliced execution parity across block-end slow stops.
		const ParityState ref = RunSinglePass(vuIdx, prog, seed, 20000, false);
		RunSinglePass(vuIdx, prog, seed, 7, true);
		for (u32 i = 0; i < 200 && (VU0.VI[REG_VPU_STAT].UL & RunBit(vuIdx)); ++i)
			GetInterp(vuIdx).Execute(7);
		EXPECT_EQ(vuRegs[vuIdx].VI[vi::vi4].US[0], ref.regs.VI[vi::vi4].US[0]) << "VU" << vuIdx;
		EXPECT_EQ(vuRegs[vuIdx].VI[REG_CLIP_FLAG].UL, ref.regs.VI[REG_CLIP_FLAG].UL) << "VU" << vuIdx;
		EXPECT_EQ(vuRegs[vuIdx].clipflag, ref.regs.clipflag) << "VU" << vuIdx;
	}
}

TEST(VuCachedInterp, MulOnePreservesSignAndFlagsExact)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	const std::vector<VuOp> prog = {
		{nopL, VMULw_U(mask::xyzw, 10, 1, 0)},
		{VFSAND_L(vi::vi1, 0xFFF), VMULw_U(mask::xyz, 11, 2, 0)},
		{VFMAND_L(vi::vi2, vi::vi0), VMULw_U(mask::x | mask::w, 12, 3, 0)},
		{nopL, VMULw_U(mask::xyzw, 0, 1, 0)},
		{VFSAND_L(vi::vi3, 0xFFF), VMULAw_U(mask::xyzw, 4, 0)},
		{VFMAND_L(vi::vi4, vi::vi0), VNOP_U()},
		{nopL, VNOP_U()},
		EBitNopPair(),
		NopPair(),
	};

	const std::array<std::array<u32, 4>, 4> seeds = {{
		{0x80000000u, 0x00000000u, 0x80000001u, 0x00000001u},
		{0x807FFFFFu, 0x007FFFFFu, 0x3F800000u, 0xBF800000u},
		{0x7FFFFFFFu, 0xFFFFFFFFu, 0xC0200000u, 0x80000000u},
		{0x80400000u, 0x7F7FFFFFu, 0x00000000u, 0x80000001u},
	}};

	for (int vuIdx : {1, 0})
	{
		const auto seed = [&] {
			for (u32 r = 1; r <= 4; ++r)
			{
				for (u32 l = 0; l < 4; ++l)
					vuRegs[vuIdx].VF[r].UL[l] = seeds[r - 1][l];
			}
			for (u32 r = 10; r <= 12; ++r)
				vuRegs[vuIdx].VF[r].f = {9.0f, -9.0f, 3.0f, -3.0f};
		};
		AssertExactParity(vuIdx, "mul vf00.w", prog, seed);
		ASSERT_FALSE(HasFailure()) << "VU" << vuIdx;
	}
}

TEST(VuCachedInterp, SingleUseBroadcastAndQIElidePrepareFtExact)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	constexpr u32 kIBit = 0x80000000u;

	const std::vector<VuOp> singleUseProg = {
		{VDIV_L(0, 0, 21, 20), VMULx_U(mask::xyzw, 10, 1, 2)},
		{0x0C000001u, VMADDy_U(mask::xyzw, 11, 3, 4) | kIBit},
		{nopL, VMSUBz_U(mask::xyzw, 12, 5, 6)},
		{nopL, VMULAw_U(mask::xyz, 7, 8)},
		{nopL, VMADDAx_U(mask::xyzw, 1, 9)},
		{VWAITQ_L(), VMSUBAy_U(mask::xyzw, 2, 1)},
		{VDIV_L(1, 0, 21, 20), VMULq_U(mask::xyzw, 13, 3)},
		{nopL, VMULi_U(mask::xyzw, 14, 4)},
		{VWAITQ_L(), VNOP_U()},
		{VFSAND_L(vi::vi1, 0xFFF), VMULq_U(mask::xyzw, 0, 5)},
		{VDIV_L(2, 0, 21, 20), VNOP_U()},
		{VWAITQ_L(), VNOP_U()},
		{VDIV_L(3, 0, 21, 20), VMADDq_U(mask::xyzw, 15, 6)},
		{VWAITQ_L(), VNOP_U()},
		{VFMAND_L(vi::vi2, vi::vi0), VMSUBq_U(mask::xyzw, 16, 7)},
		{nopL, VNOP_U()},
		EBitNopPair(),
		NopPair(),
	};

	const std::vector<VuOp> matrixWithInterleavedI = {
		{0x40490FDBu, VNOP_U() | kIBit},
		{nopL, VMULAx_U(mask::xyzw, 1, 5)},
		{nopL, VMADDAy_U(mask::xyzw, 2, 5)},
		{nopL, VMULi_U(mask::xyzw, 11, 6)},
		{nopL, VMADDAz_U(mask::xyzw, 3, 5)},
		{nopL, VMADDw_U(mask::xyzw, 10, 4, 5)},
		{nopL, VNOP_U()},
		EBitNopPair(),
		NopPair(),
	};

	const std::array<u32, 7> qEdges = {
		0x00000000u, 0x80000000u, 0x00800000u, 0x0C000001u, 0x8C7FFFFFu, 0x3F800001u, 0x7FFFFFFFu,
	};

	for (int vuIdx : {1, 0})
	{
		for (const u32 qEdge : qEdges)
		{
			const auto seedSingle = [&] {
				for (u32 r = 1; r <= 9; ++r)
					vuRegs[vuIdx].VF[r].f = {1.25f * r, -0.5f * r, 3.75f * r, -2.0f * r};
				vuRegs[vuIdx].VF[2].UL[0] = 0x0C000001u;
				vuRegs[vuIdx].VF[4].UL[1] = 0x80000000u;
				vuRegs[vuIdx].VF[6].UL[2] = 0x80000001u;
				vuRegs[vuIdx].VF[8].UL[3] = 0x7FFFFFFFu;
				vuRegs[vuIdx].VF[20].f = {1.0f, 1.0f, 1.0f, 1.0f};
				vuRegs[vuIdx].VF[21].UL[0] = qEdge;
				vuRegs[vuIdx].VF[21].UL[1] = 0x8C7FFFFFu;
				vuRegs[vuIdx].VF[21].UL[2] = 0x3F800001u;
				vuRegs[vuIdx].VF[21].UL[3] = 0x00000000u;
			};
			AssertExactParity(vuIdx, "single-use broadcast/Q/I", singleUseProg, seedSingle);
			ASSERT_FALSE(HasFailure());
		}

		const auto seedMatrix = [&] {
			for (u32 r = 1; r <= 6; ++r)
				vuRegs[vuIdx].VF[r].f = {0.5f * r, -1.25f * r, 2.5f * r, -0.75f * r};
		};
		AssertExactParity(vuIdx, "matrix with interleaved I", matrixWithInterleavedI, seedMatrix);
		ASSERT_FALSE(HasFailure());
	}
}

// With the flag hack on, a block cut short by a VU0 slice keeps the sticky flags of every FMAC: the FSAND past the
// cut reads the sign a SUB set five pairs before it (MGS3: Snake walked through trees and teleported).
TEST(VuCachedInterp, CutBlockKeepsStickyFlagsUnderFlagHack)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	const u32 nopL = VIADD_L(vi::vi0, vi::vi0, vi::vi0);
	const std::vector<VuOp> prog = {
		{VIADDIU_L(vi::vi2, vi::vi0, 40), VNOP_U()},
		{VFSSET_L(0), VNOP_U()},
		{nopL, VSUB_U(mask::w, vf::vf0, vf::vf0, vf::vf1)}, // 1 - 2: sticky sign
		{nopL, VADD_U(mask::x, vf::vf4, vf::vf2, vf::vf3)},
		{nopL, VADD_U(mask::x, vf::vf5, vf::vf2, vf::vf3)},
		{nopL, VADD_U(mask::x, vf::vf6, vf::vf2, vf::vf3)},
		{nopL, VADD_U(mask::x, vf::vf7, vf::vf2, vf::vf3)},
		{VFSAND_L(vi::vi1, 0x80), VNOP_U()},
		{VIADD_L(vi::vi3, vi::vi3, vi::vi1), VNOP_U()},
		{VIADDI_L(vi::vi2, vi::vi2, -1), VNOP_U()},
		{VIBNE_L(vi::vi2, vi::vi0, -10), VNOP_U()},
		NopPair(),
		EBitNopPair(),
		NopPair(),
	};
	const auto seed = [] {
		VU0.VF[1].f = {1.0f, 1.0f, 1.0f, 2.0f};
		VU0.VF[2].f = {1.0f, 1.0f, 1.0f, 1.0f};
		VU0.VF[3].f = {0.5f, 0.5f, 0.5f, 0.5f};
	};
	const bool savedFlagHack = EmuConfig.Speedhacks.vuFlagHack;
	for (u32 slice = 3; slice <= 12; ++slice)
	{
		SCOPED_TRACE(::testing::Message() << "slice " << slice);
		EmuConfig.Speedhacks.vuFlagHack = false;
		const std::vector<SliceSnap> want = RunVu0Slices(prog, seed, slice, false);
		EmuConfig.Speedhacks.vuFlagHack = true;
		const std::vector<SliceSnap> got = RunVu0Slices(prog, seed, slice, true);
		EmuConfig.Speedhacks.vuFlagHack = savedFlagHack;
		ASSERT_EQ(got.size(), want.size());
		ASSERT_FALSE(want.empty());
		EXPECT_EQ(want.back().r.VI[3].US[0] % 0x80u, 0u);
		EXPECT_GT(want.back().r.VI[3].US[0], 0u) << "the stepper sees the sign";
		for (size_t n = 0; n < got.size(); ++n)
		{
			EXPECT_EQ(got[n].r.VI[1].US[0], want[n].r.VI[1].US[0]) << "vi1 after slice " << n;
			EXPECT_EQ(got[n].r.VI[3].US[0], want[n].r.VI[3].US[0]) << "vi3 after slice " << n;
		}
		ASSERT_FALSE(HasFailure());
	}
}

} // namespace recompiler_tests
