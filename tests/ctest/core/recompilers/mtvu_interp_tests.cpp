// SPDX-FileCopyrightText: 2026 ARMSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "harness/RecompilerTestEnvironment.h"
#include "harness/VuEncode.h"
#include "harness/VuSnapshot.h"

#include "Config.h"
#include "Gif_Unit.h"
#include "Hw.h"
#include "MTVU.h"
#include "SaveState.h"
#include "VU.h"
#include "VUmicro.h"
#include "Vif_Dma.h"
#include "VuCachedInterp.h"

#include <cstring>
#include <gtest/gtest.h>
#include <memory>
#include <vector>

namespace recompiler_tests
{
namespace
{

using namespace vu;

static_assert(offsetof(VURegs, VI) - offsetof(VURegs, VF) == 32u * 16u,
	"VU0 0x4000 window assumes VI[0] immediately follows VF[31]");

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

class MtvuVuSaveState final : public SaveStateBase
{
public:
	MtvuVuSaveState(VmStateBuffer& buf, bool saving)
		: SaveStateBase(buf)
		, m_saving(saving)
	{
	}

	bool FreezeVuAndMtvu() { return vuMicroFreeze() && mtvuFreeze(); }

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

std::vector<u8> EncodeVuProgram(const std::vector<VuOp>& ops)
{
	std::vector<u8> bytes(ops.size() * 8u, 0);
	for (size_t i = 0; i < ops.size(); ++i)
	{
		std::memcpy(bytes.data() + i * 8u + 0, &ops[i].lower, 4);
		std::memcpy(bytes.data() + i * 8u + 4, &ops[i].upper, 4);
	}
	return bytes;
}

void WritePackedAdTag(u8* dst, u32 nloop, bool eop)
{
	const u32 w[4] = {
		(nloop & 0x7FFFu) | (eop ? (1u << 15) : 0u),
		(0u << 26) | (1u << 28), // FLG = PACKED, NREG = 1
		0x0000000Eu,             // REGS[0] = A+D
		0u,
	};
	std::memcpy(dst, w, sizeof(w));
}

void WritePackedAdNopQword(u8* dst, u32 tagVal0, u32 tagVal1)
{
	// Register 0x7F is ignored by Gif_HandlerAD_MTVU without warnings.
	const u32 w[4] = {tagVal0, tagVal1, 0x0000007Fu, 0u};
	std::memcpy(dst, w, sizeof(w));
}

class MtvuInterpTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		ASSERT_TRUE(RecompilerTestEnvironment::IsReady());

		m_savedConfig = EmuConfig;
		m_savedCpuVu0 = CpuVU0;
		m_savedCpuVu1 = CpuVU1;
		m_savedSink = gif_test_hooks::g_path1_sink;
		m_savedIntcStat = psHu32(INTC_STAT);
		m_savedIntcMask = psHu32(INTC_MASK);
		m_savedVgw = vif1Regs.stat.VGW;
		m_savedMaskRow = vif1.MaskRow;
		m_savedMaskCol = vif1.MaskCol;
		m_savedCached = VuCachedInterp::IsEnabled();

		if (!vu1Thread.IsOpen())
			vu1Thread.Open();
		vu1Thread.WaitVU();
		vu1Thread.Reset();
		gifUnit.Reset();

		gif_test_hooks::g_path1_sink = nullptr;
		psHu32(INTC_MASK) = 0;
		psHu32(INTC_STAT) = 0;

		EmuConfig.Cpu.Recompiler.EnableVU0 = false;
		EmuConfig.Cpu.Recompiler.EnableVU1 = false;
		EmuConfig.Speedhacks.vuThread = true;
		EmuConfig.Speedhacks.vu1Instant = true;
		EmuConfig.Gamefixes.XgKickHack = false;
		CpuVU0 = &CpuIntVU0;
		CpuVU1 = &CpuIntVU1;

