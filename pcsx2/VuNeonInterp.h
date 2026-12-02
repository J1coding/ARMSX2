// SPDX-FileCopyrightText: 2026 ARMSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "EeFpuModel.h"
#include "R5900OpcodeTables.h"
#include "VU.h"
#include "VUflags.h"
#include "common/FPControl.h"

#include <algorithm>
#include <bit>

#if defined(__aarch64__) || defined(_M_ARM64)
#define VU_NEON_INTERP 1
#include <arm_neon.h>
#else
#define VU_NEON_INTERP 0
#endif

namespace VuNeonInterp
{
namespace detail
{
static __fi u32 ProductStickyScalar(const EeFpuModel::Result& s)
{
	const u32 sign = (s.bits >> 30) & 0x2u;
	if (s.overflow)
		return sign | 0x8u;
	if (s.underflow)
		return sign | 0x5u;
	return sign | ((s.bits & 0x7FFFFFFFu) == 0 ? 0x1u : 0u);
}

static __fi u32 FpMaxScalar(u32 a, u32 b)
{
	return (static_cast<s32>(a) < 0 && static_cast<s32>(b) < 0) ? std::min<s32>(a, b) : std::max<s32>(a, b);
}

static __fi u32 FpMinScalar(u32 a, u32 b)
{
	return (static_cast<s32>(a) < 0 && static_cast<s32>(b) < 0) ? std::max<s32>(a, b) : std::min<s32>(a, b);
}

template <u32 Offset>
static __fi u32 FloatToIntScalar(u32 uvalue)
{
	float fvalue = std::bit_cast<float>(uvalue);
	if constexpr (Offset != 0)
		fvalue *= std::bit_cast<float>(0x3f800000u + (Offset << 23));
	uvalue = std::bit_cast<u32>(fvalue);
	if ((uvalue & 0x7f800000u) >= 0x4f000000u)
		return (uvalue & 0x80000000u) ? 0x80000000u : 0x7fffffffu;
	return static_cast<u32>(static_cast<s32>(fvalue));
}

template <u32 Offset>
static __fi u32 IntToFloatScalar(u32 uvalue)
{
	float fvalue = static_cast<float>(static_cast<s32>(uvalue));
	if constexpr (Offset != 0)
		fvalue *= std::bit_cast<float>(0x3f800000u - (Offset << 23));
	return std::bit_cast<u32>(fvalue);
}

#if VU_NEON_INTERP

alignas(16) inline constexpr u32 kLaneMask[16][4] = {
	{0u, 0u, 0u, 0u},
	{0u, 0u, 0u, ~0u},
	{0u, 0u, ~0u, 0u},
	{0u, 0u, ~0u, ~0u},
	{0u, ~0u, 0u, 0u},
	{0u, ~0u, 0u, ~0u},
	{0u, ~0u, ~0u, 0u},
	{0u, ~0u, ~0u, ~0u},
	{~0u, 0u, 0u, 0u},
	{~0u, 0u, 0u, ~0u},
	{~0u, 0u, ~0u, 0u},
	{~0u, 0u, ~0u, ~0u},
	{~0u, ~0u, 0u, 0u},
	{~0u, ~0u, 0u, ~0u},
	{~0u, ~0u, ~0u, 0u},
	{~0u, ~0u, ~0u, ~0u},
};

alignas(16) inline constexpr u32 kMacWeightZ[4] = {0x0008u, 0x0004u, 0x0002u, 0x0001u};
alignas(16) inline constexpr u32 kClipWeightPos[4] = {0x01u, 0x04u, 0x10u, 0x00u};
alignas(16) inline constexpr u32 kClipWeightNeg[4] = {0x02u, 0x08u, 0x20u, 0x00u};
alignas(16) inline constexpr u8 kOpRotFs[16] = {4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3, 12, 13, 14, 15};
alignas(16) inline constexpr u8 kOpRotFt[16] = {8, 9, 10, 11, 0, 1, 2, 3, 4, 5, 6, 7, 255, 255, 255, 255};

static __fi bool IsFpcrChopZero()
{
	return (FPControlRegister::GetCurrent().bitmask & FPControlRegister::RMODE_BITS) == FPControlRegister::RMODE_BITS;
}

static __fi void StoreMasked(u32* dst, uint32x4_t val, u32 xyzw)
{
	if (xyzw == 0xFu) [[likely]]
	{
		vst1q_u32(dst, val);
		return;
	}
	if (xyzw == 0u)
		return;
	const uint32x4_t mask = vld1q_u32(kLaneMask[xyzw]);
	vst1q_u32(dst, vbslq_u32(mask, val, vld1q_u32(dst)));
}

static __fi void UpdateStatusFromMac(VURegs* VU, u32 mac, u32 extraSticky)
{
	VU->macflag = (VU->macflag & ~0xFFFFu) | mac;
	const u32 newflag =
		((mac & 0x000Fu) ? 0x1u : 0u) |
		((mac & 0x00F0u) ? 0x2u : 0u) |
		((mac & 0x0F00u) ? 0x4u : 0u) |
		((mac & 0xF000u) ? 0x8u : 0u);
	VU->statusflag = (VU->statusflag & 0xFC0u) | newflag | ((newflag | extraSticky) << 6);
}

static __fi void CommitMacGeneral(VURegs* VU, VECTOR* dst, uint32x4_t val,
	uint32x4_t ovMask, uint32x4_t ufMask, u32 xyzw, u32 extraSticky)
{
	const uint32x4_t active = vld1q_u32(kLaneMask[xyzw]);
	const uint32x4_t outVal = vorrq_u32(val, vshrq_n_u32(ovMask, 1));
	if (dst)
		StoreMasked(dst->UL, outVal, xyzw);

	const uint32x4_t uf = vbicq_u32(ufMask, ovMask);
	const uint32x4_t signMask = vreinterpretq_u32_s32(vcltzq_s32(vreinterpretq_s32_u32(val)));
	const uint32x4_t zeroVal = vceqzq_u32(vbicq_u32(val, vdupq_n_u32(0x80000000u)));
	const uint32x4_t zMask = vbicq_u32(vorrq_u32(uf, zeroVal), ovMask);

	const uint32x4_t w = vandq_u32(active, vld1q_u32(kMacWeightZ));
	uint32x4_t bits = vandq_u32(zMask, w);
	bits = vorrq_u32(bits, vshlq_n_u32(vandq_u32(signMask, w), 4));
	bits = vorrq_u32(bits, vshlq_n_u32(vandq_u32(uf, w), 8));
	bits = vorrq_u32(bits, vshlq_n_u32(vandq_u32(ovMask, w), 12));
	UpdateStatusFromMac(VU, vaddvq_u32(bits), extraSticky);
}

static __fi void CommitMacNoOvUf(VURegs* VU, VECTOR* dst, uint32x4_t val,
	uint32x4_t active, u32 xyzw, u32 extraSticky)
{
	if (dst)
		StoreMasked(dst->UL, val, xyzw);

	const uint32x4_t w = vandq_u32(active, vld1q_u32(kMacWeightZ));
	const uint32x4_t sMask = vreinterpretq_u32_s32(vcltzq_s32(vreinterpretq_s32_u32(val)));
	const uint32x4_t zMask = vceqzq_u32(vbicq_u32(val, vdupq_n_u32(0x80000000u)));
	const uint32x4_t bits = vorrq_u32(vandq_u32(zMask, w), vshlq_n_u32(vandq_u32(sMask, w), 4));
	const u32 mac = vaddvq_u32(bits);
	VU->macflag = (VU->macflag & ~0xFFFFu) | mac;
	const u32 newflag = ((mac & 0x000Fu) ? 0x1u : 0u) | ((mac & 0x00F0u) ? 0x2u : 0u);
	VU->statusflag = (VU->statusflag & 0xFC0u) | newflag | ((newflag | extraSticky) << 6);
}

static __fi void GuardMaskAddSub(uint32x4_t& a, uint32x4_t& b, uint32x4_t expA, uint32x4_t expB)
{
	const uint32x4_t aSmaller = vcgtq_u32(expB, expA);
	const uint32x4_t diff = vabdq_u32(expA, expB);
	const uint32x4_t keep = vcltq_u32(diff, vdupq_n_u32(25u));
	const uint32x4_t shifted = vshrq_n_u32(vshlq_u32(keep, vreinterpretq_s32_u32(diff)), 1);
	const uint32x4_t mask = vorrq_u32(shifted, vdupq_n_u32(0x80000000u));

	b = vandq_u32(b, vorrq_u32(mask, aSmaller));
	a = vandq_u32(a, vornq_u32(mask, aSmaller));
}

static __fi uint32x4_t GuardedMulCore(uint32x4_t a, uint32x4_t b, uint32x4_t active)
{
	const uint32x4_t signBit = vdupq_n_u32(0x80000000u);

	uint32x4_t t = vandq_u32(vshlq_n_u32(b, 1), b);
	t = vandq_u32(vshlq_n_u32(t, 1), b);
	const uint32x4_t d = veorq_u32(vshlq_n_u32(b, 4), b);
	t = vshlq_n_u32(veorq_u32(t, d), 16);
	const uint32x4_t pred = vsriq_n_u32(vandq_u32(b, vdupq_n_u32(0x2AAu)), t, 31);

	const float32x4_t fa = vreinterpretq_f32_u32(a);
	const float32x4_t fb = vreinterpretq_f32_u32(b);
	const float32x4_t fp = vmulq_f32(fa, fb);
	const float32x4_t ferr = vfmsq_f32(fp, fa, fb);
	const uint32x4_t pBits = vreinterpretq_u32_f32(fp);
	const uint32x4_t errBits = vreinterpretq_u32_f32(ferr);

	const uint32x4_t expP = vshrq_n_u32(vbicq_u32(pBits, signBit), 23);
	const uint32x4_t expErr = vshrq_n_u32(vbicq_u32(errBits, signBit), 23);

	const uint32x4_t exactErr = vceqzq_u32(expErr);
	const uint32x4_t decMask = vandq_u32(vtstq_u32(exactErr, pred), vcgeq_u32(expP, vdupq_n_u32(48u)));
	uint32x4_t res = vaddq_u32(pBits, decMask);

	const uint32x4_t shortTail = vandq_u32(active,
		vminq_u32(vshrq_n_u32(vqsubq_u32(expP, expErr), 5), expErr));
	if (vmaxvq_u32(shortTail) != 0u) [[unlikely]]
	{
		alignas(16) u32 aArr[4], bArr[4], rArr[4], stArr[4];
		vst1q_u32(aArr, a);
		vst1q_u32(bArr, b);
		vst1q_u32(rArr, res);
		vst1q_u32(stArr, shortTail);
		for (int lane = 0; lane < 4; ++lane)
		{
			if (stArr[lane] && R5900::Interpreter::OpcodeImpl::COP1::eeMulOneUlpLow(aArr[lane], bArr[lane]))
				rArr[lane] -= 1u;
		}
		res = vld1q_u32(rArr);
	}
	return res;
}

static __fi uint32x4_t AddSubValidMask(uint32x4_t mag, uint32x4_t exp)
{
	const uint32x4_t inRange = vcleq_u32(vsubq_u32(exp, vdupq_n_u32(25u)), vdupq_n_u32(253u - 25u));
	return vorrq_u32(inRange, vceqzq_u32(mag));
}

static __fi uint32x4_t MulValidMask(uint32x4_t a, uint32x4_t b)
{
	const uint32x4_t signBit = vdupq_n_u32(0x80000000u);
	const uint32x4_t magA = vbicq_u32(a, signBit);
	const uint32x4_t magB = vbicq_u32(b, signBit);
	const uint32x4_t expA = vshrq_n_u32(magA, 23);
	const uint32x4_t expB = vshrq_n_u32(magB, 23);
	const uint32x4_t zeroA = vceqzq_u32(magA);
	const uint32x4_t zeroB = vceqzq_u32(magB);
	const uint32x4_t normA = vcleq_u32(vsubq_u32(expA, vdupq_n_u32(1u)), vdupq_n_u32(253u));
	const uint32x4_t normB = vcleq_u32(vsubq_u32(expB, vdupq_n_u32(1u)), vdupq_n_u32(253u));
	const uint32x4_t okOp = vandq_u32(vorrq_u32(normA, zeroA), vorrq_u32(normB, zeroB));
	const uint32x4_t okSum = vcleq_u32(vsubq_u32(vaddq_u32(expA, expB), vdupq_n_u32(175u)), vdupq_n_u32(378u - 175u));
	return vandq_u32(okOp, vorrq_u32(okSum, vorrq_u32(zeroA, zeroB)));
}

static __noinline void AddSubScalarFallback(VURegs* VU, VECTOR* dst, uint32x4_t a, uint32x4_t b, u32 xyzw, bool issub)
{
	alignas(16) u32 aArr[4], bArr[4], rArr[4]{}, ovArr[4]{}, ufArr[4]{};
	vst1q_u32(aArr, a);
	vst1q_u32(bArr, b);
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const EeFpuModel::Result r = EeFpuModel::AddSub(aArr[lane], bArr[lane], issub);
		rArr[lane] = r.bits;
		ovArr[lane] = r.overflow ? ~0u : 0u;
		ufArr[lane] = r.underflow ? ~0u : 0u;
	}
	CommitMacGeneral(VU, dst, vld1q_u32(rArr), vld1q_u32(ovArr), vld1q_u32(ufArr), xyzw, 0u);
}

static __noinline void MulScalarFallback(VURegs* VU, VECTOR* dst, uint32x4_t a, uint32x4_t b, u32 xyzw)
{
	alignas(16) u32 aArr[4], bArr[4], rArr[4]{}, ovArr[4]{}, ufArr[4]{};
	vst1q_u32(aArr, a);
	vst1q_u32(bArr, b);
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const EeFpuModel::Result r = EeFpuModel::Mul(aArr[lane], bArr[lane]);
		rArr[lane] = r.bits;
		ovArr[lane] = r.overflow ? ~0u : 0u;
		ufArr[lane] = r.underflow ? ~0u : 0u;
	}
	CommitMacGeneral(VU, dst, vld1q_u32(rArr), vld1q_u32(ovArr), vld1q_u32(ufArr), xyzw, 0u);
}

