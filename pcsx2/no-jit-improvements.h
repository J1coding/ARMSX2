// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Defs.h"

#include <array>

namespace R5900
{
	struct OPCODE;
}

namespace NoJITImprovements
{
	static constexpr u32 BLOCK_INSTRUCTION_CAPACITY = 16;

	struct alignas(64) EEBlock
	{
		u32 start_pc = 0xFFFFFFFFu;
		u8 instruction_count = 0;
		bool ends_with_branch = false;
		bool is_likely_branch = false;
		bool has_cached_delay = false;
		bool ends_issue_path = false;
		u16 body_cycles = 0;
		u16 end_none_total = 0;
		u16 taken_total = 0;
		u16 not_taken_total = 0;
		// When has_cached_delay is true, code[instruction_count] holds the delay word.
		std::array<u32, BLOCK_INSTRUCTION_CAPACITY + 1> code{};
		const R5900::OPCODE* delay_opcode = nullptr;
		std::array<const R5900::OPCODE*, BLOCK_INSTRUCTION_CAPACITY> opcodes{};
	};

	const EEBlock* LookupOrBuildEEBlock(u32 pc);
	void ResetEEBlockCache();
	void InvalidateEEBlockCache(u32 address, u32 size_in_words);

#ifdef PCSX2_RECOMPILER_TESTS
	bool IsCacheEnabledForTest();
#endif
}