		VuSnapshot::ZeroGlobals(0);
		VuSnapshot::ZeroGlobals(1);
		std::memset(VU0.Micro, 0, VU0_PROGSIZE);
		std::memset(VU0.Mem, 0, VU0_MEMSIZE);
		std::memset(VU1.Micro, 0, VU1_PROGSIZE);
		std::memset(VU1.Mem, 0, VU1_MEMSIZE);
		VU0.q.F = VU0.VI[REG_Q].F = 1.0f;
		VU1.q.F = VU1.VI[REG_Q].F = 1.0f;
		CpuIntVU0.Reset();
		CpuIntVU1.Reset();
	}

	void TearDown() override
	{
		if (vu1Thread.IsOpen())
		{
			vu1Thread.WaitVU();
			vu1Thread.Get_MTVUChanges();
			vu1Thread.Reset();
		}
		gifUnit.Reset();

		VuCachedInterp::SetEnabled(m_savedCached);
		gif_test_hooks::g_path1_sink = m_savedSink;
		psHu32(INTC_STAT) = m_savedIntcStat;
		psHu32(INTC_MASK) = m_savedIntcMask;
		vif1Regs.stat.VGW = m_savedVgw;
		vif1.MaskRow = m_savedMaskRow;
		vif1.MaskCol = m_savedMaskCol;
		CpuVU0 = m_savedCpuVu0;
		CpuVU1 = m_savedCpuVu1;
		EmuConfig = m_savedConfig;
		CpuIntVU0.Reset();
		CpuIntVU1.Reset();
	}