static __noinline void MaddSubScalarFallback(VURegs* VU, VECTOR* dst, uint32x4_t acc,
	uint32x4_t a, uint32x4_t b, u32 xyzw, bool issub)
{
	alignas(16) u32 accArr[4], aArr[4], bArr[4], rArr[4]{}, ovArr[4]{}, ufArr[4]{};
	vst1q_u32(accArr, acc);
	vst1q_u32(aArr, a);
	vst1q_u32(bArr, b);
	u32 sticky = 0u;
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const EeFpuModel::Accumulate r = EeFpuModel::MulAccumulate(accArr[lane], aArr[lane], bArr[lane], issub);
		rArr[lane] = r.result.bits;
		ovArr[lane] = r.result.overflow ? ~0u : 0u;
		ufArr[lane] = r.result.underflow ? ~0u : 0u;
		sticky |= ProductStickyScalar(r.product);
	}
	CommitMacGeneral(VU, dst, vld1q_u32(rArr), vld1q_u32(ovArr), vld1q_u32(ufArr), xyzw, sticky);
}

static __fi void AddSubVec(VURegs* VU, VECTOR* dst, uint32x4_t a, uint32x4_t b, u32 xyzw, bool issub)
{
	if (IsFpcrChopZero()) [[likely]]
	{
		const uint32x4_t active = vld1q_u32(kLaneMask[xyzw]);
		const uint32x4_t signBit = vdupq_n_u32(0x80000000u);
		const uint32x4_t magA = vbicq_u32(a, signBit);
		const uint32x4_t magB = vbicq_u32(b, signBit);
		const uint32x4_t expA = vshrq_n_u32(magA, 23);
		const uint32x4_t expB = vshrq_n_u32(magB, 23);
		const uint32x4_t ok = vandq_u32(AddSubValidMask(magA, expA), AddSubValidMask(magB, expB));
		if (vmaxvq_u32(vbicq_u32(active, ok)) == 0u) [[likely]]
		{
			uint32x4_t am = a;
			uint32x4_t bm = b;
			GuardMaskAddSub(am, bm, expA, expB);
			if (issub)
				bm = veorq_u32(bm, signBit);
			const uint32x4_t res = vreinterpretq_u32_f32(vaddq_f32(vreinterpretq_f32_u32(am), vreinterpretq_f32_u32(bm)));
			CommitMacNoOvUf(VU, dst, res, active, xyzw, 0u);
			return;
		}
	}
	AddSubScalarFallback(VU, dst, a, b, xyzw, issub);
}

