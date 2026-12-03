// SPDX-FileCopyrightText: 2026 ARMSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+
//
// 1.0 / x is nearly every VU DIV, and which of T and T+1 the recurrence gives
// it depends on the divisor alone, so Divide keeps the answer per divisor.
// These tests hold the kept answers to the memo-free reference loop on every
// divisor, and check that a reciprocal runs its digits once while any other
// dividend runs them every time.

#include "EeFpuModel.h"

#include <gtest/gtest.h>

using EeFpuModel::Internal::DivideRecurrenceRuns;
using EeFpuModel::Internal::DivideSignificand;
using EeFpuModel::Internal::DivideSignificandPortable;

namespace {
constexpr u32 kOne = 0x800000u;
constexpr u32 kOther = 0xC00001u;
} // namespace

TEST(EeFpuDivUnitMemo, AReciprocalRunsItsDigitsOnceAndOtherDividendsEveryTime)
{
	u64 second_runs = 0;
	for (u32 mb = kOne + 1; mb < kOne + 1 + 4096; ++mb)
	{
		const u32 first = DivideSignificand(kOne, mb);
		const u64 before = DivideRecurrenceRuns();
		const u32 second = DivideSignificand(kOne, mb);
		second_runs += DivideRecurrenceRuns() - before;
		ASSERT_EQ(first, second) << "divisor " << mb;
	}
	EXPECT_EQ(second_runs, 0u);

	// The counter is live: these rows miss the cap shortcut and are never kept.
	u64 other_runs = 0;
	for (u32 mb = kOne + 1; mb < kOne + 1 + 4096; ++mb)
	{
		const u64 before = DivideRecurrenceRuns();
		DivideSignificand(kOther, mb);
		DivideSignificand(kOther, mb);
		other_runs += DivideRecurrenceRuns() - before;
	}
	EXPECT_GT(other_runs, 0u);
	EXPECT_EQ(other_runs % 2, 0u);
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
