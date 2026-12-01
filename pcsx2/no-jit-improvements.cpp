// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "no-jit-improvements.h"

#include "Config.h"
#include "DebugTools/Breakpoints.h"
#include "R5900IssueModel.h"
#include "R5900OpcodeTables.h"
#include "ee_divtrace.h"
#include "vtlb.h"

#include <array>
#include <limits>

namespace NoJITImprovements
{
	namespace
	{
		static constexpr u32 BLOCK_CACHE_SIZE = 4096;
		static constexpr u32 INVALID_PC = std::numeric_limits<u32>::max();

		static std::array<EEBlock, BLOCK_CACHE_SIZE> s_ee_blocks;

		static __fi u32 GetCacheIndex(u32 pc)
		{
			const u32 instruction_address = pc >> 2;
			return (instruction_address ^ (instruction_address >> 11) ^ (instruction_address >> 19)) &
				   (BLOCK_CACHE_SIZE - 1);
		}

		static bool IsBlockCurrent(const EEBlock& block)
		{
			if (block.instruction_count == 0)
				return false;

			const u32 word_count =
				static_cast<u32>(block.instruction_count) + (block.has_cached_delay ? 1u : 0u);
			return vtlb_memSafeCmpBytes(block.start_pc, block.code.data(), word_count * sizeof(u32)) == 0;
		}

		static bool BuildBlock(EEBlock& block, u32 pc)
		{
			block.start_pc = INVALID_PC;
			block.instruction_count = 0;
			block.ends_with_branch = false;
			block.is_likely_branch = false;
			block.has_cached_delay = false;
			block.ends_issue_path = false;
			block.body_cycles = 0;
			block.end_none_total = 0;
			block.taken_total = 0;
			block.not_taken_total = 0;
			block.delay_opcode = nullptr;

			R5900::Issue::State sim;
			R5900::Issue::Reset(sim);
			u32 total_cycles = 0;

			u32 instruction_pc = pc;
			bool hit_page_edge = false;
			bool last_is_branch = false;
			bool last_ends_path = false;
			bool last_is_cop0 = false;

			for (u32 i = 0; i < BLOCK_INSTRUCTION_CAPACITY; i++, instruction_pc += sizeof(u32))
			{
				if (i > 0 && (instruction_pc & 0xFFF) == 0)
				{
					hit_page_edge = true;
					break;
				}

				bool valid = false;
				const u32 code = vtlb_ramRead<mem32_t>(instruction_pc, &valid);
				if (!valid)
					break;

				const R5900::OPCODE& opcode = R5900::GetInstruction(code);
				block.code[i] = code;
				block.opcodes[i] = &opcode;
				block.instruction_count++;
				total_cycles += R5900::Issue::Step(sim, instruction_pc, code);

				last_is_branch = R5900::Issue::IsBranch(code);
				last_ends_path = R5900::Issue::EndsPath(code);
				last_is_cop0 = (code >> 26) == 0x10;
				const bool is_store = (opcode.flags & IS_STORE) != 0;

				if (last_is_branch || last_ends_path || last_is_cop0 || is_store ||
					instruction_pc > (INVALID_PC - sizeof(u32)))
				{
					if (instruction_pc <= (INVALID_PC - sizeof(u32)) &&
						((instruction_pc + sizeof(u32)) & 0xFFF) == 0)
					{
						hit_page_edge = true;
					}
					break;
				}
			}

			if (block.instruction_count == 0)
				return false;

			if (!hit_page_edge && block.instruction_count == BLOCK_INSTRUCTION_CAPACITY &&
				(instruction_pc & 0xFFF) == 0)
			{
				hit_page_edge = true;
			}

			block.body_cycles = static_cast<u16>(total_cycles);
			block.end_none_total =
				static_cast<u16>(total_cycles + R5900::Issue::EndCost(sim, R5900::Issue::Exit::None));
			block.ends_with_branch = last_is_branch;

			if (last_is_branch)
			{
				const u32 branch_pc = pc + (static_cast<u32>(block.instruction_count - 1) * sizeof(u32));
				block.is_likely_branch =
					(R5900::Issue::ExitFor(sim, branch_pc + 8) == R5900::Issue::Exit::LikelyNotTaken);
				if (block.is_likely_branch)
				{
					block.not_taken_total = static_cast<u16>(
						total_cycles + R5900::Issue::EndCost(sim, R5900::Issue::Exit::LikelyNotTaken));
				}

				if (branch_pc <= (INVALID_PC - sizeof(u32)))
				{
					const u32 delay_pc = branch_pc + sizeof(u32);
					if ((delay_pc & 0xFFF) != 0)
					{
						bool delay_valid = false;
						const u32 delay_code = vtlb_ramRead<mem32_t>(delay_pc, &delay_valid);
						if (delay_valid &&
							!R5900::Issue::IsBranch(delay_code) &&
							!R5900::Issue::EndsPath(delay_code) &&
							(delay_code >> 26) != 0x10)
						{
							block.code[block.instruction_count] = delay_code;
							block.delay_opcode = &R5900::GetInstruction(delay_code);
							block.has_cached_delay = true;

							const u32 with_delay =
								total_cycles + R5900::Issue::Step(sim, delay_pc, delay_code);
							block.taken_total = static_cast<u16>(
								with_delay + R5900::Issue::EndCost(sim, R5900::Issue::TakenExit(sim)));
							if (!block.is_likely_branch)
							{
								block.not_taken_total = static_cast<u16>(
									with_delay + R5900::Issue::EndCost(
													 sim, R5900::Issue::ExitFor(sim, branch_pc + 8)));
							}
						}
					}
				}

				block.ends_issue_path = true;
			}
			else if (last_ends_path || (hit_page_edge && !last_is_cop0))
			{
				block.ends_issue_path = true;
			}

			// Publish the key last so a partially rebuilt slot is never treated
			// as a valid hit if execution is interrupted by a VM exit.
			block.start_pc = pc;
			return true;
		}