static __fi void MulVec(VURegs* VU, VECTOR* dst, uint32x4_t a, uint32x4_t b, u32 xyzw)
{
	if (IsFpcrChopZero()) [[likely]]
	{
		const uint32x4_t active = vld1q_u32(kLaneMask[xyzw]);
		if (vmaxvq_u32(vbicq_u32(active, MulValidMask(a, b))) == 0u) [[likely]]
		{
			const uint32x4_t res = GuardedMulCore(a, b, active);
			CommitMacNoOvUf(VU, dst, res, active, xyzw, 0u);
			return;
		}
	}
	MulScalarFallback(VU, dst, a, b, xyzw);
}

static __fi void MaddSubVec(VURegs* VU, VECTOR* dst, uint32x4_t acc,
	uint32x4_t a, uint32x4_t b, u32 xyzw, bool issub)
{
	if (IsFpcrChopZero()) [[likely]]
	{
		const uint32x4_t active = vld1q_u32(kLaneMask[xyzw]);
		const uint32x4_t signBit = vdupq_n_u32(0x80000000u);
		const uint32x4_t magAcc = vbicq_u32(acc, signBit);
		const uint32x4_t expAcc = vshrq_n_u32(magAcc, 23);
		const uint32x4_t ok = vandq_u32(MulValidMask(a, b), AddSubValidMask(magAcc, expAcc));
		if (vmaxvq_u32(vbicq_u32(active, ok)) == 0u) [[likely]]
		{
			const uint32x4_t prod = GuardedMulCore(a, b, active);

			const uint32x4_t w = vandq_u32(active, vld1q_u32(kMacWeightZ));
			const uint32x4_t pS = vreinterpretq_u32_s32(vcltzq_s32(vreinterpretq_s32_u32(prod)));
			const uint32x4_t pMag = vbicq_u32(prod, signBit);
			const uint32x4_t pZ = vceqzq_u32(pMag);
			const u32 pm = vaddvq_u32(vorrq_u32(vandq_u32(pZ, w), vshlq_n_u32(vandq_u32(pS, w), 4)));
			const u32 extraSticky = ((pm & 0x000Fu) ? 0x1u : 0u) | ((pm & 0x00F0u) ? 0x2u : 0u);

			uint32x4_t accM = acc;
			uint32x4_t prodM = prod;
			const uint32x4_t expProd = vshrq_n_u32(pMag, 23);
			GuardMaskAddSub(accM, prodM, expAcc, expProd);
			if (issub)
				prodM = veorq_u32(prodM, signBit);
			const uint32x4_t res = vreinterpretq_u32_f32(vaddq_f32(vreinterpretq_f32_u32(accM), vreinterpretq_f32_u32(prodM)));
			CommitMacNoOvUf(VU, dst, res, active, xyzw, extraSticky);
			return;
		}
	}
	MaddSubScalarFallback(VU, dst, acc, a, b, xyzw, issub);
}

static __fi u32 PackMacGeneral(VECTOR* dst, uint32x4_t val,
	uint32x4_t ovMask, uint32x4_t ufMask, u32 xyzw, u32 extraSticky)
{
	const uint32x4_t active = vld1q_u32(kLaneMask[xyzw]);
	const uint32x4_t outVal = vorrq_u32(val, vshrq_n_u32(ovMask, 1));
	if (dst)
		StoreMasked(dst->UL, outVal, xyzw);

	const uint32x4_t uf = vbicq_u32(ufMask, ovMask);
	const uint32x4_t signMask = vreinterpretq_u32_s32(vcltzq_s32(vreinterpretq_s32_u32(val)));
	const uint32x4_t zeroVal = vceqzq_u32(vbicq_u32(val, vdupq_n_u32(0x80000000u)));
	const uint32x4_t zMask = vbicq_u32(vorrq_u32(uf, zeroVal), ovMask);

	const uint32x4_t w = vandq_u32(active, vld1q_u32(kMacWeightZ));
	uint32x4_t bits = vandq_u32(zMask, w);
	bits = vorrq_u32(bits, vshlq_n_u32(vandq_u32(signMask, w), 4));
	bits = vorrq_u32(bits, vshlq_n_u32(vandq_u32(uf, w), 8));
	bits = vorrq_u32(bits, vshlq_n_u32(vandq_u32(ovMask, w), 12));
	return (extraSticky << 16) | vaddvq_u32(bits);
}

static __fi u32 PackMacNoOvUf(VECTOR* dst, uint32x4_t val,
	uint32x4_t active, u32 xyzw, u32 extraSticky)
{
	if (dst)
		StoreMasked(dst->UL, val, xyzw);

	const uint32x4_t w = vandq_u32(active, vld1q_u32(kMacWeightZ));
	const uint32x4_t sMask = vreinterpretq_u32_s32(vcltzq_s32(vreinterpretq_s32_u32(val)));
	const uint32x4_t zMask = vceqzq_u32(vbicq_u32(val, vdupq_n_u32(0x80000000u)));
	const uint32x4_t bits = vorrq_u32(vandq_u32(zMask, w), vshlq_n_u32(vandq_u32(sMask, w), 4));
	return (extraSticky << 16) | vaddvq_u32(bits);
}

template <bool NeedFlags>
static __noinline u32 AddSubScalarRet(VECTOR* dst, uint32x4_t a, uint32x4_t b, u32 xyzw, bool issub)
{
	alignas(16) u32 aArr[4], bArr[4], rArr[4]{}, ovArr[4]{}, ufArr[4]{};
	vst1q_u32(aArr, a);
	vst1q_u32(bArr, b);
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const EeFpuModel::Result r = EeFpuModel::AddSub(aArr[lane], bArr[lane], issub);
		rArr[lane] = r.bits;
		ovArr[lane] = r.overflow ? ~0u : 0u;
		ufArr[lane] = r.underflow ? ~0u : 0u;
	}
	const uint32x4_t rv = vld1q_u32(rArr);
	const uint32x4_t ov = vld1q_u32(ovArr);
	if constexpr (!NeedFlags)
	{
		if (dst)
			StoreMasked(dst->UL, vorrq_u32(rv, vshrq_n_u32(ov, 1)), xyzw);
		return 0u;
	}
	else
	{
		return PackMacGeneral(dst, rv, ov, vld1q_u32(ufArr), xyzw, 0u);
	}
}

template <bool NeedFlags>
static __noinline u32 MulScalarRet(VECTOR* dst, uint32x4_t a, uint32x4_t b, u32 xyzw)
{
	alignas(16) u32 aArr[4], bArr[4], rArr[4]{}, ovArr[4]{}, ufArr[4]{};
	vst1q_u32(aArr, a);
	vst1q_u32(bArr, b);
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const EeFpuModel::Result r = EeFpuModel::Mul(aArr[lane], bArr[lane]);
		rArr[lane] = r.bits;
		ovArr[lane] = r.overflow ? ~0u : 0u;
		ufArr[lane] = r.underflow ? ~0u : 0u;
	}
	const uint32x4_t rv = vld1q_u32(rArr);
	const uint32x4_t ov = vld1q_u32(ovArr);
	if constexpr (!NeedFlags)
	{
		if (dst)
			StoreMasked(dst->UL, vorrq_u32(rv, vshrq_n_u32(ov, 1)), xyzw);
		return 0u;
	}
	else
	{
		return PackMacGeneral(dst, rv, ov, vld1q_u32(ufArr), xyzw, 0u);
	}
}

