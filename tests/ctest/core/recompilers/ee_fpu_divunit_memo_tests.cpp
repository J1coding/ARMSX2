// SPDX-FileCopyrightText: 2026 ARMSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+
//
// The unit keeps its answers: every reciprocal's, and the latest of the other
// divides and the square roots. These tests check that a repeated operation
// runs its digits once, and hold the kept answers to the memo-free loop.

#include "EeFpuModel.h"

#include <gtest/gtest.h>

#include <cmath>

using EeFpuModel::Internal::DivideRecurrenceRuns;
using EeFpuModel::Internal::DivideSignificand;
using EeFpuModel::Internal::DivideSignificandPortable;

namespace {
constexpr u32 kOne = 0x800000u;
constexpr u32 kOther = 0xC00001u;
} // namespace

TEST(EeFpuDivUnitMemo, ARepeatedDivideRunsItsDigitsOnce)
{
	for (const u32 ma : {kOne, kOther})
	{
		u64 first_runs = 0, second_runs = 0;
		for (u32 mb = kOne + 1; mb < kOne + 1 + 4096; ++mb)
		{
			const u64 before = DivideRecurrenceRuns();
			const u32 first = DivideSignificand(ma, mb);
			const u64 between = DivideRecurrenceRuns();
			const u32 second = DivideSignificand(ma, mb);
			first_runs += between - before;
			second_runs += DivideRecurrenceRuns() - between;
			ASSERT_EQ(first, second) << "dividend " << ma << " divisor " << mb;
		}
		EXPECT_EQ(second_runs, 0u) << "dividend " << ma;
		if (ma != kOne) // another test may have kept the reciprocals already
			EXPECT_GT(first_runs, 0u) << "the counter is dead";
	}
}

TEST(EeFpuDivUnitMemo, ARepeatedRootRunsItsDigitsOnce)
{
	u64 first_runs = 0, second_runs = 0;
	for (u32 t = 0x3F000001u; t < 0x40000000u; t += 4099)
	{
		const u64 before = DivideRecurrenceRuns();
		const u32 first = EeFpuModel::SqrtBits(t);
		const u64 between = DivideRecurrenceRuns();
		// The same significand and parity in another binade shares the answer.
		const u32 second = EeFpuModel::SqrtBits(t + 0x01000000u);
		first_runs += between - before;
		second_runs += DivideRecurrenceRuns() - between;
		ASSERT_EQ(first + 0x00800000u, second) << "operand " << t;
	}
	EXPECT_GT(first_runs, 0u);
	EXPECT_EQ(second_runs, 0u);
}

// 4096 pairs drawn at random: some come back while their answer is kept, some
// after another pair has taken its place.
TEST(EeFpuDivUnitMemo, KeptDividesMatchThePortableLoop)
{
	u32 mismatches = 0, draw = 1;
	for (u32 i = 0; i < 1u << 20; ++i)
	{
		draw = draw * 1664525u + 1013904223u;
		const u32 pair = draw >> 20;
		const u32 ma = kOne | (pair * 2039u), mb = kOne | ((pair % 61u) * 137447u);
		const u32 drop = ma < mb ? 0u : 1u; // the 25th digit is not the caller's
		mismatches += (DivideSignificand(ma, mb) >> drop) != (DivideSignificandPortable(ma, mb) >> drop);
	}
	EXPECT_EQ(mismatches, 0u);
}

TEST(EeFpuDivUnitMemo, TheFillAnswersEveryReciprocal)
{
	EeFpuModel::Internal::FillReciprocals();
	u32 wrong = 0;
	for (u32 mb = kOne; mb < 0x1000000u; ++mb)
		wrong += EeFpuModel::Kept::DivideUp(kOne, mb) != DivideSignificandPortable(kOne, mb) - (u64{1} << 47) / mb;
	EXPECT_EQ(wrong, 0u);
}

TEST(EeFpuDivUnitMemo, MatchesThePortableLoopOnEveryReciprocal)
{
	for (int pass = 0; pass < 2; ++pass)
	{
		u32 mismatches = 0, up = 0;
		for (u32 mb = kOne; mb < 0x1000000u; ++mb)
		{
			const u32 want = DivideSignificandPortable(kOne, mb);
			const u32 got = DivideSignificand(kOne, mb);
			mismatches += got != want;
			up += mb != kOne && want != static_cast<u32>((u64{1} << 47) / mb);
			if (got != want && mismatches <= 8)
				ADD_FAILURE() << "pass " << pass << " divisor 0x" << std::hex << mb << ": 0x" << got << " != 0x" << want;
		}
		EXPECT_EQ(mismatches, 0u) << "pass " << pass;
		EXPECT_GT(up, 0u) << "no row reached T+1, so the loop was never the one deciding";
	}
}

// Every significand at both exponent parities, through the table, against the digits.
TEST(EeFpuDivUnitMemo, TheRootTableAnswersEveryRoot)
{
	EeFpuModel::Internal::FillRoots();
	ASSERT_TRUE(EeFpuModel::Kept::g_roots_ready.load());
	u32 wrong = 0, up = 0;
	for (u32 E = 126; E <= 127; ++E)
	{
		for (u32 f = 0; f < kOne; ++f)
		{
			const u32 t = (E << 23) | f;
			const u32 m = (kOne | f) << ((E & 1u) ? 1 : 2);
			const u32 root = EeFpuModel::Internal::SqrtSignificand(m);
			const u32 want = (((E + 127u) >> 1) << 23) | (root & 0x7FFFFFu);
			const u32 got = EeFpuModel::SqrtBits(t);
			up += root != static_cast<u32>(std::sqrt(static_cast<double>(u64{m} << 22)));
			if (got != want && ++wrong <= 8)
				ADD_FAILURE() << "operand 0x" << std::hex << t << ": 0x" << got << " != 0x" << want;
		}
	}
	EXPECT_EQ(wrong, 0u);
	EXPECT_GT(up, 0u) << "no root reached T+1, so the table was never the one deciding";
}