	Pcsx2Config m_savedConfig;
	BaseVUmicroCPU* m_savedCpuVu0 = nullptr;
	BaseVUmicroCPU* m_savedCpuVu1 = nullptr;
	std::vector<u8>* m_savedSink = nullptr;
	u32 m_savedIntcStat = 0;
	u32 m_savedIntcMask = 0;
	bool m_savedVgw = false;
	u128 m_savedMaskRow{};
	u128 m_savedMaskCol{};
	bool m_savedCached = true;
};

TEST_F(MtvuInterpTest, IdenticalUploadsAreComparedInWorkerOrder)
{
	const u32 a = 0x12345678;
	const u32 b = 0x12345679;
	const u64 initial = VuCachedInterp::GetStats(1).invalidations;
	for (const u32 word : {a, a, b, b, a})
		vu1Thread.WriteMicroMem(60, &word, sizeof(word));
	vu1Thread.WaitVU();
	u32 actual;
	std::memcpy(&actual, VU1.Micro + 60, sizeof(actual));
	EXPECT_EQ(actual, a);
	EXPECT_EQ(VuCachedInterp::GetStats(1).invalidations, initial + 3);
}

TEST_F(MtvuInterpTest, BasicExecuteAndEBitPropagatesViaMtvu)
{
	ASSERT_TRUE(vu1Thread.IsOpen());
	ASSERT_TRUE(THREAD_VU1);

	const std::vector<u8> prog = EncodeVuProgram({
		{VLQ_L(mask::xyzw, vf::vf1, vi::vi0, 0), VNOP_U()},
		{VLQ_L(mask::xyzw, vf::vf2, vi::vi0, 1), VNOP_U()},
		{VIADD_L(vi::vi0, vi::vi0, vi::vi0), VADD_U(mask::xyzw, vf::vf3, vf::vf1, vf::vf2)},
		{VSQ_L(mask::xyzw, vf::vf3, vi::vi0, 2), VNOP_U()},
		EBit(NopPair()),
		NopPair(),
	});

	for (bool useCached : {true, false})
	{
		ScopedCachedEnable cachedScope(useCached);
		CpuIntVU1.Reset();

		const float inputs[8] = {
			useCached ? 1.5f : 10.5f, 2.25f, -3.0f, 4.0f,
			0.5f, 1.75f, 8.0f, -2.5f,
		};
		const float zeros[4] = {0.0f, 0.0f, 0.0f, 0.0f};

		// The program end clears this, in ExecuteVU() if the VU1 thread is done by then, or in Get_MTVUChanges().
		VU0.VI[REG_VPU_STAT].UL = 0x100u;
		vu1Thread.mtvuInterrupts.store(0, std::memory_order_relaxed);
		const u32 ends = vu1Thread.m_ato_ends.load();

		vu1Thread.WriteMicroMem(0, prog.data(), static_cast<u32>(prog.size()));
		vu1Thread.WriteDataMem(0, inputs, sizeof(inputs));
		vu1Thread.WriteDataMem(32, zeros, sizeof(zeros));
		vu1Thread.ExecuteVU(0, 0, 0, 0);
		vu1Thread.WaitVU();

		float out[4] = {};
		std::memcpy(out, VU1.Mem + 32, sizeof(out));
		EXPECT_FLOAT_EQ(out[0], inputs[0] + inputs[4]) << "useCached=" << useCached;
		EXPECT_FLOAT_EQ(out[1], inputs[1] + inputs[5]) << "useCached=" << useCached;
		EXPECT_FLOAT_EQ(out[2], inputs[2] + inputs[6]) << "useCached=" << useCached;
		EXPECT_FLOAT_EQ(out[3], inputs[3] + inputs[7]) << "useCached=" << useCached;

		EXPECT_EQ(vu1Thread.m_ato_ends.load() - ends, 1u) << "useCached=" << useCached;
		vu1Thread.Get_MTVUChanges();
		EXPECT_EQ(vu1Thread.mtvuInterrupts.load(), 0u) << "useCached=" << useCached;
		EXPECT_EQ(VU0.VI[REG_VPU_STAT].UL & 0xFF00u, 0u) << "useCached=" << useCached;
	}
}

TEST_F(MtvuInterpTest, WrappingXgKickPacketCompletesWithoutAssert)
{
	ASSERT_TRUE(THREAD_VU1);

	// Multi-tag packet starting at 0x3FD0 (3 qwords below 0x4000) and wrapping to 0x0000:
	//   Tag 1 at 0x3FD0: PACKED NLOOP=3, EOP=0 (64 bytes: 0x3FD0, 0x3FE0, 0x3FF0, 0x0000)
	//   Tag 2 at 0x0010: PACKED NLOOP=2, EOP=1 (48 bytes: 0x0010, 0x0020, 0x0030)
	constexpr u32 kStartAddr = 0x3FD0u;
	constexpr u32 kHeadBytes = 0x4000u - kStartAddr; // 48 bytes
	constexpr u32 kTailBytes = 64u;                  // 4 qwords at 0x0000..0x003F
	constexpr u32 kTotalBytes = kHeadBytes + kTailBytes;

	std::vector<u8> expected(kTotalBytes, 0);
	WritePackedAdTag(expected.data() + 0, 3, /*eop=*/false);
	WritePackedAdNopQword(expected.data() + 16, 0x11110001u, 0xAAAA0001u);
	WritePackedAdNopQword(expected.data() + 32, 0x11110002u, 0xAAAA0002u);
	WritePackedAdNopQword(expected.data() + 48, 0x11110003u, 0xAAAA0003u);
	WritePackedAdTag(expected.data() + 64, 2, /*eop=*/true);
	WritePackedAdNopQword(expected.data() + 80, 0x22220001u, 0xBBBB0001u);
	WritePackedAdNopQword(expected.data() + 96, 0x22220002u, 0xBBBB0002u);

	const std::vector<u8> prog = EncodeVuProgram({
		{VIADDIU_L(vi::vi5, vi::vi0, kStartAddr / 16u), VNOP_U()},
		{VXGKICK_L(vi::vi5), VNOP_U()},
		NopPair(),
		NopPair(),
		EBit(NopPair()),
		NopPair(),
	});

	for (bool useCached : {true, false})
	{
		ScopedCachedEnable cachedScope(useCached);
		gifUnit.Reset();
		CpuIntVU1.Reset();

		// Sentinel EE-owned state that MTVU must never touch.
		constexpr u32 kStatSentinel = 0xCAFE0000u;
		VU0.VI[REG_VPU_STAT].UL = kStatSentinel;
		vif1Regs.stat.VGW = true;

		vu1Thread.WriteMicroMem(0, prog.data(), static_cast<u32>(prog.size()));
		vu1Thread.WriteDataMem(kStartAddr, expected.data(), kHeadBytes);
		vu1Thread.WriteDataMem(0, expected.data() + kHeadBytes, kTailBytes);
		vu1Thread.ExecuteVU(0, 0, 0, 0);
		vu1Thread.WaitVU();

		EXPECT_EQ(VU0.VI[REG_VPU_STAT].UL, kStatSentinel) << "MTVU mutated VPU_STAT (useCached=" << useCached << ")";
		EXPECT_TRUE(vif1Regs.stat.VGW) << "MTVU mutated vif1Regs.stat.VGW (useCached=" << useCached << ")";

		Gif_Path& path1 = gifUnit.gifPath[GIF_PATH_1];
		ASSERT_GE(path1.GetPendingGSPackets(), 1u) << "useCached=" << useCached;
		const GS_Packet pack = path1.GetGSPacketMTVU();
		path1.PopGSPacketMTVU();

		ASSERT_EQ(pack.size, kTotalBytes) << "useCached=" << useCached;
		std::vector<u8> actual(path1.buffer + pack.offset, path1.buffer + pack.offset + pack.size);
		EXPECT_EQ(actual, expected) << "useCached=" << useCached;

		vu1Thread.Get_MTVUChanges();
	}
}

// With MTVU a kicked packet leaves after the pair that follows XGKICK, so a store in that pair is part of it.
TEST_F(MtvuInterpTest, XgKickSendsTheStoreOfTheNextPair)
{
	ASSERT_TRUE(THREAD_VU1);

	constexpr u32 kOld = 0x11110000u;
	constexpr u32 kNew = 0x33330000u;
	// Two packets of one tag and one quadword, at vi5 and vi6. vf1 is the quadword a case stores into one of them.
	const VuOp kick1 = {VXGKICK_L(vi::vi5), VNOP_U()};
	const VuOp kick2 = {VXGKICK_L(vi::vi6), VNOP_U()};
	const VuOp store1 = {VSQ_L(mask::xyzw, vf::vf1, vi::vi5, 1), VNOP_U()};
	const VuOp store2 = {VSQ_L(mask::xyzw, vf::vf1, vi::vi6, 1), VNOP_U()};

	struct Case
	{
		const char* name;
		std::vector<VuOp> body;
		std::vector<u32> sent; // the data quadword of each packet
		u32 fbrst = 0;
		bool hack = false;
	};
	const std::vector<Case> cases = {
		{"next pair", {kick1, store1, NopPair(), EBit(NopPair()), NopPair()}, {kNew}},
		{"one pair later", {kick1, NopPair(), store1, EBit(NopPair()), NopPair()}, {kOld}},
		{"second kick sends the first", {kick1, kick2, store1, EBit(NopPair()), NopPair()}, {kOld, kOld}},
		{"second kick waits too", {kick1, kick2, store2, EBit(NopPair()), NopPair()}, {kOld, kNew}},
		{"last pair of a block", {{VB_L(2), VNOP_U()}, kick1, NopPair(), store1, EBit(NopPair()), NopPair()}, {kNew}},
		{"under the E bit", {EBit(kick1), store1}, {kNew}},
		{"last pair of the program", {EBit(NopPair()), kick1, store1}, {kOld}},
		{"T stop on the kick", {TBit(kick1), store1, EBit(NopPair()), NopPair()}, {kOld}, 0x800u},
		{"D stop on the kick", {DBit(kick1), store1, EBit(NopPair()), NopPair()}, {kOld}, 0x400u},
		{"T stop on the store", {kick1, TBit(store1), EBit(NopPair()), NopPair()}, {kNew}, 0x800u},
		{"T bit further on", {kick1, store1, NopPair(), TBit(NopPair()), EBit(NopPair()), NopPair()}, {kNew}, 0x800u},
		{"XGKICK hack", {kick1, store1, NopPair(), NopPair(), EBit(NopPair()), NopPair()}, {kNew}, 0, true},
	};

	for (const Case& c : cases)
	{
		std::vector<VuOp> ops = {
			{VIADDIU_L(vi::vi5, vi::vi0, 0x10), VNOP_U()},
			{VIADDIU_L(vi::vi6, vi::vi0, 0x20), VNOP_U()},
			{VLQ_L(mask::xyzw, vf::vf1, vi::vi0, 0), VNOP_U()},
			NopPair(), NopPair(), NopPair(), NopPair(),
		};
		ops.insert(ops.end(), c.body.begin(), c.body.end());
		const std::vector<u8> prog = EncodeVuProgram(ops);

		for (const char* engine : {"microVU", "tape", "stepper"})
		{
			SCOPED_TRACE(std::string(c.name) + ", " + engine);
			const bool jit = engine[0] == 'm';
			if (jit && c.fbrst)
				continue; // it has no D stop, and a T stop near a kick loses the packet
			ScopedCachedEnable cachedScope(engine[0] == 't');
			EmuConfig.Gamefixes.XgKickHack = c.hack;
			EmuConfig.Cpu.Recompiler.EnableVU1 = jit;
			CpuVU1 = jit ? static_cast<BaseVUmicroCPU*>(&CpuMicroVU1) : &CpuIntVU1;
			gifUnit.Reset();
			CpuVU1->Reset();

			u8 stored[16];
			WritePackedAdNopQword(stored, kNew, 0);
			u8 packet[32];
			WritePackedAdTag(packet, 1, /*eop=*/true);
			WritePackedAdNopQword(packet + 16, kOld, 0);

			vu1Thread.WriteMicroMem(0, prog.data(), static_cast<u32>(prog.size()));
			vu1Thread.WriteDataMem(0, stored, sizeof(stored));
			vu1Thread.WriteDataMem(0x100, packet, sizeof(packet));
			vu1Thread.WriteDataMem(0x200, packet, sizeof(packet));
			vu1Thread.ExecuteVU(0, 0, 0, c.fbrst);
			vu1Thread.WaitVU();

			Gif_Path& path1 = gifUnit.gifPath[GIF_PATH_1];
			ASSERT_GE(path1.GetPendingGSPackets(), 1u);
			const GS_Packet pack = path1.GetGSPacketMTVU();
			path1.PopGSPacketMTVU();
			std::vector<u32> sent;
			for (u32 at = 16; at < static_cast<u32>(pack.size); at += sizeof(packet))
			{
				sent.emplace_back();
				std::memcpy(&sent.back(), path1.buffer + pack.offset + at, sizeof(u32));
			}
			EXPECT_EQ(sent, c.sent);
			vu1Thread.Get_MTVUChanges();
		}
	}
}

TEST_F(MtvuInterpTest, TBitAndDBitPropagateViaMtvuInterrupts)
{
	ASSERT_TRUE(THREAD_VU1);

	struct Case
	{
		const char* name;
		u32 stopBit;
		u32 fbrstMask;
	};
	const Case cases[] = {
		{"TBit", bits::T, 0x800u},
		{"DBit", bits::D, 0x400u},
	};

	for (const Case& c : cases)
	{
		const std::vector<u8> prog = EncodeVuProgram({
			{VLQ_L(mask::xyzw, vf::vf1, vi::vi0, 0), VNOP_U()},
			WithBits({VSQ_L(mask::xyzw, vf::vf1, vi::vi0, 2), VNOP_U()}, c.stopBit),
			{VSQ_L(mask::xyzw, vf::vf1, vi::vi0, 3), VNOP_U()}, // must not run after stop
			EBit(NopPair()),
			NopPair(),
		});

		for (bool useCached : {true, false})
		{
			ScopedCachedEnable cachedScope(useCached);
			CpuIntVU1.Reset();

			const u32 marker[4] = {0x12345678u, 0x9ABCDEF0u, 0xCAFEBABEu, 0x0BADF00Du};
			const u32 zeros[8] = {};

			vu1Thread.ReadVU1Ends(); // of the programs before
			VU0.VI[REG_VPU_STAT].UL = 0x100u;
			VU0.VI[REG_FBRST].UL = 0;
			psHu32(INTC_STAT) = 0;
			vu1Thread.mtvuInterrupts.store(0, std::memory_order_relaxed);

			vu1Thread.WriteMicroMem(0, prog.data(), static_cast<u32>(prog.size()));
			vu1Thread.WriteDataMem(0, marker, sizeof(marker));
			vu1Thread.WriteDataMem(32, zeros, sizeof(zeros));
			vu1Thread.ExecuteVU(0, 0, 0, c.fbrstMask);
			vu1Thread.WaitVU();

			// ExecuteVU() applies the stop itself if the VU1 thread is done by then. Otherwise VPU_STAT and INTC_STAT
			// must be as they were: the VU1 thread leaves them alone.
			if (vu1Thread.mtvuInterrupts.load(std::memory_order_acquire) & VU_Thread::InterruptFlagVUTBit)
			{
				EXPECT_EQ(VU0.VI[REG_VPU_STAT].UL, 0x100u) << c.name << " useCached=" << useCached;
				EXPECT_EQ(psHu32(INTC_STAT) & (1u << INTC_VU1), 0u) << c.name << " useCached=" << useCached;
			}

			u32 q2[4] = {}, q3[4] = {};
			std::memcpy(q2, VU1.Mem + 32, sizeof(q2));
			std::memcpy(q3, VU1.Mem + 48, sizeof(q3));
			EXPECT_EQ(q2[0], marker[0]) << c.name << " stop pair store missing";
			EXPECT_EQ(q3[0], 0u) << c.name << " instruction after stop bit executed";

			// Now apply pending MTVU changes on the EE thread.
			vu1Thread.Get_MTVUChanges();
			EXPECT_EQ(VU0.VI[REG_VPU_STAT].UL & 0xFF00u, 0x0400u) << c.name << " useCached=" << useCached;
			EXPECT_NE(psHu32(INTC_STAT) & (1u << INTC_VU1), 0u) << c.name << " useCached=" << useCached;
		}
	}
}

TEST_F(MtvuInterpTest, Vu0ReadingVu1WindowSynchronizesWithMtvu)
{
	ASSERT_TRUE(THREAD_VU1);

	// Long VU1 loop (~4000 iterations) that writes final values to VF[1] and VI[1]
	// only after the loop exits, maximizing the race window if VU0 does not WaitVU().
	const std::vector<u8> vu1Prog = EncodeVuProgram({
		{VLQ_L(mask::xyzw, vf::vf2, vi::vi0, 0), VNOP_U()},
		{VIADDIU_L(vi::vi3, vi::vi0, 4000), VNOP_U()},
		{VIADDI_L(vi::vi3, vi::vi3, -1), VNOP_U()},
		{VIBNE_L(vi::vi3, vi::vi0, -2), VNOP_U()},
		NopPair(),
		{VMOVE_L(mask::xyzw, vf::vf1, vf::vf2), VNOP_U()},
		{VILW_L(mask::x, vi::vi1, vi::vi0, 1), VNOP_U()},
		EBit(NopPair()),
		NopPair(),
	});

	// VU0 reads VU1.VF[1] at 0x4010 and VU1.VI[1] at 0x4210 via the 0x4000 window.
	const std::vector<u8> vu0Prog = EncodeVuProgram({
		{VIADDIU_L(vi::vi1, vi::vi0, 0x400), VNOP_U()},
		{VLQ_L(mask::xyzw, vf::vf2, vi::vi1, 1), VNOP_U()},
		{VILW_L(mask::x, vi::vi2, vi::vi1, 33), VNOP_U()},
		{VSQ_L(mask::xyzw, vf::vf2, vi::vi0, 0), VNOP_U()},
		{VISW_L(mask::x, vi::vi2, vi::vi0, 1), VNOP_U()},
		EBit(NopPair()),
		NopPair(),
	});

	std::memcpy(VU0.Micro, vu0Prog.data(), vu0Prog.size());
	vu1Thread.WriteMicroMem(0, vu1Prog.data(), static_cast<u32>(vu1Prog.size()));
	vu1Thread.WaitVU();

	for (int iter = 0; iter < 20; ++iter)
	{
		const bool useCached = (iter < 10);
		ScopedCachedEnable cachedScope(useCached);

		// Seed stale values before kicking VU1 (VU1 is idle here).
		VU1.VF[1].UL[0] = 0xDEADBEEFu;
		VU1.VF[1].UL[1] = 0xDEADBEEFu;
		VU1.VF[1].UL[2] = 0xDEADBEEFu;
		VU1.VF[1].UL[3] = 0xDEADBEEFu;
		VU1.VI[1].UL = 0x0BADu;

		const u32 expectedVf[4] = {
			0x3F800000u + static_cast<u32>(iter),
			0x40000000u + static_cast<u32>(iter),
			0x40400000u + static_cast<u32>(iter),
			0x40800000u + static_cast<u32>(iter),
		};
		const u32 expectedVi[4] = {static_cast<u32>(0x1200u + iter), 0u, 0u, 0u};

		vu1Thread.WriteDataMem(0, expectedVf, sizeof(expectedVf));
		vu1Thread.WriteDataMem(16, expectedVi, sizeof(expectedVi));
		vu1Thread.ExecuteVU(0, 0, 0, 0);

		// Immediately run VU0 on EE thread without calling WaitVU() first.
		std::memset(VU0.Mem, 0, 64);
		VU0.VI[REG_TPC].UL = 0;
		VU0.start_pc = 0;
		VU0.VI[REG_VPU_STAT].UL = 0x1u;
		CpuIntVU0.Execute(1000);

		u32 observedVf[4] = {};
		u32 observedVi = 0;
		std::memcpy(observedVf, VU0.Mem + 0, sizeof(observedVf));
		std::memcpy(&observedVi, VU0.Mem + 16, sizeof(observedVi));

		ASSERT_EQ(observedVf[0], expectedVf[0]) << "iter=" << iter << " useCached=" << useCached;
		ASSERT_EQ(observedVf[1], expectedVf[1]) << "iter=" << iter << " useCached=" << useCached;
		ASSERT_EQ(observedVf[2], expectedVf[2]) << "iter=" << iter << " useCached=" << useCached;
		ASSERT_EQ(observedVf[3], expectedVf[3]) << "iter=" << iter << " useCached=" << useCached;
		ASSERT_EQ(observedVi & 0xFFFFu, expectedVi[0] & 0xFFFFu) << "iter=" << iter << " useCached=" << useCached;

		vu1Thread.WaitVU();
		vu1Thread.Get_MTVUChanges();
	}
}

TEST_F(MtvuInterpTest, MtvuSavestateRoundTripWithVu1Interp)
{
	ASSERT_TRUE(THREAD_VU1);

	const std::vector<u8> prog = EncodeVuProgram({
		{VLQ_L(mask::xyzw, vf::vf5, vi::vi0, 0), VNOP_U()},
		{VIADDIU_L(vi::vi3, vi::vi0, 0x05A5u), VNOP_U()},
		{VSQ_L(mask::xyzw, vf::vf5, vi::vi0, 1), VNOP_U()},
		EBit(NopPair()),
		NopPair(),
	});
	const float seed[4] = {3.25f, -7.5f, 11.0f, 0.125f};

	for (int i = 0; i < 4; ++i)
	{
		vif1.MaskRow._u32[i] = 0x33330000u + i;
		vif1.MaskCol._u32[i] = 0x44440000u + i;
	}
	vu1Thread.WriteRow(vif1);
	vu1Thread.WriteCol(vif1);
	vu1Thread.WriteMicroMem(0, prog.data(), static_cast<u32>(prog.size()));
	vu1Thread.WriteDataMem(0, seed, sizeof(seed));
	vu1Thread.ExecuteVU(0, 0, 0, 0);
	vu1Thread.WaitVU();
	vu1Thread.Get_MTVUChanges();

	SaveStateBase::VmStateBuffer buf;
	{
		MtvuVuSaveState saver(buf, true);
		ASSERT_TRUE(saver.FreezeVuAndMtvu());
	}
	std::vector<u8> savedMicro(VU1.Micro, VU1.Micro + VU1_PROGSIZE);
	std::vector<u8> savedMem(VU1.Mem, VU1.Mem + VU1_MEMSIZE);

	// Clobber live VU1 + MTVU state and reset cached interpreter.
	VU1.VF[5].UL[0] = 0;
	VU1.VI[3].UL = 0;
	std::memset(VU1.Micro, 0xCC, VU1_PROGSIZE);
	std::memset(VU1.Mem, 0xDD, VU1_MEMSIZE);
	std::memset(&vu1Thread.vif.MaskRow, 0, sizeof(u128));
	std::memset(&vu1Thread.vif.MaskCol, 0, sizeof(u128));
	CpuIntVU1.Reset();

	// Load savestate (vuMicroFreeze + mtvuFreeze followed by memory entries).
	{
		MtvuVuSaveState loader(buf, false);
		ASSERT_TRUE(loader.FreezeVuAndMtvu());
	}
	std::memcpy(VU1.Micro, savedMicro.data(), VU1_PROGSIZE);
	std::memcpy(VU1.Mem, savedMem.data(), VU1_MEMSIZE);

	EXPECT_TRUE(vu1Thread.IsDone());
	EXPECT_FLOAT_EQ(VU1.VF[5].f.x, seed[0]);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.y, seed[1]);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.z, seed[2]);
	EXPECT_FLOAT_EQ(VU1.VF[5].f.w, seed[3]);
	EXPECT_EQ(VU1.VI[3].UL & 0xFFFFu, 0x05A5u);
	EXPECT_EQ(std::memcmp(&vu1Thread.vif.MaskRow, &vif1.MaskRow, sizeof(u128)), 0);
	EXPECT_EQ(std::memcmp(&vu1Thread.vif.MaskCol, &vif1.MaskCol, sizeof(u128)), 0);

	// Re-execute on MTVU after load to confirm the thread and cache remain healthy.
	const float seed2[4] = {-1.0f, 2.0f, -3.0f, 4.0f};
	vu1Thread.WriteDataMem(0, seed2, sizeof(seed2));
	vu1Thread.ExecuteVU(0, 0, 0, 0);
	vu1Thread.WaitVU();
	vu1Thread.Get_MTVUChanges();

	float out[4] = {};
	std::memcpy(out, VU1.Mem + 16, sizeof(out));
	EXPECT_FLOAT_EQ(out[0], seed2[0]);
	EXPECT_FLOAT_EQ(out[1], seed2[1]);
	EXPECT_FLOAT_EQ(out[2], seed2[2]);
	EXPECT_FLOAT_EQ(out[3], seed2[3]);
}

} // namespace
} // namespace recompiler_tests