template <bool NeedFlags>
static __noinline u32 MaddSubScalarRet(VECTOR* dst, uint32x4_t acc,
	uint32x4_t a, uint32x4_t b, u32 xyzw, bool issub)
{
	alignas(16) u32 accArr[4], aArr[4], bArr[4], rArr[4]{}, ovArr[4]{}, ufArr[4]{};
	vst1q_u32(accArr, acc);
	vst1q_u32(aArr, a);
	vst1q_u32(bArr, b);
	u32 sticky = 0u;
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const EeFpuModel::Accumulate r = EeFpuModel::MulAccumulate(accArr[lane], aArr[lane], bArr[lane], issub);
		rArr[lane] = r.result.bits;
		ovArr[lane] = r.result.overflow ? ~0u : 0u;
		ufArr[lane] = r.result.underflow ? ~0u : 0u;
		if constexpr (NeedFlags)
			sticky |= ProductStickyScalar(r.product);
	}
	const uint32x4_t rv = vld1q_u32(rArr);
	const uint32x4_t ov = vld1q_u32(ovArr);
	if constexpr (!NeedFlags)
	{
		if (dst)
			StoreMasked(dst->UL, vorrq_u32(rv, vshrq_n_u32(ov, 1)), xyzw);
		return 0u;
	}
	else
	{
		return PackMacGeneral(dst, rv, ov, vld1q_u32(ufArr), xyzw, sticky);
	}
}

template <bool NeedFlags>
static __fi u32 AddSubVecChop(VECTOR* dst, uint32x4_t a, uint32x4_t b, u32 xyzw, bool issub)
{
	const uint32x4_t active = vld1q_u32(kLaneMask[xyzw]);
	const uint32x4_t signBit = vdupq_n_u32(0x80000000u);
	const uint32x4_t magA = vbicq_u32(a, signBit);
	const uint32x4_t magB = vbicq_u32(b, signBit);
	const uint32x4_t expA = vshrq_n_u32(magA, 23);
	const uint32x4_t expB = vshrq_n_u32(magB, 23);
	const uint32x4_t ok = vandq_u32(AddSubValidMask(magA, expA), AddSubValidMask(magB, expB));
	if (vmaxvq_u32(vbicq_u32(active, ok)) == 0u) [[likely]]
	{
		uint32x4_t am = a;
		uint32x4_t bm = b;
		GuardMaskAddSub(am, bm, expA, expB);
		if (issub)
			bm = veorq_u32(bm, signBit);
		const uint32x4_t res = vreinterpretq_u32_f32(vaddq_f32(vreinterpretq_f32_u32(am), vreinterpretq_f32_u32(bm)));
		if constexpr (!NeedFlags)
		{
			if (dst)
				StoreMasked(dst->UL, res, xyzw);
			return 0u;
		}
		else
		{
			return PackMacNoOvUf(dst, res, active, xyzw, 0u);
		}
	}
	return AddSubScalarRet<NeedFlags>(dst, a, b, xyzw, issub);
}

template <bool NeedFlags>
static __fi u32 MulVecChop(VECTOR* dst, uint32x4_t a, uint32x4_t b, u32 xyzw)
{
	const uint32x4_t active = vld1q_u32(kLaneMask[xyzw]);
	if (vmaxvq_u32(vbicq_u32(active, MulValidMask(a, b))) == 0u) [[likely]]
	{
		const uint32x4_t res = GuardedMulCore(a, b, active);
		if constexpr (!NeedFlags)
		{
			if (dst)
				StoreMasked(dst->UL, res, xyzw);
			return 0u;
		}
		else
		{
			return PackMacNoOvUf(dst, res, active, xyzw, 0u);
		}
	}
	return MulScalarRet<NeedFlags>(dst, a, b, xyzw);
}

template <bool NeedFlags>
static __fi u32 MaddSubVecChop(VECTOR* dst, uint32x4_t acc,
	uint32x4_t a, uint32x4_t b, u32 xyzw, bool issub)
{
	const uint32x4_t active = vld1q_u32(kLaneMask[xyzw]);
	const uint32x4_t signBit = vdupq_n_u32(0x80000000u);
	const uint32x4_t magAcc = vbicq_u32(acc, signBit);
	const uint32x4_t expAcc = vshrq_n_u32(magAcc, 23);
	const uint32x4_t ok = vandq_u32(MulValidMask(a, b), AddSubValidMask(magAcc, expAcc));
	if (vmaxvq_u32(vbicq_u32(active, ok)) == 0u) [[likely]]
	{
		const uint32x4_t prod = GuardedMulCore(a, b, active);
		const uint32x4_t pMag = vbicq_u32(prod, signBit);
		u32 extraSticky = 0u;
		if constexpr (NeedFlags)
		{
			const uint32x4_t w = vandq_u32(active, vld1q_u32(kMacWeightZ));
			const uint32x4_t pS = vreinterpretq_u32_s32(vcltzq_s32(vreinterpretq_s32_u32(prod)));
			const uint32x4_t pZ = vceqzq_u32(pMag);
			const u32 pm = vaddvq_u32(vorrq_u32(vandq_u32(pZ, w), vshlq_n_u32(vandq_u32(pS, w), 4)));
			extraSticky = ((pm & 0x000Fu) ? 0x1u : 0u) | ((pm & 0x00F0u) ? 0x2u : 0u);
		}
		uint32x4_t accM = acc;
		uint32x4_t prodM = prod;
		const uint32x4_t expProd = vshrq_n_u32(pMag, 23);
		GuardMaskAddSub(accM, prodM, expAcc, expProd);
		if (issub)
			prodM = veorq_u32(prodM, signBit);
		const uint32x4_t res = vreinterpretq_u32_f32(vaddq_f32(vreinterpretq_f32_u32(accM), vreinterpretq_f32_u32(prodM)));
		if constexpr (!NeedFlags)
		{
			if (dst)
				StoreMasked(dst->UL, res, xyzw);
			return 0u;
		}
		else
		{
			return PackMacNoOvUf(dst, res, active, xyzw, extraSticky);
		}
	}
	return MaddSubScalarRet<NeedFlags>(dst, acc, a, b, xyzw, issub);
}

#else

static __fi u32 PackLaneMac(u32 bits, bool ov, bool uf, int lane)
{
	const u32 shift = static_cast<u32>(3 - lane);
	const u32 sign = (bits >> 31) & 1u;
	if (ov)
		return (1u << (12u + shift)) | (sign << (4u + shift));
	if (uf)
		return (1u << (8u + shift)) | (1u << shift) | (sign << (4u + shift));
	const u32 z = ((bits & 0x7FFFFFFFu) == 0u) ? 1u : 0u;
	return (z << shift) | (sign << (4u + shift));
}

#endif // VU_NEON_INTERP
} // namespace detail

// --- Tier 1 exact ops ---

static __fi void Abs(VECTOR* dst, const VECTOR& fs, u32 xyzw)
{
#if VU_NEON_INTERP
	const uint32x4_t res = vbicq_u32(vld1q_u32(fs.UL), vdupq_n_u32(0x80000000u));
	detail::StoreMasked(dst->UL, res, xyzw);
#else
	if (xyzw & 8u) dst->UL[0] = fs.UL[0] & 0x7FFFFFFFu;
	if (xyzw & 4u) dst->UL[1] = fs.UL[1] & 0x7FFFFFFFu;
	if (xyzw & 2u) dst->UL[2] = fs.UL[2] & 0x7FFFFFFFu;
	if (xyzw & 1u) dst->UL[3] = fs.UL[3] & 0x7FFFFFFFu;
#endif
}

