// SPDX-FileCopyrightText: 2026 ARMSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// Bit-for-bit conformance tests for the VU0/VU1 interpreter FMAC, ALU,
// conversion, load/store, and flag-packing operations against the scalar
// EeFpuModel / VUflags reference under both ChopZero+FZ and IEEE Round-Nearest
// (ScopedFpEnv) host FPCR environments.

#include "harness/RecompilerTestEnvironment.h"
#include "harness/VuEncode.h"

#include "Config.h"
#include "EeFpuModel.h"
#include "VU.h"
#include "VUflags.h"
#include "VUmicro.h"
#include "VUops.h"
#include "common/FPControl.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <random>
#include <vector>

#include "autocases_vuflow.h"
#include "autocases_vusat.h"

namespace recompiler_tests {

using namespace vu;

namespace {

constexpr u32 kFs = 1;
constexpr u32 kFt = 2;
constexpr u32 kFd = 4;
constexpr u32 kPoison = 0xDEADBEEFu;

// Scalar reference implementations mirroring VUops.cpp / VUflags.cpp.
u32 RefFpMax(u32 a, u32 b)
{
	return (static_cast<s32>(a) < 0 && static_cast<s32>(b) < 0) ? std::min<s32>(a, b) : std::max<s32>(a, b);
}

u32 RefFpMin(u32 a, u32 b)
{
	return (static_cast<s32>(a) < 0 && static_cast<s32>(b) < 0) ? std::max<s32>(a, b) : std::min<s32>(a, b);
}

template <u32 Offset>
__noinline u32 RefFloatToInt(u32 uvalue)
{
	const volatile u32 v = uvalue;
	float fvalue = std::bit_cast<float>(static_cast<u32>(v));
	if constexpr (Offset != 0)
		fvalue *= std::bit_cast<float>(0x3f800000u + (Offset << 23));
	const u32 bits = std::bit_cast<u32>(fvalue);
	if ((bits & 0x7f800000u) >= 0x4f000000u)
		return (bits & 0x80000000u) ? 0x80000000u : 0x7fffffffu;
	return static_cast<u32>(static_cast<s32>(fvalue));
}

template <u32 Offset>
__noinline u32 RefIntToFloat(u32 uvalue)
{
	const volatile u32 v = uvalue;
	float fvalue = static_cast<float>(static_cast<s32>(static_cast<u32>(v)));
	if constexpr (Offset != 0)
		fvalue *= std::bit_cast<float>(0x3f800000u - (Offset << 23));
	return std::bit_cast<u32>(fvalue);
}

u32 RefClip(u32 prev_clip, const u32 fs[4], u32 ft_w)
{
	s32 value = static_cast<s32>(ft_w);
	value = (value & 0x7f800000) ? (value & 0x7fffffff) : 0x007fffff;
	u32 clip = prev_clip << 6;
	if (static_cast<s32>(fs[0] ^ 0x00000000u) > value) clip |= 0x01u;
	if (static_cast<s32>(fs[0] ^ 0x80000000u) > value) clip |= 0x02u;
	if (static_cast<s32>(fs[1] ^ 0x00000000u) > value) clip |= 0x04u;
	if (static_cast<s32>(fs[1] ^ 0x80000000u) > value) clip |= 0x08u;
	if (static_cast<s32>(fs[2] ^ 0x00000000u) > value) clip |= 0x10u;
	if (static_cast<s32>(fs[2] ^ 0x80000000u) > value) clip |= 0x20u;
	return clip & 0xFFFFFFu;
}

u32 RefProductSticky(const EeFpuModel::Result& s)
{
	const u32 sign = (s.bits >> 30) & 0x2u;
	if (s.overflow)
		return sign | 0x8u;
	if (s.underflow)
		return sign | 0x5u;
	return sign | ((s.bits & 0x7FFFFFFFu) == 0 ? 0x1u : 0u);
}

struct RefMacOut
{
	u32 dst[4];
	u32 macflag;
	u32 statusflag;
};

void ResetVuRegs(VURegs& vu, u32 init_mac, u32 init_stat)
{
	u8* live_mem = vu.Mem;
	u8* live_micro = vu.Micro;
	const uint live_idx = vu.idx;
	std::memset(&vu, 0, sizeof(VURegs));
	vu.Mem = live_mem;
	vu.Micro = live_micro;
	vu.idx = live_idx;
	vu.VF[0].i = {0u, 0u, 0u, 0x3F800000u};
	vu.macflag = init_mac;
	vu.statusflag = init_stat;
}

void ExecUpper(VURegs& vu, u32 word)
{
	vu.code = word;
	if (&vu == &VU0)
		VU0_UPPER_OPCODE[word & 0x3Fu]();
	else
		VU1_UPPER_OPCODE[word & 0x3Fu]();
}

void ExecLower(VURegs& vu, u32 word)
{
	vu.code = word;
	if (&vu == &VU0)
		VU0_LOWER_OPCODE[word >> 25]();
	else
		VU1_LOWER_OPCODE[word >> 25]();
}

enum class FmacOp
{
	Add,
	Sub,
	Mul,
	Madd,
	Msub,
	OpMula,
	OpMsub,
};

RefMacOut ComputeRefFmac(FmacOp op, const u32 acc[4], const u32 fs[4], const u32 ft[4],
	const u32 init_dst[4], u32 xyzw, u32 init_mac, u32 init_stat, u32 i_reg)
{
	VURegs ref_vu{};
	ref_vu.macflag = init_mac;
	ref_vu.statusflag = init_stat;

	u32 a_in[4], b_in[4];
	if (op == FmacOp::OpMula || op == FmacOp::OpMsub)
	{
		a_in[0] = fs[1]; a_in[1] = fs[2]; a_in[2] = fs[0]; a_in[3] = fs[3];
		b_in[0] = ft[2]; b_in[1] = ft[0]; b_in[2] = ft[1]; b_in[3] = i_reg;
	}
	else
	{
		for (int i = 0; i < 4; ++i)
		{
			a_in[i] = fs[i];
			b_in[i] = ft[i];
		}
	}

	RefMacOut out{};
	for (int i = 0; i < 4; ++i)
		out.dst[i] = init_dst[i];

	u32 sticky = 0;
	auto update_lane = [&](int lane, u32 bits, bool ov, bool uf) -> u32 {
		switch (lane)
		{
			case 0: return VU_MACx_UPDATE(&ref_vu, bits, ov, uf);
			case 1: return VU_MACy_UPDATE(&ref_vu, bits, ov, uf);
			case 2: return VU_MACz_UPDATE(&ref_vu, bits, ov, uf);
			default: return VU_MACw_UPDATE(&ref_vu, bits, ov, uf);
		}
	};
	auto clear_lane = [&](int lane) {
		switch (lane)
		{
			case 0: VU_MACx_CLEAR(&ref_vu); break;
			case 1: VU_MACy_CLEAR(&ref_vu); break;
			case 2: VU_MACz_CLEAR(&ref_vu); break;
			default: VU_MACw_CLEAR(&ref_vu); break;
		}
	};

	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
		{
			clear_lane(lane);
			continue;
		}

		EeFpuModel::Result r{};
		u32 mul_sticky = 0;
		switch (op)
		{
			case FmacOp::Add:
				r = EeFpuModel::AddSub(a_in[lane], b_in[lane], false);
				break;
			case FmacOp::Sub:
				r = EeFpuModel::AddSub(a_in[lane], b_in[lane], true);
				break;
			case FmacOp::Mul:
			case FmacOp::OpMula:
				r = EeFpuModel::Mul(a_in[lane], b_in[lane]);
				break;
			case FmacOp::Madd:
			{
				const EeFpuModel::Accumulate a = EeFpuModel::MulAccumulate(acc[lane], a_in[lane], b_in[lane], false);
				r = a.result;
				mul_sticky = RefProductSticky(a.product);
				break;
			}
			case FmacOp::Msub:
			case FmacOp::OpMsub:
			{
				const EeFpuModel::Accumulate a = EeFpuModel::MulAccumulate(acc[lane], a_in[lane], b_in[lane], true);
				r = a.result;
				mul_sticky = RefProductSticky(a.product);
				break;
			}
		}
		out.dst[lane] = update_lane(lane, r.bits, r.overflow, r.underflow);
		sticky |= mul_sticky;
	}
	VU_STAT_UPDATE(&ref_vu, sticky);
	out.macflag = ref_vu.macflag;
	out.statusflag = ref_vu.statusflag;
	return out;
}

void VerifyFmacOp(VURegs& vu, FmacOp op, u32 encoded_word, bool dst_is_acc, u32 fd_reg,
	const u32 acc[4], const u32 fs[4], const u32 ft[4], u32 xyzw,
	u32 init_mac, u32 init_stat, const char* label, u32 bc_override = 0, bool use_bc = false)
{
	const u32 init_dst[4] = {kPoison, kPoison ^ 1u, kPoison ^ 2u, kPoison ^ 3u};
	u32 ft_eff[4];
	for (int i = 0; i < 4; ++i)
		ft_eff[i] = use_bc ? bc_override : ft[i];

	const RefMacOut ref = ComputeRefFmac(op, acc, fs, ft_eff, dst_is_acc ? acc : init_dst, xyzw, init_mac, init_stat, bc_override);

	ResetVuRegs(vu, init_mac, init_stat);
	for (int i = 0; i < 4; ++i)
	{
		vu.ACC.UL[i] = acc[i];
		vu.VF[kFs].UL[i] = fs[i];
		vu.VF[kFt].UL[i] = ft[i];
		if (fd_reg != 0)
			vu.VF[fd_reg].UL[i] = init_dst[i];
	}
	vu.VI[REG_I].UL = bc_override;
	vu.VI[REG_Q].UL = bc_override;

	ExecUpper(vu, encoded_word);

	if (dst_is_acc)
	{
		for (int i = 0; i < 4; ++i)
			ASSERT_EQ(vu.ACC.UL[i], ref.dst[i]) << label << " acc lane " << i << " xyzw=" << xyzw;
	}
	else if (fd_reg == 0)
	{
		EXPECT_EQ(vu.VF[0].UL[0], 0u) << label << " VF0.x clobbered";
		EXPECT_EQ(vu.VF[0].UL[1], 0u) << label << " VF0.y clobbered";
		EXPECT_EQ(vu.VF[0].UL[2], 0u) << label << " VF0.z clobbered";
		EXPECT_EQ(vu.VF[0].UL[3], 0x3F800000u) << label << " VF0.w clobbered";
	}
	else
	{
		for (int i = 0; i < 4; ++i)
			ASSERT_EQ(vu.VF[fd_reg].UL[i], ref.dst[i]) << label << " dst lane " << i << " xyzw=" << xyzw;
	}
	ASSERT_EQ(vu.macflag, ref.macflag) << label << " macflag xyzw=" << xyzw;
	ASSERT_EQ(vu.statusflag, ref.statusflag) << label << " statusflag xyzw=" << xyzw;
}

void RunVuSatAndVuFlowSuite(const char* env_name)
{
	SCOPED_TRACE(env_name);

	for (size_t idx = 0; idx < std::size(console_vusat::kVuSatCases); ++idx)
	{
		const auto& c = console_vusat::kVuSatCases[idx];
		const u32 acc[4] = {c.acc, c.acc, c.acc, c.acc};
		const u32 fs[4] = {c.fs, c.fs, c.fs, c.fs};
		const u32 ft[4] = {c.ft, c.ft, c.ft, c.ft};

		for (u32 xyzw = 0; xyzw < 16; ++xyzw)
		{
			const u32 m = xyzw << 21;
			if (c.op == console_vusat::VS_MAX || c.op == console_vusat::VS_MINI)
			{
				const bool is_max = (c.op == console_vusat::VS_MAX);
				ResetVuRegs(VU0, 0xAAAAu, 0x0555u);
				for (int i = 0; i < 4; ++i)
				{
					VU0.VF[kFs].UL[i] = fs[i];
					VU0.VF[kFt].UL[i] = ft[i];
					VU0.VF[kFd].UL[i] = kPoison + static_cast<u32>(i);
				}
				ExecUpper(VU0, is_max ? VMAX_U(m, kFd, kFs, kFt) : VMINI_U(m, kFd, kFs, kFt));
				for (int i = 0; i < 4; ++i)
				{
					const u32 want = ((xyzw >> (3 - i)) & 1u)
						? (is_max ? RefFpMax(fs[i], ft[i]) : RefFpMin(fs[i], ft[i]))
						: (kPoison + static_cast<u32>(i));
					ASSERT_EQ(VU0.VF[kFd].UL[i], want) << "vusat " << idx << " " << c.what << " lane " << i;
				}
				continue;
			}

			FmacOp op = FmacOp::Add;
			u32 word = 0;
			switch (c.op)
			{
				case console_vusat::VS_ADD:  op = FmacOp::Add;  word = VADD_U(m, kFd, kFs, kFt);  break;
				case console_vusat::VS_SUB:  op = FmacOp::Sub;  word = VSUB_U(m, kFd, kFs, kFt);  break;
				case console_vusat::VS_MUL:  op = FmacOp::Mul;  word = VMUL_U(m, kFd, kFs, kFt);  break;
				case console_vusat::VS_MADD: op = FmacOp::Madd; word = VMADD_U(m, kFd, kFs, kFt); break;
				case console_vusat::VS_MSUB: op = FmacOp::Msub; word = VMSUB_U(m, kFd, kFs, kFt); break;
				default: FAIL() << "unexpected vusat op";
			}
			VerifyFmacOp(VU0, op, word, false, kFd, acc, fs, ft, xyzw, 0x1357u, 0x0246u, c.what);
		}
	}

	for (size_t idx = 0; idx < std::size(console_vuflow::kVuFlowCases); ++idx)
	{
		const auto& c = console_vuflow::kVuFlowCases[idx];
		const u32 acc[4] = {c.acc, c.acc, c.acc, c.acc};
		const u32 fs[4] = {c.fs, c.fs, c.fs, c.fs};
		const u32 ft[4] = {c.ft, c.ft, c.ft, c.ft};

		for (u32 xyzw = 0; xyzw < 16; ++xyzw)
		{
			const u32 m = xyzw << 21;
			FmacOp op = FmacOp::Add;
			u32 word = 0;
			switch (c.op)
			{
				case console_vuflow::VF_ADD:  op = FmacOp::Add;  word = VADD_U(m, kFd, kFs, kFt);  break;
				case console_vuflow::VF_SUB:  op = FmacOp::Sub;  word = VSUB_U(m, kFd, kFs, kFt);  break;
				case console_vuflow::VF_MUL:  op = FmacOp::Mul;  word = VMUL_U(m, kFd, kFs, kFt);  break;
				case console_vuflow::VF_MADD: op = FmacOp::Madd; word = VMADD_U(m, kFd, kFs, kFt); break;
				case console_vuflow::VF_MSUB: op = FmacOp::Msub; word = VMSUB_U(m, kFd, kFs, kFt); break;
				default: FAIL() << "unexpected vuflow op";
			}
			VerifyFmacOp(VU1, op, word, false, kFd, acc, fs, ft, xyzw, 0x8642u, 0x0500u, c.what);
		}
	}
}

void RunEdgeMatrixSuite(const char* env_name)
{
	SCOPED_TRACE(env_name);

	// Targeted boundary exponents: 0, 1, 24, 25, 47, 48, 87, 88, 127, 189, 190, 251, 253, 254, 255
	constexpr u32 kEdgeExps[] = {0u, 1u, 24u, 25u, 47u, 48u, 87u, 88u, 127u, 189u, 190u, 251u, 253u, 254u, 255u};
	std::vector<u32> words = {
		0x00000000u, 0x80000000u, // +0.0, -0.0
		0x00000001u, 0x807FFFFFu, // non-zero denormals
		0x3F800000u, 0xBF800000u, // +1.0, -1.0
		0x3F800002u, 0x3F8002AAu, // Booth deficit triggers on ft
		0x3F808000u, 0x3F80E800u, // Booth boundary bits 11..15
	};
	for (u32 e : kEdgeExps)
	{
		words.push_back((e << 23) | 0x000000u);
		words.push_back((e << 23) | 0x7FFFFFu);
		words.push_back(0x80000000u | (e << 23) | 0x000001u);
		words.push_back(0x80000000u | (e << 23) | 0x555555u);
	}

	// 1. Exact cancellation x + (-x) and x - x across all edge words.
	for (u32 w : words)
	{
		const u32 nw = w ^ 0x80000000u;
		const u32 acc[4] = {0u, 0u, 0u, 0u};
		const u32 fs[4] = {w, nw, w, nw};
		const u32 ft_add[4] = {nw, w, w, nw};
		const u32 ft_sub[4] = {w, nw, nw, w};
		VerifyFmacOp(VU0, FmacOp::Add, VADD_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft_add, 0xFu, 0u, 0u, "cancel add");
		VerifyFmacOp(VU0, FmacOp::Sub, VSUB_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft_sub, 0xFu, 0u, 0u, "cancel sub");
	}

	// 2. |diff| == 0, 1, 2, 23, 24, 25, 26 for ADD/SUB around both exp=25 and exp=127 and exp=253.
	for (u32 base_exp : {25u, 48u, 127u, 228u, 253u})
	{
		for (s32 diff : {0, 1, 2, 23, 24, 25, 26, -1, -2, -23, -24, -25, -26})
		{
			const s32 eb = static_cast<s32>(base_exp) + diff;
			if (eb < 0 || eb > 255)
				continue;
			const u32 a0 = (base_exp << 23) | 0x5A5A5Au;
			const u32 b0 = (static_cast<u32>(eb) << 23) | 0x7FFFFFu;
			const u32 fs[4] = {a0, a0 | 0x80000000u, a0, a0 | 0x80000000u};
			const u32 ft[4] = {b0, b0, b0 | 0x80000000u, b0 | 0x80000000u};
			const u32 acc[4] = {0u, 0u, 0u, 0u};
			VerifyFmacOp(VU1, FmacOp::Add, VADD_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft, 0xFu, 0xFFFFu, 0x01C0u, "diff add");
			VerifyFmacOp(VU1, FmacOp::Sub, VSUB_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft, 0xFu, 0xFFFFu, 0x01C0u, "diff sub");
		}
	}

	// 3. Asymmetric mul(1.0, x) vs mul(x, 1.0) across Booth predicate space.
	{
		std::mt19937 rng(0xB0071234u);
		const u32 acc[4] = {0x3F000000u, 0xBF000000u, 0x00000000u, 0x80000000u};
		for (int i = 0; i < 512; ++i)
		{
			const u32 e = (i % 4 == 0) ? 88u : ((i % 4 == 1) ? 127u : ((i % 4 == 2) ? 200u : 251u));
			u32 x[4], one[4];
			for (int l = 0; l < 4; ++l)
			{
				x[l] = ((rng() & 1u) << 31) | (e << 23) | (rng() & 0x7FFFFFu);
				one[l] = ((rng() & 1u) << 31) | 0x3F800000u;
			}
			VerifyFmacOp(VU0, FmacOp::Mul, VMUL_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, one, x, 0xFu, 0u, 0u, "mul(1,x)");
			VerifyFmacOp(VU0, FmacOp::Mul, VMUL_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, x, one, 0xFu, 0u, 0u, "mul(x,1)");
			VerifyFmacOp(VU0, FmacOp::Madd, VMADD_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, one, x, 0xFu, 0u, 0u, "madd(1,x)");
			VerifyFmacOp(VU0, FmacOp::Msub, VMSUB_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, one, x, 0xFu, 0u, 0u, "msub(1,x)");
		}
	}

	// 4. Short-tail Booth multiplier pairs (0 < |err| < 2^(e-32)).
	{
		std::mt19937 rng(0x51012A11u);
		int found = 0;
		u32 fs[4]{}, ft[4]{};
		const u32 acc[4] = {0x3F800000u, 0xBF800000u, 0x00000000u, 0x40400000u};
		while (found < 256)
		{
			const u32 e_a = 88u + (rng() % 100u);
			const u32 e_b = 88u + (rng() % 100u);
			const u32 a = ((rng() & 1u) << 31) | (e_a << 23) | (rng() & 0x7FFFFFu);
			const u32 b = ((rng() & 1u) << 31) | (e_b << 23) | (rng() & 0x7FFFFFu);
			const u64 ma = 0x800000u | (a & 0x7FFFFFu);
			const u64 mb = 0x800000u | (b & 0x7FFFFFu);
			const u64 prod = ma * mb;
			const int k = (prod >> 47) ? 24 : 23;
			const u64 tail = prod & ((1ull << k) - 1u);
			if (tail == 0 || tail >= 0x8000u)
				continue;
			fs[found & 3] = a;
			ft[found & 3] = b;
			++found;
			if ((found & 3) == 0)
			{
				VerifyFmacOp(VU1, FmacOp::Mul, VMUL_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft, 0xFu, 0u, 0u, "short-tail mul");
				VerifyFmacOp(VU1, FmacOp::Madd, VMADD_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft, 0xFu, 0u, 0u, "short-tail madd");
				VerifyFmacOp(VU1, FmacOp::Msub, VMSUB_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft, 0xFu, 0u, 0u, "short-tail msub");
			}
		}
	}

	// 5. MADD/MSUB product overflow + opposite-sign mulSticky + normal opposite-sign mulSticky.
	{
		struct MadEdge { u32 acc, fs, ft; const char* what; };
		constexpr MadEdge kMadEdges[] = {
			{0xFF800000u, 0x7F800000u, 0x40000000u, "ovf prod + neg acc"},
			{0x7F800000u, 0xFF800000u, 0x40000000u, "neg ovf prod + pos acc"},
			{0x41200000u, 0xBF800000u, 0x40000000u, "neg prod + big pos acc -> sticky S"},
			{0xC1200000u, 0x3F800000u, 0x40000000u, "pos prod + big neg acc"},
			{0x3F800000u, 0x00800000u, 0x3F000000u, "uf prod + 1.0 -> sticky U|Z"},
			{0x3F800000u, 0x80800000u, 0x3F000000u, "neg uf prod + 1.0 -> sticky U|Z|S"},
			{0x3F800000u, 0x80000000u, 0x3F800000u, "-0 prod + 1.0 -> sticky Z|S"},
		};
		for (const auto& e : kMadEdges)
		{
			const u32 acc[4] = {e.acc, 0x3F800000u, e.acc, 0u};
			const u32 fs[4] = {e.fs, 0x3F800000u, e.fs, 0xBF800000u};
			const u32 ft[4] = {e.ft, 0x40000000u, e.ft, 0u};
			for (u32 xyzw : {0xFu, 0xEu, 0x8u, 0x1u, 0x0u})
			{
				const u32 m = xyzw << 21;
				VerifyFmacOp(VU0, FmacOp::Madd, VMADD_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, e.what);
				VerifyFmacOp(VU0, FmacOp::Msub, VMSUB_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, e.what);
				VerifyFmacOp(VU0, FmacOp::Madd, VMADDA_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, 0u, 0u, e.what);
				VerifyFmacOp(VU0, FmacOp::Msub, VMSUBA_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, 0u, 0u, e.what);
			}
		}
	}

	// 6. OPMULA / OPMSUB with all 16 masks, negative fs.w, exp=255 in w, normal xyz.
	{
		const u32 acc[4] = {0x3F800000u, 0xC0000000u, 0x3FC00000u, 0x40400000u};
		const u32 fs_cases[][4] = {
			{0x3F800000u, 0x40000000u, 0x40400000u, 0xBF800000u},
			{0x3F800002u, 0x400002AAu, 0xBF808000u, 0xFFFFFFFFu},
			{0x7F800000u, 0x00800000u, 0x00000000u, 0x80000000u},
		};
		const u32 ft[4] = {0x3F400000u, 0xBF800002u, 0x40200000u, 0xFFFFFFFFu};
		for (const auto& fs : fs_cases)
		{
			for (u32 xyzw = 0; xyzw < 16; ++xyzw)
			{
				const u32 m = xyzw << 21;
				VerifyFmacOp(VU0, FmacOp::OpMula, VOPMULA_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, 0x5555u, 0x0040u, "opmula", ft[0]);
				VerifyFmacOp(VU0, FmacOp::OpMsub, VOPMSUB_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0x5555u, 0x0040u, "opmsub", ft[0]);
			}
		}
	}

	// 7. Broadcast forms (i, q, x, y, z, w), ACC targets, VF0 destination, and aliasing (fd == fs, fd == ft).
	{
		const u32 acc[4] = {0x3F800000u, 0xC0400000u, 0x00000000u, 0x41200000u};
		const u32 fs[4] = {0x3F800002u, 0xBF400000u, 0x40200000u, 0x00000000u};
		const u32 ft[4] = {0x40000000u, 0xBF8002AAu, 0x00000000u, 0x3F800000u};
		const u32 iq = 0x3FC002AAu;
		for (u32 xyzw : {0xFu, 0xEu, 0x9u, 0x0u})
		{
			const u32 m = xyzw << 21;
			VerifyFmacOp(VU0, FmacOp::Add, VADDi_U(m, kFd, kFs), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "ADDi", iq, true);
			VerifyFmacOp(VU0, FmacOp::Add, VADDq_U(m, kFd, kFs), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "ADDq", iq, true);
			VerifyFmacOp(VU0, FmacOp::Add, VADDx_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "ADDx", ft[0], true);
			VerifyFmacOp(VU0, FmacOp::Add, VADDy_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "ADDy", ft[1], true);
			VerifyFmacOp(VU0, FmacOp::Add, VADDz_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "ADDz", ft[2], true);
			VerifyFmacOp(VU0, FmacOp::Add, VADDw_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "ADDw", ft[3], true);
			VerifyFmacOp(VU0, FmacOp::Sub, VSUBi_U(m, kFd, kFs), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "SUBi", iq, true);
			VerifyFmacOp(VU0, FmacOp::Sub, VSUBq_U(m, kFd, kFs), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "SUBq", iq, true);
			VerifyFmacOp(VU0, FmacOp::Sub, VSUBx_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "SUBx", ft[0], true);
			VerifyFmacOp(VU0, FmacOp::Sub, VSUBy_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "SUBy", ft[1], true);
			VerifyFmacOp(VU0, FmacOp::Sub, VSUBz_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "SUBz", ft[2], true);
			VerifyFmacOp(VU0, FmacOp::Sub, VSUBw_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "SUBw", ft[3], true);
			VerifyFmacOp(VU0, FmacOp::Mul, VMULi_U(m, kFd, kFs), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MULi", iq, true);
			VerifyFmacOp(VU0, FmacOp::Mul, VMULq_U(m, kFd, kFs), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MULq", iq, true);
			VerifyFmacOp(VU0, FmacOp::Mul, VMULx_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MULx", ft[0], true);
			VerifyFmacOp(VU0, FmacOp::Mul, VMULy_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MULy", ft[1], true);
			VerifyFmacOp(VU0, FmacOp::Mul, VMULz_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MULz", ft[2], true);
			VerifyFmacOp(VU0, FmacOp::Mul, VMULw_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MULw", ft[3], true);
			VerifyFmacOp(VU0, FmacOp::Madd, VMADDi_U(m, kFd, kFs), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MADDi", iq, true);
			VerifyFmacOp(VU0, FmacOp::Madd, VMADDq_U(m, kFd, kFs), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MADDq", iq, true);
			VerifyFmacOp(VU0, FmacOp::Madd, VMADDx_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MADDx", ft[0], true);
			VerifyFmacOp(VU0, FmacOp::Madd, VMADDy_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MADDy", ft[1], true);
			VerifyFmacOp(VU0, FmacOp::Madd, VMADDz_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MADDz", ft[2], true);
			VerifyFmacOp(VU0, FmacOp::Madd, VMADDw_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MADDw", ft[3], true);
			VerifyFmacOp(VU0, FmacOp::Msub, VMSUBi_U(m, kFd, kFs), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MSUBi", iq, true);
			VerifyFmacOp(VU0, FmacOp::Msub, VMSUBq_U(m, kFd, kFs), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MSUBq", iq, true);
			VerifyFmacOp(VU0, FmacOp::Msub, VMSUBx_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MSUBx", ft[0], true);
			VerifyFmacOp(VU0, FmacOp::Msub, VMSUBy_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MSUBy", ft[1], true);
			VerifyFmacOp(VU0, FmacOp::Msub, VMSUBz_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MSUBz", ft[2], true);
			VerifyFmacOp(VU0, FmacOp::Msub, VMSUBw_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, 0u, 0u, "MSUBw", ft[3], true);

			VerifyFmacOp(VU1, FmacOp::Add, VADDA_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, 0u, 0u, "ADDA");
			VerifyFmacOp(VU1, FmacOp::Add, VADDAx_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, 0u, 0u, "ADDAx", ft[0], true);
			VerifyFmacOp(VU1, FmacOp::Sub, VSUBA_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, 0u, 0u, "SUBA");
			VerifyFmacOp(VU1, FmacOp::Sub, VSUBAy_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, 0u, 0u, "SUBAy", ft[1], true);
			VerifyFmacOp(VU1, FmacOp::Mul, VMULA_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, 0u, 0u, "MULA");
			VerifyFmacOp(VU1, FmacOp::Mul, VMULAx_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, 0u, 0u, "MULAx", ft[0], true);
			VerifyFmacOp(VU1, FmacOp::Mul, VMULAi_U(m, kFs), true, 0, acc, fs, ft, xyzw, 0u, 0u, "MULAi", iq, true);
			VerifyFmacOp(VU1, FmacOp::Mul, VMULAq_U(m, kFs), true, 0, acc, fs, ft, xyzw, 0u, 0u, "MULAq", iq, true);
			VerifyFmacOp(VU1, FmacOp::Madd, VMADDAx_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, 0u, 0u, "MADDAx", ft[0], true);
			VerifyFmacOp(VU1, FmacOp::Msub, VMSUBAz_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, 0u, 0u, "MSUBAz", ft[2], true);

			// VF0 destination must update flags without modifying VF0.
			VerifyFmacOp(VU0, FmacOp::Add, VADD_U(m, vf::vf0, kFs, kFt), false, vf::vf0, acc, fs, ft, xyzw, 0u, 0u, "VADD->VF0");
			VerifyFmacOp(VU0, FmacOp::Mul, VMUL_U(m, vf::vf0, kFs, kFt), false, vf::vf0, acc, fs, ft, xyzw, 0u, 0u, "VMUL->VF0");
			VerifyFmacOp(VU0, FmacOp::Madd, VMADD_U(m, vf::vf0, kFs, kFt), false, vf::vf0, acc, fs, ft, xyzw, 0u, 0u, "VMADD->VF0");
		}
	}
}

void RunPrngSuite(const char* env_name, int count)
{
	SCOPED_TRACE(env_name);
	std::mt19937 rng(0x2026A640u);

	auto rand_word = [&]() -> u32 {
		const u32 sel = rng() % 16u;
		if (sel == 0) return (rng() & 1u) ? 0x80000000u : 0x00000000u; // +-0
		if (sel == 1) return ((rng() & 1u) << 31) | (rng() & 0x7FFFFFu); // denormal / 0
		if (sel == 2) return ((rng() & 1u) << 31) | (0xFFu << 23) | (rng() & 0x7FFFFFu); // exp=255
		if (sel == 3)
		{
			constexpr u32 kBoundaryExps[] = {1u, 24u, 25u, 47u, 48u, 87u, 88u, 189u, 190u, 251u, 253u, 254u};
			const u32 e = kBoundaryExps[rng() % std::size(kBoundaryExps)];
			return ((rng() & 1u) << 31) | (e << 23) | (rng() & 0x7FFFFFu);
		}
		// In-range normal floats (mostly exercising the fast path!).
		const u32 e = 80u + (rng() % 100u);
		return ((rng() & 1u) << 31) | (e << 23) | (rng() & 0x7FFFFFu);
	};

	for (int iter = 0; iter < count; ++iter)
	{
		const u32 acc[4] = {rand_word(), rand_word(), rand_word(), rand_word()};
		const u32 fs[4] = {rand_word(), rand_word(), rand_word(), rand_word()};
		const u32 ft[4] = {rand_word(), rand_word(), rand_word(), rand_word()};
		const u32 xyzw = rng() & 0xFu;
		const u32 m = xyzw << 21;
		const u32 init_mac = rng() & 0xFFFFu;
		const u32 init_stat = rng() & 0xFFFu;
		VURegs& vu = (iter & 1) ? VU1 : VU0;

		switch (iter % 12)
		{
			case 0:
				VerifyFmacOp(vu, FmacOp::Add, VADD_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, init_mac, init_stat, "prng ADD");
				break;
			case 1:
				VerifyFmacOp(vu, FmacOp::Sub, VSUB_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, init_mac, init_stat, "prng SUB");
				break;
			case 2:
				VerifyFmacOp(vu, FmacOp::Mul, VMUL_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, init_mac, init_stat, "prng MUL");
				break;
			case 3:
				VerifyFmacOp(vu, FmacOp::Madd, VMADD_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, init_mac, init_stat, "prng MADD");
				break;
			case 4:
				VerifyFmacOp(vu, FmacOp::Msub, VMSUB_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, init_mac, init_stat, "prng MSUB");
				break;
			case 5:
				VerifyFmacOp(vu, FmacOp::OpMula, VOPMULA_U(m, kFs, kFt), true, 0, acc, fs, ft, xyzw, init_mac, init_stat, "prng OPMULA", ft[0]);
				break;
			case 6:
				VerifyFmacOp(vu, FmacOp::OpMsub, VOPMSUB_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, init_mac, init_stat, "prng OPMSUB", ft[0]);
				break;
			case 7:
				VerifyFmacOp(vu, FmacOp::Madd, VMADDx_U(m, kFd, kFs, kFt), false, kFd, acc, fs, ft, xyzw, init_mac, init_stat, "prng MADDx", ft[0], true);
				break;
			case 8:
			{
				// MAX / MINI
				const bool is_max = ((iter / 12) & 1) == 0;
				ResetVuRegs(vu, init_mac, init_stat);
				for (int i = 0; i < 4; ++i)
				{
					vu.VF[kFs].UL[i] = fs[i];
					vu.VF[kFt].UL[i] = ft[i];
					vu.VF[kFd].UL[i] = kPoison + static_cast<u32>(i);
				}
				ExecUpper(vu, is_max ? VMAX_U(m, kFd, kFs, kFt) : VMINI_U(m, kFd, kFs, kFt));
				for (int i = 0; i < 4; ++i)
				{
					const u32 want = ((xyzw >> (3 - i)) & 1u)
						? (is_max ? RefFpMax(fs[i], ft[i]) : RefFpMin(fs[i], ft[i]))
						: (kPoison + static_cast<u32>(i));
					ASSERT_EQ(vu.VF[kFd].UL[i], want) << "prng minmax iter " << iter;
				}
				break;
			}
			case 9:
			{
				// CLIP
				const u32 prev_clip = rng() & 0xFFFFFFu;
				ResetVuRegs(vu, init_mac, init_stat);
				vu.clipflag = prev_clip;
				for (int i = 0; i < 4; ++i)
				{
					vu.VF[kFs].UL[i] = fs[i];
					vu.VF[kFt].UL[i] = ft[i];
				}
				ExecUpper(vu, VCLIP_U(kFs, kFt));
				ASSERT_EQ(vu.clipflag, RefClip(prev_clip, fs, ft[3])) << "prng CLIP iter " << iter;
				break;
			}
			case 10:
			{
				// FTOI0/4/12/15
				ResetVuRegs(vu, init_mac, init_stat);
				for (int i = 0; i < 4; ++i)
				{
					vu.VF[kFs].UL[i] = fs[i];
					vu.VF[kFt].UL[i] = kPoison + static_cast<u32>(i);
				}
				const int shift_sel = (iter / 12) & 3;
				u32 word = 0;
				switch (shift_sel)
				{
					case 0: word = VFTOI0_U(m, kFt, kFs); break;
					case 1: word = VFTOI4_U(m, kFt, kFs); break;
					case 2: word = VFTOI12_U(m, kFt, kFs); break;
					default: word = VFTOI15_U(m, kFt, kFs); break;
				}
				ExecUpper(vu, word);
				for (int i = 0; i < 4; ++i)
				{
					u32 conv = 0;
					switch (shift_sel)
					{
						case 0: conv = RefFloatToInt<0>(fs[i]); break;
						case 1: conv = RefFloatToInt<4>(fs[i]); break;
						case 2: conv = RefFloatToInt<12>(fs[i]); break;
						default: conv = RefFloatToInt<15>(fs[i]); break;
					}
					const u32 want = ((xyzw >> (3 - i)) & 1u) ? conv : (kPoison + static_cast<u32>(i));
					ASSERT_EQ(vu.VF[kFt].UL[i], want) << "prng FTOI iter " << iter << " lane " << i;
				}
				break;
			}
			default:
			{
				// ITOF0/4/12/15
				const u32 ints[4] = {rng(), rng(), rng(), rng()};
				ResetVuRegs(vu, init_mac, init_stat);
				for (int i = 0; i < 4; ++i)
				{
					vu.VF[kFs].UL[i] = ints[i];
					vu.VF[kFt].UL[i] = kPoison + static_cast<u32>(i);
				}
				const int shift_sel = (iter / 12) & 3;
				u32 word = 0;
				switch (shift_sel)
				{
					case 0: word = VITOF0_U(m, kFt, kFs); break;
					case 1: word = VITOF4_U(m, kFt, kFs); break;
					case 2: word = VITOF12_U(m, kFt, kFs); break;
					default: word = VITOF15_U(m, kFt, kFs); break;
				}
				ExecUpper(vu, word);
				for (int i = 0; i < 4; ++i)
				{
					u32 conv = 0;
					switch (shift_sel)
					{
						case 0: conv = RefIntToFloat<0>(ints[i]); break;
						case 1: conv = RefIntToFloat<4>(ints[i]); break;
						case 2: conv = RefIntToFloat<12>(ints[i]); break;
						default: conv = RefIntToFloat<15>(ints[i]); break;
					}
					const u32 want = ((xyzw >> (3 - i)) & 1u) ? conv : (kPoison + static_cast<u32>(i));
					ASSERT_EQ(vu.VF[kFt].UL[i], want) << "prng ITOF iter " << iter << " lane " << i;
				}
				break;
			}
		}
	}
}

} // namespace

TEST(VuNeonInterpConformance, VuSatAndVuFlowAll16Masks)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	{
		FPControlRegisterBackup fp_guard(EmuConfig.Cpu.FPUFPCR);
		RunVuSatAndVuFlowSuite("ChopZero+FZ");
	}
	{
		const ScopedFpEnv fp_env(ScopedFpEnv::IeeeNearest);
		RunVuSatAndVuFlowSuite("ScopedFpEnv(RN,FZ=0)");
	}
}

TEST(VuNeonInterpConformance, TargetedEdgeMatrix)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	{
		FPControlRegisterBackup fp_guard(EmuConfig.Cpu.FPUFPCR);
		RunEdgeMatrixSuite("ChopZero+FZ");
	}
	{
		const ScopedFpEnv fp_env(ScopedFpEnv::IeeeNearest);
		RunEdgeMatrixSuite("ScopedFpEnv(RN,FZ=0)");
	}
}

TEST(VuNeonInterpConformance, Tier1ExactOpsAndLoadStore)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	FPControlRegisterBackup fp_guard(EmuConfig.Cpu.FPUFPCR);

	// ABS, MOVE, MR32 (including self-aliasing and VF0 write suppression).
	const u32 src[4] = {0x80000000u, 0xBF800000u, 0x7FFFFFFFu, 0xFFFFFFFFu};
	for (u32 xyzw = 0; xyzw < 16; ++xyzw)
	{
		const u32 m = xyzw << 21;

		// ABS
		ResetVuRegs(VU0, 0, 0);
		for (int i = 0; i < 4; ++i) { VU0.VF[kFs].UL[i] = src[i]; VU0.VF[kFt].UL[i] = kPoison + i; }
		ExecUpper(VU0, VABS_U(m, kFt, kFs));
		for (int i = 0; i < 4; ++i)
		{
			const u32 want = ((xyzw >> (3 - i)) & 1u) ? (src[i] & 0x7FFFFFFFu) : (kPoison + i);
			EXPECT_EQ(VU0.VF[kFt].UL[i], want) << "ABS lane " << i << " xyzw=" << xyzw;
		}

		// MOVE
		ResetVuRegs(VU1, 0, 0);
		for (int i = 0; i < 4; ++i) { VU1.VF[kFs].UL[i] = src[i]; VU1.VF[kFt].UL[i] = kPoison + i; }
		ExecLower(VU1, VMOVE_L(m, kFt, kFs));
		for (int i = 0; i < 4; ++i)
		{
			const u32 want = ((xyzw >> (3 - i)) & 1u) ? src[i] : (kPoison + i);
			EXPECT_EQ(VU1.VF[kFt].UL[i], want) << "MOVE lane " << i << " xyzw=" << xyzw;
		}

		// MR32 with self-aliasing (ft == fs)
		ResetVuRegs(VU1, 0, 0);
		for (int i = 0; i < 4; ++i) VU1.VF[kFs].UL[i] = src[i];
		ExecLower(VU1, VMR32_L(m, kFs, kFs));
		const u32 rot[4] = {src[1], src[2], src[3], src[0]};
		for (int i = 0; i < 4; ++i)
		{
			const u32 want = ((xyzw >> (3 - i)) & 1u) ? rot[i] : src[i];
			EXPECT_EQ(VU1.VF[kFs].UL[i], want) << "MR32 self lane " << i << " xyzw=" << xyzw;
		}

		// LQ / LQI / LQD and SQ / SQI / SQD on VU1 Mem
		ResetVuRegs(VU1, 0, 0);
		std::memset(VU1.Mem, 0, VU1_MEMSIZE);
		const u32 q0[4] = {0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u};
		const u32 q1[4] = {0xCAFEBABEu, 0x01020304u, 0x80000001u, 0x7FFFFFFFu};
		std::memcpy(VU1.Mem + 5 * 16, q0, 16);
		std::memcpy(VU1.Mem + 6 * 16, q1, 16);
		VU1.VI[1].US[0] = 5;
		for (int i = 0; i < 4; ++i) VU1.VF[kFt].UL[i] = kPoison + i;
		ExecLower(VU1, VLQ_L(m, kFt, 1, 1)); // addr = (5 + 1) * 16 = 6 * 16
		for (int i = 0; i < 4; ++i)
		{
			const u32 want = ((xyzw >> (3 - i)) & 1u) ? q1[i] : (kPoison + i);
			EXPECT_EQ(VU1.VF[kFt].UL[i], want) << "LQ lane " << i << " xyzw=" << xyzw;
		}

		// LQI
		VU1.VI[1].US[0] = 5;
		for (int i = 0; i < 4; ++i) VU1.VF[kFt].UL[i] = kPoison + i;
		ExecLower(VU1, VLQI_L(m, kFt, 1));
		EXPECT_EQ(VU1.VI[1].US[0], 6u);
		for (int i = 0; i < 4; ++i)
		{
			const u32 want = ((xyzw >> (3 - i)) & 1u) ? q0[i] : (kPoison + i);
			EXPECT_EQ(VU1.VF[kFt].UL[i], want) << "LQI lane " << i << " xyzw=" << xyzw;
		}

		// LQD
		VU1.VI[1].US[0] = 7;
		for (int i = 0; i < 4; ++i) VU1.VF[kFt].UL[i] = kPoison + i;
		ExecLower(VU1, VLQD_L(m, kFt, 1));
		EXPECT_EQ(VU1.VI[1].US[0], 6u);
		for (int i = 0; i < 4; ++i)
		{
			const u32 want = ((xyzw >> (3 - i)) & 1u) ? q1[i] : (kPoison + i);
			EXPECT_EQ(VU1.VF[kFt].UL[i], want) << "LQD lane " << i << " xyzw=" << xyzw;
		}

		// SQ / SQI / SQD
		std::memcpy(VU1.Mem + 10 * 16, q0, 16);
		for (int i = 0; i < 4; ++i) VU1.VF[kFs].UL[i] = q1[i];
		VU1.VI[2].US[0] = 9;
		ExecLower(VU1, VSQ_L(m, kFs, 2, 1));
		u32 got[4];
		std::memcpy(got, VU1.Mem + 10 * 16, 16);
		for (int i = 0; i < 4; ++i)
		{
			const u32 want = ((xyzw >> (3 - i)) & 1u) ? q1[i] : q0[i];
			EXPECT_EQ(got[i], want) << "SQ lane " << i << " xyzw=" << xyzw;
		}

		std::memcpy(VU1.Mem + 12 * 16, q0, 16);
		VU1.VI[2].US[0] = 12;
		ExecLower(VU1, VSQI_L(m, kFs, 2));
		EXPECT_EQ(VU1.VI[2].US[0], 13u);
		std::memcpy(got, VU1.Mem + 12 * 16, 16);
		for (int i = 0; i < 4; ++i)
		{
			const u32 want = ((xyzw >> (3 - i)) & 1u) ? q1[i] : q0[i];
			EXPECT_EQ(got[i], want) << "SQI lane " << i << " xyzw=" << xyzw;
		}

		std::memcpy(VU1.Mem + 14 * 16, q0, 16);
		VU1.VI[2].US[0] = 15;
		ExecLower(VU1, VSQD_L(m, kFs, 2));
		EXPECT_EQ(VU1.VI[2].US[0], 14u);
		std::memcpy(got, VU1.Mem + 14 * 16, 16);
		for (int i = 0; i < 4; ++i)
		{
			const u32 want = ((xyzw >> (3 - i)) & 1u) ? q1[i] : q0[i];
			EXPECT_EQ(got[i], want) << "SQD lane " << i << " xyzw=" << xyzw;
		}
	}

	// MAX / MINI sign-magnitude edge matrix (including +0/-0, denormals, exp==255).
	constexpr u32 kMmVals[] = {
		0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u,
		0x007FFFFFu, 0x807FFFFFu, 0x00800000u, 0x80800000u,
		0x3F800000u, 0xBF800000u, 0x7F7FFFFFu, 0xFF7FFFFFu,
		0x7F800000u, 0xFF800000u, 0x7FFFFFFFu, 0xFFFFFFFFu,
	};
	for (u32 a : kMmVals)
	{
		for (u32 b : kMmVals)
		{
			ResetVuRegs(VU0, 0, 0);
			for (int i = 0; i < 4; ++i)
			{
				VU0.VF[kFs].UL[i] = a;
				VU0.VF[kFt].UL[i] = b;
			}
			VU0.VI[REG_I].UL = b;
			ExecUpper(VU0, VMAX_U(mask::xyzw, kFd, kFs, kFt));
			EXPECT_EQ(VU0.VF[kFd].UL[0], RefFpMax(a, b));
			ExecUpper(VU0, VMINI_U(mask::xyzw, kFd, kFs, kFt));
			EXPECT_EQ(VU0.VF[kFd].UL[0], RefFpMin(a, b));
			ExecUpper(VU0, VMAXi_U(mask::xyzw, kFd, kFs));
			EXPECT_EQ(VU0.VF[kFd].UL[0], RefFpMax(a, b));
			ExecUpper(VU0, VMINIi_U(mask::xyzw, kFd, kFs));
			EXPECT_EQ(VU0.VF[kFd].UL[0], RefFpMin(a, b));
			ExecUpper(VU0, VMAXw_U(mask::xyzw, kFd, kFs, kFt));
			EXPECT_EQ(VU0.VF[kFd].UL[0], RefFpMax(a, b));
			ExecUpper(VU0, VMINIx_U(mask::xyzw, kFd, kFs, kFt));
			EXPECT_EQ(VU0.VF[kFd].UL[0], RefFpMin(a, b));
		}
	}

	// FTOI0/4/12/15 and ITOF0/4/12/15 corner values.
	constexpr u32 kFtoiEdge[] = {
		0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu,
		0x3F800000u, 0xBF800000u, 0x4EFFFFFFu, 0xCEFFFFFFu,
		0x4F000000u, 0xCF000000u, 0x7F7FFFFFu, 0xFF7FFFFFu,
		0x7F800000u, 0xFF800000u, 0x7FFFFFFFu, 0xFFFFFFFFu,
	};
	for (size_t base = 0; base < std::size(kFtoiEdge); base += 4)
	{
		ResetVuRegs(VU0, 0, 0);
		for (int i = 0; i < 4; ++i)
			VU0.VF[kFs].UL[i] = kFtoiEdge[base + i];

		ExecUpper(VU0, VFTOI0_U(mask::xyzw, kFt, kFs));
		for (int i = 0; i < 4; ++i) EXPECT_EQ(VU0.VF[kFt].UL[i], RefFloatToInt<0>(kFtoiEdge[base + i]));
		ExecUpper(VU0, VFTOI4_U(mask::xyzw, kFt, kFs));
		for (int i = 0; i < 4; ++i) EXPECT_EQ(VU0.VF[kFt].UL[i], RefFloatToInt<4>(kFtoiEdge[base + i]));
		ExecUpper(VU0, VFTOI12_U(mask::xyzw, kFt, kFs));
		for (int i = 0; i < 4; ++i) EXPECT_EQ(VU0.VF[kFt].UL[i], RefFloatToInt<12>(kFtoiEdge[base + i]));
		ExecUpper(VU0, VFTOI15_U(mask::xyzw, kFt, kFs));
		for (int i = 0; i < 4; ++i) EXPECT_EQ(VU0.VF[kFt].UL[i], RefFloatToInt<15>(kFtoiEdge[base + i]));
	}

	constexpr u32 kItofEdge[4] = {0u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0x80000000u};
	ResetVuRegs(VU0, 0, 0);
	for (int i = 0; i < 4; ++i) VU0.VF[kFs].UL[i] = kItofEdge[i];
	ExecUpper(VU0, VITOF0_U(mask::xyzw, kFt, kFs));
	for (int i = 0; i < 4; ++i) EXPECT_EQ(VU0.VF[kFt].UL[i], RefIntToFloat<0>(kItofEdge[i]));
	ExecUpper(VU0, VITOF4_U(mask::xyzw, kFt, kFs));
	for (int i = 0; i < 4; ++i) EXPECT_EQ(VU0.VF[kFt].UL[i], RefIntToFloat<4>(kItofEdge[i]));
	ExecUpper(VU0, VITOF12_U(mask::xyzw, kFt, kFs));
	for (int i = 0; i < 4; ++i) EXPECT_EQ(VU0.VF[kFt].UL[i], RefIntToFloat<12>(kItofEdge[i]));
	ExecUpper(VU0, VITOF15_U(mask::xyzw, kFt, kFs));
	for (int i = 0; i < 4; ++i) EXPECT_EQ(VU0.VF[kFt].UL[i], RefIntToFloat<15>(kItofEdge[i]));

	// CLIP edge matrix: denormal w, +-0 w, exp=255 w, rolling 24-bit history.
	constexpr u32 kClipW[] = {0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x3F800000u, 0xBF800000u, 0x7FFFFFFFu, 0xFFFFFFFFu};
	for (u32 w : kClipW)
	{
		const u32 fs[4] = {0x3F800001u, 0xBF800001u, 0x00800000u, 0x7FFFFFFFu};
		ResetVuRegs(VU0, 0, 0);
		VU0.clipflag = 0xABCDEFu;
		for (int i = 0; i < 4; ++i) VU0.VF[kFs].UL[i] = fs[i];
		VU0.VF[kFt].UL[3] = w;
		ExecUpper(VU0, VCLIP_U(kFs, kFt));
		EXPECT_EQ(VU0.clipflag, RefClip(0xABCDEFu, fs, w)) << "CLIP w=" << std::hex << w;
	}
}

TEST(VuNeonInterpConformance, DeterministicPrng50kVectorsChopZeroAndIeeeNearest)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	{
		FPControlRegisterBackup fp_guard(EmuConfig.Cpu.FPUFPCR);
		RunPrngSuite("ChopZero+FZ", 50000);
	}
	{
		const ScopedFpEnv fp_env(ScopedFpEnv::IeeeNearest);
		RunPrngSuite("ScopedFpEnv(RN,FZ=0)", 50000);
	}
}

// Few fs mantissa bits leave products with no tail or a short one, where the array's missing columns decide the last bit.
TEST(VuNeonInterpConformance, ExactAndShortTailProducts)
{
	ASSERT_TRUE(RecompilerTestEnvironment::IsReady());
	FPControlRegisterBackup fp_guard(EmuConfig.Cpu.FPUFPCR);
	std::mt19937_64 rng(0x4F2A);
	const auto word = [&](u32 mantissaBits) {
		const u64 r = rng();
		const u32 exp = (r & 7u) ? 100u + static_cast<u32>(r >> 8) % 54u : static_cast<u32>(r >> 8) & 0xFFu;
		return static_cast<u32>(r >> 63) << 31 | exp << 23 | (static_cast<u32>(r >> 16) & (0x7FFFFFu << (23u - mantissaBits)) & 0x7FFFFFu);
	};
	for (u32 n = 0; n < 50000 && !HasFatalFailure(); ++n)
	{
		u32 acc[4], fs[4], ft[4];
		for (int i = 0; i < 4; ++i)
		{
			acc[i] = word(23);
			fs[i] = word(n % 13u);
			ft[i] = word(23);
			// A lone low bit of ft is the whole rule for that bit.
			if (n & 1u)
				ft[i] = (ft[i] & 0xFF800000u) | 1u << (rng() % 23u);
		}
		VerifyFmacOp(VU1, FmacOp::Mul, VMUL_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft, 0xFu, 0u, 0u, "mul");
		VerifyFmacOp(VU1, FmacOp::Mul, VMULx_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft, 0xFu, 0u, 0u, "mulx", ft[0], true);
		VerifyFmacOp(VU1, FmacOp::Madd, VMADD_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft, 0xFu, 0u, 0u, "madd");
		VerifyFmacOp(VU1, FmacOp::Madd, VMADDx_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft, 0xFu, 0u, 0u, "maddx", ft[0], true);
		VerifyFmacOp(VU1, FmacOp::Msub, VMSUBx_U(mask::xyzw, kFd, kFs, kFt), false, kFd, acc, fs, ft, 0xFu, 0u, 0u, "msubx", ft[0], true);
	}
}

} // namespace recompiler_tests