		static bool IsCacheEnabled()
		{
#if defined(PCSX2_RECOMPILER_TESTS)
			if (ee_divtrace::g_enabled.load(std::memory_order_relaxed))
				return false;
#endif
#if defined(EXTRA_DEBUG) || defined(PCSX2_DEVBUILD)
			if (CBreakPoints::HasAnyBreakpointsOrMemchecks())
				return false;
#endif
			// EE cache emulation can intentionally expose instruction bytes
			// which differ from RAM, so side-effect-free RAM validation cannot
			// be used while that compatibility option is active.
			return !CHECK_EEREC && !CHECK_CACHE;
		}
	}

	const EEBlock* LookupOrBuildEEBlock(u32 pc)
	{
		if (!IsCacheEnabled())
			return nullptr;

		EEBlock& block = s_ee_blocks[GetCacheIndex(pc)];
		if (block.start_pc != pc || !IsBlockCurrent(block))
		{
			if (!BuildBlock(block, pc))
				return nullptr;
		}

		return &block;
	}

	void ResetEEBlockCache()
	{
		for (EEBlock& block : s_ee_blocks)
		{
			block.start_pc = INVALID_PC;
			block.instruction_count = 0;
			block.has_cached_delay = false;
		}
	}

	void InvalidateEEBlockCache(u32 address, u32 size_in_words)
	{
		if (size_in_words == 0)
			return;

		// Large clears are cheaper to handle as a complete cache reset.
		if (size_in_words >= BLOCK_CACHE_SIZE)
		{
			ResetEEBlockCache();
			return;
		}

		const u64 clear_start = address;
		const u64 clear_end = clear_start + (static_cast<u64>(size_in_words) * sizeof(u32));
		if (clear_end > (static_cast<u64>(std::numeric_limits<u32>::max()) + 1))
		{
			ResetEEBlockCache();
			return;
		}

		// A cached block covers up to BLOCK_INSTRUCTION_CAPACITY body words plus
		// one cached delay-slot word, so probe up to BLOCK_INSTRUCTION_CAPACITY
		// words behind the cleared range.
		const u64 lookbehind = BLOCK_INSTRUCTION_CAPACITY * sizeof(u32);
		const u64 candidate_start = (clear_start > lookbehind) ? (clear_start - lookbehind) : 0;
		for (u64 candidate_pc = candidate_start & ~static_cast<u64>(3);
			 candidate_pc < clear_end; candidate_pc += sizeof(u32))
		{
			EEBlock& block = s_ee_blocks[GetCacheIndex(static_cast<u32>(candidate_pc))];
			if (block.instruction_count == 0)
				continue;

			const u64 word_count =
				static_cast<u64>(block.instruction_count) + (block.has_cached_delay ? 1u : 0u);
			const u64 block_start = block.start_pc;
			const u64 block_end = block_start + (word_count * sizeof(u32));
			if (clear_start < block_end && block_start < clear_end)
			{
				block.start_pc = INVALID_PC;
				block.instruction_count = 0;
				block.has_cached_delay = false;
			}
		}
	}

#ifdef PCSX2_RECOMPILER_TESTS
	bool IsCacheEnabledForTest()
	{
		return IsCacheEnabled();
	}
#endif
}