static __fi void Max(VECTOR* dst, const VECTOR& fs, const VECTOR& ft, u32 xyzw)
{
#if VU_NEON_INTERP
	const int32x4_t sa = vld1q_s32(fs.SL);
	const int32x4_t sb = vld1q_s32(ft.SL);
	const uint32x4_t bothNeg = vreinterpretq_u32_s32(vcltzq_s32(vandq_s32(sa, sb)));
	const uint32x4_t res = vreinterpretq_u32_s32(vbslq_s32(bothNeg, vminq_s32(sa, sb), vmaxq_s32(sa, sb)));
	detail::StoreMasked(dst->UL, res, xyzw);
#else
	if (xyzw & 8u) dst->UL[0] = detail::FpMaxScalar(fs.UL[0], ft.UL[0]);
	if (xyzw & 4u) dst->UL[1] = detail::FpMaxScalar(fs.UL[1], ft.UL[1]);
	if (xyzw & 2u) dst->UL[2] = detail::FpMaxScalar(fs.UL[2], ft.UL[2]);
	if (xyzw & 1u) dst->UL[3] = detail::FpMaxScalar(fs.UL[3], ft.UL[3]);
#endif
}

static __fi void MaxBroadcast(VECTOR* dst, const VECTOR& fs, u32 bc, u32 xyzw)
{
#if VU_NEON_INTERP
	const int32x4_t sa = vld1q_s32(fs.SL);
	const int32x4_t sb = vdupq_n_s32(static_cast<s32>(bc));
	const uint32x4_t bothNeg = vreinterpretq_u32_s32(vcltzq_s32(vandq_s32(sa, sb)));
	const uint32x4_t res = vreinterpretq_u32_s32(vbslq_s32(bothNeg, vminq_s32(sa, sb), vmaxq_s32(sa, sb)));
	detail::StoreMasked(dst->UL, res, xyzw);
#else
	if (xyzw & 8u) dst->UL[0] = detail::FpMaxScalar(fs.UL[0], bc);
	if (xyzw & 4u) dst->UL[1] = detail::FpMaxScalar(fs.UL[1], bc);
	if (xyzw & 2u) dst->UL[2] = detail::FpMaxScalar(fs.UL[2], bc);
	if (xyzw & 1u) dst->UL[3] = detail::FpMaxScalar(fs.UL[3], bc);
#endif
}

static __fi void Mini(VECTOR* dst, const VECTOR& fs, const VECTOR& ft, u32 xyzw)
{
#if VU_NEON_INTERP
	const int32x4_t sa = vld1q_s32(fs.SL);
	const int32x4_t sb = vld1q_s32(ft.SL);
	const uint32x4_t bothNeg = vreinterpretq_u32_s32(vcltzq_s32(vandq_s32(sa, sb)));
	const uint32x4_t res = vreinterpretq_u32_s32(vbslq_s32(bothNeg, vmaxq_s32(sa, sb), vminq_s32(sa, sb)));
	detail::StoreMasked(dst->UL, res, xyzw);
#else
	if (xyzw & 8u) dst->UL[0] = detail::FpMinScalar(fs.UL[0], ft.UL[0]);
	if (xyzw & 4u) dst->UL[1] = detail::FpMinScalar(fs.UL[1], ft.UL[1]);
	if (xyzw & 2u) dst->UL[2] = detail::FpMinScalar(fs.UL[2], ft.UL[2]);
	if (xyzw & 1u) dst->UL[3] = detail::FpMinScalar(fs.UL[3], ft.UL[3]);
#endif
}

static __fi void MiniBroadcast(VECTOR* dst, const VECTOR& fs, u32 bc, u32 xyzw)
{
#if VU_NEON_INTERP
	const int32x4_t sa = vld1q_s32(fs.SL);
	const int32x4_t sb = vdupq_n_s32(static_cast<s32>(bc));
	const uint32x4_t bothNeg = vreinterpretq_u32_s32(vcltzq_s32(vandq_s32(sa, sb)));
	const uint32x4_t res = vreinterpretq_u32_s32(vbslq_s32(bothNeg, vmaxq_s32(sa, sb), vminq_s32(sa, sb)));
	detail::StoreMasked(dst->UL, res, xyzw);
#else
	if (xyzw & 8u) dst->UL[0] = detail::FpMinScalar(fs.UL[0], bc);
	if (xyzw & 4u) dst->UL[1] = detail::FpMinScalar(fs.UL[1], bc);
	if (xyzw & 2u) dst->UL[2] = detail::FpMinScalar(fs.UL[2], bc);
	if (xyzw & 1u) dst->UL[3] = detail::FpMinScalar(fs.UL[3], bc);
#endif
}

static __fi void Clip(VURegs* VU, const VECTOR& fs, u32 ftW)
{
#if VU_NEON_INTERP
	const s32 limit = (ftW & 0x7f800000u) ? static_cast<s32>(ftW & 0x7fffffffu) : 0x007fffff;
	const int32x4_t vLim = vdupq_n_s32(limit);
	const uint32x4_t vFs = vld1q_u32(fs.UL);
	const uint32x4_t vFsNeg = veorq_u32(vFs, vdupq_n_u32(0x80000000u));
	const uint32x4_t gtPos = vcgtq_s32(vreinterpretq_s32_u32(vFs), vLim);
	const uint32x4_t gtNeg = vcgtq_s32(vreinterpretq_s32_u32(vFsNeg), vLim);
	const uint32x4_t bits = vorrq_u32(
		vandq_u32(gtPos, vld1q_u32(detail::kClipWeightPos)),
		vandq_u32(gtNeg, vld1q_u32(detail::kClipWeightNeg)));
	VU->clipflag = ((VU->clipflag << 6) | vaddvq_u32(bits)) & 0xFFFFFFu;
#else
	s32 value = static_cast<s32>(ftW);
	value = (value & 0x7f800000) ? (value & 0x7fffffff) : 0x007fffff;
	VU->clipflag <<= 6;
	if (static_cast<s32>(fs.i.x) > value) VU->clipflag |= 0x01u;
	if (static_cast<s32>(fs.i.x ^ 0x80000000u) > value) VU->clipflag |= 0x02u;
	if (static_cast<s32>(fs.i.y) > value) VU->clipflag |= 0x04u;
	if (static_cast<s32>(fs.i.y ^ 0x80000000u) > value) VU->clipflag |= 0x08u;
	if (static_cast<s32>(fs.i.z) > value) VU->clipflag |= 0x10u;
	if (static_cast<s32>(fs.i.z ^ 0x80000000u) > value) VU->clipflag |= 0x20u;
	VU->clipflag &= 0xFFFFFFu;
#endif
}

template <u32 Offset>
static __fi void Ftoi(VECTOR* dst, const VECTOR& fs, u32 xyzw)
{
#if VU_NEON_INTERP
	float32x4_t fv = vld1q_f32(fs.F);
	if constexpr (Offset != 0)
		fv = vmulq_f32(fv, vdupq_n_f32(std::bit_cast<float>(0x3f800000u + (Offset << 23))));
	const uint32x4_t uv = vreinterpretq_u32_f32(fv);
	const uint32x4_t ge = vcgeq_u32(vandq_u32(uv, vdupq_n_u32(0x7f800000u)), vdupq_n_u32(0x4f000000u));
	const uint32x4_t signMask = vreinterpretq_u32_s32(vcltzq_s32(vreinterpretq_s32_u32(uv)));
	const uint32x4_t sat = veorq_u32(vdupq_n_u32(0x7fffffffu), signMask);
	const uint32x4_t cvt = vreinterpretq_u32_s32(vcvtq_s32_f32(fv));
	detail::StoreMasked(dst->UL, vbslq_u32(ge, sat, cvt), xyzw);
#else
	if (xyzw & 8u) dst->UL[0] = detail::FloatToIntScalar<Offset>(fs.UL[0]);
	if (xyzw & 4u) dst->UL[1] = detail::FloatToIntScalar<Offset>(fs.UL[1]);
	if (xyzw & 2u) dst->UL[2] = detail::FloatToIntScalar<Offset>(fs.UL[2]);
	if (xyzw & 1u) dst->UL[3] = detail::FloatToIntScalar<Offset>(fs.UL[3]);
#endif
}

template <u32 Offset>
static __fi void Itof(VECTOR* dst, const VECTOR& fs, u32 xyzw)
{
#if VU_NEON_INTERP
	float32x4_t fv = vcvtq_f32_s32(vld1q_s32(fs.SL));
	if constexpr (Offset != 0)
		fv = vmulq_f32(fv, vdupq_n_f32(std::bit_cast<float>(0x3f800000u - (Offset << 23))));
	detail::StoreMasked(dst->UL, vreinterpretq_u32_f32(fv), xyzw);
#else
	if (xyzw & 8u) dst->UL[0] = detail::IntToFloatScalar<Offset>(fs.UL[0]);
	if (xyzw & 4u) dst->UL[1] = detail::IntToFloatScalar<Offset>(fs.UL[1]);
	if (xyzw & 2u) dst->UL[2] = detail::IntToFloatScalar<Offset>(fs.UL[2]);
	if (xyzw & 1u) dst->UL[3] = detail::IntToFloatScalar<Offset>(fs.UL[3]);
#endif
}

static __fi void Move(VECTOR* dst, const VECTOR& fs, u32 xyzw)
{
#if VU_NEON_INTERP
	detail::StoreMasked(dst->UL, vld1q_u32(fs.UL), xyzw);
#else
	if (xyzw & 8u) dst->UL[0] = fs.UL[0];
	if (xyzw & 4u) dst->UL[1] = fs.UL[1];
	if (xyzw & 2u) dst->UL[2] = fs.UL[2];
	if (xyzw & 1u) dst->UL[3] = fs.UL[3];
#endif
}

static __fi void Mr32(VECTOR* dst, const VECTOR& fs, u32 xyzw)
{
#if VU_NEON_INTERP
	const uint32x4_t v = vld1q_u32(fs.UL);
	detail::StoreMasked(dst->UL, vextq_u32(v, v, 1), xyzw);
#else
	const u32 tx = fs.UL[0];
	if (xyzw & 8u) dst->UL[0] = fs.UL[1];
	if (xyzw & 4u) dst->UL[1] = fs.UL[2];
	if (xyzw & 2u) dst->UL[2] = fs.UL[3];
	if (xyzw & 1u) dst->UL[3] = tx;
#endif
}

static __fi void LoadQuad(VECTOR* dst, const u32* src, u32 xyzw)
{
#if VU_NEON_INTERP
	detail::StoreMasked(dst->UL, vld1q_u32(src), xyzw);
#else
	if (xyzw & 8u) dst->UL[0] = src[0];
	if (xyzw & 4u) dst->UL[1] = src[1];
	if (xyzw & 2u) dst->UL[2] = src[2];
	if (xyzw & 1u) dst->UL[3] = src[3];
#endif
}

static __fi void StoreQuad(u32* dst, const VECTOR& src, u32 xyzw)
{
#if VU_NEON_INTERP
	detail::StoreMasked(dst, vld1q_u32(src.UL), xyzw);
#else
	if (xyzw & 8u) dst[0] = src.UL[0];
	if (xyzw & 4u) dst[1] = src.UL[1];
	if (xyzw & 2u) dst[2] = src.UL[2];
	if (xyzw & 1u) dst[3] = src.UL[3];
#endif
}

// --- Tier 2 guarded FMAC ops ---

static __fi void AddSub(VURegs* VU, VECTOR* dst, const VECTOR& fs, const VECTOR& ft, u32 xyzw, bool issub)
{
#if VU_NEON_INTERP
	detail::AddSubVec(VU, dst, vld1q_u32(fs.UL), vld1q_u32(ft.UL), xyzw, issub);
#else
	if (xyzw & 8u) { const auto r = EeFpuModel::AddSub(fs.i.x, ft.i.x, issub); dst->i.x = VU_MACx_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACx_CLEAR(VU);
	if (xyzw & 4u) { const auto r = EeFpuModel::AddSub(fs.i.y, ft.i.y, issub); dst->i.y = VU_MACy_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACy_CLEAR(VU);
	if (xyzw & 2u) { const auto r = EeFpuModel::AddSub(fs.i.z, ft.i.z, issub); dst->i.z = VU_MACz_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACz_CLEAR(VU);
	if (xyzw & 1u) { const auto r = EeFpuModel::AddSub(fs.i.w, ft.i.w, issub); dst->i.w = VU_MACw_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACw_CLEAR(VU);
	VU_STAT_UPDATE(VU, 0u);
#endif
}

static __fi void AddSubBroadcast(VURegs* VU, VECTOR* dst, const VECTOR& fs, u32 bc, u32 xyzw, bool issub)
{
#if VU_NEON_INTERP
	detail::AddSubVec(VU, dst, vld1q_u32(fs.UL), vdupq_n_u32(bc), xyzw, issub);
#else
	if (xyzw & 8u) { const auto r = EeFpuModel::AddSub(fs.i.x, bc, issub); dst->i.x = VU_MACx_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACx_CLEAR(VU);
	if (xyzw & 4u) { const auto r = EeFpuModel::AddSub(fs.i.y, bc, issub); dst->i.y = VU_MACy_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACy_CLEAR(VU);
	if (xyzw & 2u) { const auto r = EeFpuModel::AddSub(fs.i.z, bc, issub); dst->i.z = VU_MACz_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACz_CLEAR(VU);
	if (xyzw & 1u) { const auto r = EeFpuModel::AddSub(fs.i.w, bc, issub); dst->i.w = VU_MACw_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACw_CLEAR(VU);
	VU_STAT_UPDATE(VU, 0u);
#endif
}

static __fi void Mul(VURegs* VU, VECTOR* dst, const VECTOR& fs, const VECTOR& ft, u32 xyzw)
{
#if VU_NEON_INTERP
	detail::MulVec(VU, dst, vld1q_u32(fs.UL), vld1q_u32(ft.UL), xyzw);
#else
	if (xyzw & 8u) { const auto r = EeFpuModel::Mul(fs.i.x, ft.i.x); dst->i.x = VU_MACx_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACx_CLEAR(VU);
	if (xyzw & 4u) { const auto r = EeFpuModel::Mul(fs.i.y, ft.i.y); dst->i.y = VU_MACy_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACy_CLEAR(VU);
	if (xyzw & 2u) { const auto r = EeFpuModel::Mul(fs.i.z, ft.i.z); dst->i.z = VU_MACz_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACz_CLEAR(VU);
	if (xyzw & 1u) { const auto r = EeFpuModel::Mul(fs.i.w, ft.i.w); dst->i.w = VU_MACw_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACw_CLEAR(VU);
	VU_STAT_UPDATE(VU, 0u);
#endif
}

static __fi void MulBroadcast(VURegs* VU, VECTOR* dst, const VECTOR& fs, u32 bc, u32 xyzw)
{
#if VU_NEON_INTERP
	detail::MulVec(VU, dst, vld1q_u32(fs.UL), vdupq_n_u32(bc), xyzw);
#else
	if (xyzw & 8u) { const auto r = EeFpuModel::Mul(fs.i.x, bc); dst->i.x = VU_MACx_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACx_CLEAR(VU);
	if (xyzw & 4u) { const auto r = EeFpuModel::Mul(fs.i.y, bc); dst->i.y = VU_MACy_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACy_CLEAR(VU);
	if (xyzw & 2u) { const auto r = EeFpuModel::Mul(fs.i.z, bc); dst->i.z = VU_MACz_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACz_CLEAR(VU);
	if (xyzw & 1u) { const auto r = EeFpuModel::Mul(fs.i.w, bc); dst->i.w = VU_MACw_UPDATE(VU, r.bits, r.overflow, r.underflow); } else VU_MACw_CLEAR(VU);
	VU_STAT_UPDATE(VU, 0u);
#endif
}

static __fi void MaddSub(VURegs* VU, VECTOR* dst, const VECTOR& acc, const VECTOR& fs, const VECTOR& ft, u32 xyzw, bool issub)
{
#if VU_NEON_INTERP
	detail::MaddSubVec(VU, dst, vld1q_u32(acc.UL), vld1q_u32(fs.UL), vld1q_u32(ft.UL), xyzw, issub);
#else
	u32 sticky = 0u;
	if (xyzw & 8u) { const auto r = EeFpuModel::MulAccumulate(acc.i.x, fs.i.x, ft.i.x, issub); dst->i.x = VU_MACx_UPDATE(VU, r.result.bits, r.result.overflow, r.result.underflow); sticky |= detail::ProductStickyScalar(r.product); } else VU_MACx_CLEAR(VU);
	if (xyzw & 4u) { const auto r = EeFpuModel::MulAccumulate(acc.i.y, fs.i.y, ft.i.y, issub); dst->i.y = VU_MACy_UPDATE(VU, r.result.bits, r.result.overflow, r.result.underflow); sticky |= detail::ProductStickyScalar(r.product); } else VU_MACy_CLEAR(VU);
	if (xyzw & 2u) { const auto r = EeFpuModel::MulAccumulate(acc.i.z, fs.i.z, ft.i.z, issub); dst->i.z = VU_MACz_UPDATE(VU, r.result.bits, r.result.overflow, r.result.underflow); sticky |= detail::ProductStickyScalar(r.product); } else VU_MACz_CLEAR(VU);
	if (xyzw & 1u) { const auto r = EeFpuModel::MulAccumulate(acc.i.w, fs.i.w, ft.i.w, issub); dst->i.w = VU_MACw_UPDATE(VU, r.result.bits, r.result.overflow, r.result.underflow); sticky |= detail::ProductStickyScalar(r.product); } else VU_MACw_CLEAR(VU);
	VU_STAT_UPDATE(VU, sticky);
#endif
}

static __fi void MaddSubBroadcast(VURegs* VU, VECTOR* dst, const VECTOR& acc, const VECTOR& fs, u32 bc, u32 xyzw, bool issub)
{
#if VU_NEON_INTERP
	detail::MaddSubVec(VU, dst, vld1q_u32(acc.UL), vld1q_u32(fs.UL), vdupq_n_u32(bc), xyzw, issub);
#else
	u32 sticky = 0u;
	if (xyzw & 8u) { const auto r = EeFpuModel::MulAccumulate(acc.i.x, fs.i.x, bc, issub); dst->i.x = VU_MACx_UPDATE(VU, r.result.bits, r.result.overflow, r.result.underflow); sticky |= detail::ProductStickyScalar(r.product); } else VU_MACx_CLEAR(VU);
	if (xyzw & 4u) { const auto r = EeFpuModel::MulAccumulate(acc.i.y, fs.i.y, bc, issub); dst->i.y = VU_MACy_UPDATE(VU, r.result.bits, r.result.overflow, r.result.underflow); sticky |= detail::ProductStickyScalar(r.product); } else VU_MACy_CLEAR(VU);
	if (xyzw & 2u) { const auto r = EeFpuModel::MulAccumulate(acc.i.z, fs.i.z, bc, issub); dst->i.z = VU_MACz_UPDATE(VU, r.result.bits, r.result.overflow, r.result.underflow); sticky |= detail::ProductStickyScalar(r.product); } else VU_MACz_CLEAR(VU);
	if (xyzw & 1u) { const auto r = EeFpuModel::MulAccumulate(acc.i.w, fs.i.w, bc, issub); dst->i.w = VU_MACw_UPDATE(VU, r.result.bits, r.result.overflow, r.result.underflow); sticky |= detail::ProductStickyScalar(r.product); } else VU_MACw_CLEAR(VU);
	VU_STAT_UPDATE(VU, sticky);
#endif
}

static __fi void OpMula(VURegs* VU, const VECTOR& fs, const VECTOR& ft, u32 xyzw)
{
#if VU_NEON_INTERP
	const uint32x4_t fsRot = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(vld1q_u32(fs.UL)), vld1q_u8(detail::kOpRotFs)));
	const uint32x4_t ftRot = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(vld1q_u32(ft.UL)), vld1q_u8(detail::kOpRotFt)));
	detail::MulVec(VU, &VU->ACC, fsRot, ftRot, xyzw);
#else
	VECTOR fsRot, ftRot;
	fsRot.UL[0] = fs.UL[1]; fsRot.UL[1] = fs.UL[2]; fsRot.UL[2] = fs.UL[0]; fsRot.UL[3] = fs.UL[3];
	ftRot.UL[0] = ft.UL[2]; ftRot.UL[1] = ft.UL[0]; ftRot.UL[2] = ft.UL[1]; ftRot.UL[3] = 0u;
	Mul(VU, &VU->ACC, fsRot, ftRot, xyzw);
#endif
}

static __fi void OpMsub(VURegs* VU, VECTOR* dst, const VECTOR& acc, const VECTOR& fs, const VECTOR& ft, u32 xyzw)
{
#if VU_NEON_INTERP
	const uint32x4_t fsRot = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(vld1q_u32(fs.UL)), vld1q_u8(detail::kOpRotFs)));
	const uint32x4_t ftRot = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(vld1q_u32(ft.UL)), vld1q_u8(detail::kOpRotFt)));
	detail::MaddSubVec(VU, dst, vld1q_u32(acc.UL), fsRot, ftRot, xyzw, true);
#else
	VECTOR fsRot, ftRot;
	fsRot.UL[0] = fs.UL[1]; fsRot.UL[1] = fs.UL[2]; fsRot.UL[2] = fs.UL[0]; fsRot.UL[3] = fs.UL[3];
	ftRot.UL[0] = ft.UL[2]; ftRot.UL[1] = ft.UL[0]; ftRot.UL[2] = ft.UL[1]; ftRot.UL[3] = 0u;
	MaddSub(VU, dst, acc, fsRot, ftRot, xyzw, true);
#endif
}

// --- Cached-interpreter helpers (caller guarantees FPCR chop-to-zero on ARM64) ---

static __fi bool IsHostChopZero()
{
#if VU_NEON_INTERP
	return detail::IsFpcrChopZero();
#else
	return true;
#endif
}

static __fi u32 ClipBits(const VECTOR& fs, u32 ftW)
{
#if VU_NEON_INTERP
	const s32 limit = (ftW & 0x7f800000u) ? static_cast<s32>(ftW & 0x7fffffffu) : 0x007fffff;
	const int32x4_t vLim = vdupq_n_s32(limit);
	const uint32x4_t vFs = vld1q_u32(fs.UL);
	const uint32x4_t vFsNeg = veorq_u32(vFs, vdupq_n_u32(0x80000000u));
	const uint32x4_t gtPos = vcgtq_s32(vreinterpretq_s32_u32(vFs), vLim);
	const uint32x4_t gtNeg = vcgtq_s32(vreinterpretq_s32_u32(vFsNeg), vLim);
	const uint32x4_t bits = vorrq_u32(
		vandq_u32(gtPos, vld1q_u32(detail::kClipWeightPos)),
		vandq_u32(gtNeg, vld1q_u32(detail::kClipWeightNeg)));
	return vaddvq_u32(bits);
#else
	s32 value = static_cast<s32>(ftW);
	value = (value & 0x7f800000) ? (value & 0x7fffffff) : 0x007fffff;
	u32 bits = 0u;
	if (static_cast<s32>(fs.i.x) > value) bits |= 0x01u;
	if (static_cast<s32>(fs.i.x ^ 0x80000000u) > value) bits |= 0x02u;
	if (static_cast<s32>(fs.i.y) > value) bits |= 0x04u;
	if (static_cast<s32>(fs.i.y ^ 0x80000000u) > value) bits |= 0x08u;
	if (static_cast<s32>(fs.i.z) > value) bits |= 0x10u;
	if (static_cast<s32>(fs.i.z ^ 0x80000000u) > value) bits |= 0x20u;
	return bits;
#endif
}

template <bool NeedFlags>
static __fi u32 AddSubChop(VECTOR* dst, const VECTOR& fs, const VECTOR& ft, u32 xyzw, bool issub)
{
#if VU_NEON_INTERP
	return detail::AddSubVecChop<NeedFlags>(dst, vld1q_u32(fs.UL), vld1q_u32(ft.UL), xyzw, issub);
#else
	u32 mac = 0u;
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const auto r = EeFpuModel::AddSub(fs.UL[lane], ft.UL[lane], issub);
		if (dst)
			dst->UL[lane] = r.overflow ? (r.bits | 0x7FFFFFFFu) : r.bits;
		if constexpr (NeedFlags)
			mac |= detail::PackLaneMac(r.bits, r.overflow, r.underflow, lane);
	}
	return mac;
#endif
}

template <bool NeedFlags>
static __fi u32 AddSubBroadcastChop(VECTOR* dst, const VECTOR& fs, u32 bc, u32 xyzw, bool issub)
{
#if VU_NEON_INTERP
	return detail::AddSubVecChop<NeedFlags>(dst, vld1q_u32(fs.UL), vdupq_n_u32(bc), xyzw, issub);
#else
	u32 mac = 0u;
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const auto r = EeFpuModel::AddSub(fs.UL[lane], bc, issub);
		if (dst)
			dst->UL[lane] = r.overflow ? (r.bits | 0x7FFFFFFFu) : r.bits;
		if constexpr (NeedFlags)
			mac |= detail::PackLaneMac(r.bits, r.overflow, r.underflow, lane);
	}
	return mac;
#endif
}

template <bool NeedFlags>
static __fi u32 MulChop(VECTOR* dst, const VECTOR& fs, const VECTOR& ft, u32 xyzw)
{
#if VU_NEON_INTERP
	return detail::MulVecChop<NeedFlags>(dst, vld1q_u32(fs.UL), vld1q_u32(ft.UL), xyzw);
#else
	u32 mac = 0u;
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const auto r = EeFpuModel::Mul(fs.UL[lane], ft.UL[lane]);
		if (dst)
			dst->UL[lane] = r.overflow ? (r.bits | 0x7FFFFFFFu) : r.bits;
		if constexpr (NeedFlags)
			mac |= detail::PackLaneMac(r.bits, r.overflow, r.underflow, lane);
	}
	return mac;
#endif
}

template <bool NeedFlags>
static __fi u32 MulBroadcastChop(VECTOR* dst, const VECTOR& fs, u32 bc, u32 xyzw)
{
#if VU_NEON_INTERP
	return detail::MulVecChop<NeedFlags>(dst, vld1q_u32(fs.UL), vdupq_n_u32(bc), xyzw);
#else
	u32 mac = 0u;
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const auto r = EeFpuModel::Mul(fs.UL[lane], bc);
		if (dst)
			dst->UL[lane] = r.overflow ? (r.bits | 0x7FFFFFFFu) : r.bits;
		if constexpr (NeedFlags)
			mac |= detail::PackLaneMac(r.bits, r.overflow, r.underflow, lane);
	}
	return mac;
#endif
}

template <bool NeedFlags>
static __fi u32 MaddSubChop(VECTOR* dst, const VECTOR& acc, const VECTOR& fs, const VECTOR& ft, u32 xyzw, bool issub)
{
#if VU_NEON_INTERP
	return detail::MaddSubVecChop<NeedFlags>(dst, vld1q_u32(acc.UL), vld1q_u32(fs.UL), vld1q_u32(ft.UL), xyzw, issub);
#else
	u32 mac = 0u, sticky = 0u;
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const auto r = EeFpuModel::MulAccumulate(acc.UL[lane], fs.UL[lane], ft.UL[lane], issub);
		if (dst)
			dst->UL[lane] = r.result.overflow ? (r.result.bits | 0x7FFFFFFFu) : r.result.bits;
		if constexpr (NeedFlags)
		{
			mac |= detail::PackLaneMac(r.result.bits, r.result.overflow, r.result.underflow, lane);
			sticky |= detail::ProductStickyScalar(r.product);
		}
	}
	return (sticky << 16) | mac;
#endif
}

template <bool NeedFlags>
static __fi u32 MaddSubBroadcastChop(VECTOR* dst, const VECTOR& acc, const VECTOR& fs, u32 bc, u32 xyzw, bool issub)
{
#if VU_NEON_INTERP
	return detail::MaddSubVecChop<NeedFlags>(dst, vld1q_u32(acc.UL), vld1q_u32(fs.UL), vdupq_n_u32(bc), xyzw, issub);
#else
	u32 mac = 0u, sticky = 0u;
	for (int lane = 0; lane < 4; ++lane)
	{
		if (((xyzw >> (3 - lane)) & 1u) == 0u)
			continue;
		const auto r = EeFpuModel::MulAccumulate(acc.UL[lane], fs.UL[lane], bc, issub);
		if (dst)
			dst->UL[lane] = r.result.overflow ? (r.result.bits | 0x7FFFFFFFu) : r.result.bits;
		if constexpr (NeedFlags)
		{
			mac |= detail::PackLaneMac(r.result.bits, r.result.overflow, r.result.underflow, lane);
			sticky |= detail::ProductStickyScalar(r.product);
		}
	}
	return (sticky << 16) | mac;
#endif
}

template <bool NeedFlags>
static __fi u32 OpMulaChop(VECTOR* acc, const VECTOR& fs, const VECTOR& ft, u32 xyzw)
{
#if VU_NEON_INTERP
	const uint32x4_t fsRot = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(vld1q_u32(fs.UL)), vld1q_u8(detail::kOpRotFs)));
	const uint32x4_t ftRot = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(vld1q_u32(ft.UL)), vld1q_u8(detail::kOpRotFt)));
	return detail::MulVecChop<NeedFlags>(acc, fsRot, ftRot, xyzw);
#else
	VECTOR fsRot, ftRot;
	fsRot.UL[0] = fs.UL[1]; fsRot.UL[1] = fs.UL[2]; fsRot.UL[2] = fs.UL[0]; fsRot.UL[3] = fs.UL[3];
	ftRot.UL[0] = ft.UL[2]; ftRot.UL[1] = ft.UL[0]; ftRot.UL[2] = ft.UL[1]; ftRot.UL[3] = 0u;
	return MulChop<NeedFlags>(acc, fsRot, ftRot, xyzw);
#endif
}

template <bool NeedFlags>
static __fi u32 OpMsubChop(VECTOR* dst, const VECTOR& acc, const VECTOR& fs, const VECTOR& ft, u32 xyzw)
{
#if VU_NEON_INTERP
	const uint32x4_t fsRot = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(vld1q_u32(fs.UL)), vld1q_u8(detail::kOpRotFs)));
	const uint32x4_t ftRot = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(vld1q_u32(ft.UL)), vld1q_u8(detail::kOpRotFt)));
	return detail::MaddSubVecChop<NeedFlags>(dst, vld1q_u32(acc.UL), fsRot, ftRot, xyzw, true);
#else
	VECTOR fsRot, ftRot;
	fsRot.UL[0] = fs.UL[1]; fsRot.UL[1] = fs.UL[2]; fsRot.UL[2] = fs.UL[0]; fsRot.UL[3] = fs.UL[3];
	ftRot.UL[0] = ft.UL[2]; ftRot.UL[1] = ft.UL[0]; ftRot.UL[2] = ft.UL[1]; ftRot.UL[3] = 0u;
	return MaddSubChop<NeedFlags>(dst, acc, fsRot, ftRot, xyzw, true);
#endif
}

} // namespace VuNeonInterp
