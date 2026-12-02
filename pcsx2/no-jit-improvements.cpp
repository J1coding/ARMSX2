// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "no-jit-improvements.h"

#include "Config.h"
#include "DebugTools/Breakpoints.h"
#include "R5900IssueModel.h"
#include "R5900OpcodeTables.h"
#include "ee_divtrace.h"
#include "vtlb.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <limits>

namespace NoJITImprovements
{
	static_assert(offsetof(EEVM_MemoryAllocMess, Main) == 0);
	static_assert(offsetof(EEVM_MemoryAllocMess, Scratch) == Ps2MemSize::TotalRam);
	static_assert(offsetof(EEVM_MemoryAllocMess, ROM) == Ps2MemSize::TotalRam + Ps2MemSize::Scratch);
	static_assert(offsetof(EEVM_MemoryAllocMess, ROM1) ==
				  Ps2MemSize::TotalRam + Ps2MemSize::Scratch + Ps2MemSize::Rom);
	static_assert(offsetof(EEVM_MemoryAllocMess, ROM2) ==
				  Ps2MemSize::TotalRam + Ps2MemSize::Scratch + Ps2MemSize::Rom + Ps2MemSize::Rom1);

	alignas(64) u64 g_ee_code_page_bits[kCodePageBitmapWords]{};
	u32 g_ee_pool_code[POOL_CAPACITY]{};
	EEInterpretFn g_ee_pool_fn[POOL_CAPACITY]{};
	u32 g_active_block_phys_page = kNoActiveBlock;
	bool g_active_block_invalidated = false;

	namespace
	{
		static constexpr u32 kRomBytes = Ps2MemSize::Rom + Ps2MemSize::Rom1 + Ps2MemSize::Rom2;
		static constexpr u32 kMaxBlockPoolSlots = BLOCK_INSTRUCTION_CAPACITY + 1;

		static std::array<EEBlockHeader, BLOCK_CACHE_SIZE> s_ee_blocks{};
		static std::array<u32, kTrackedPageCount> s_page_gen{};
		static u32 s_cache_gen = 1;
		static u32 s_pool_cursor = 0;

		static __fi u32 GetCacheIndex(u32 pc)
		{
			return ((pc >> 2) ^ (pc >> 18)) & (BLOCK_CACHE_SIZE - 1);
		}

		static bool BuildBlock(EEBlockHeader& hdr, u32 pc)
		{
			if ((pc & 3u) != 0 || !eeMem)
				return false;

			const auto vmv = vtlb_private::vtlbdata.vmap[pc >> vtlb_private::VTLB_PAGE_BITS];
			if (vmv.isHandler(pc))
			{
				if (hdr.start_pc == pc)
					hdr.cache_gen = 0;
				return false;
			}

			const uptr host_start = vmv.assumePtr(pc);
			const uptr ram_offset = host_start - reinterpret_cast<uptr>(eeMem->Main);
			u32 phys_page = kRomPageSentinel;
			if (ram_offset < kTrackedRamBytes)
			{
				phys_page = static_cast<u32>(ram_offset >> 12);
			}
			else if ((ram_offset - kTrackedRamBytes) >= kRomBytes)
			{
				if (hdr.start_pc == pc)
					hdr.cache_gen = 0;
				return false;
			}

			if (s_pool_cursor + kMaxBlockPoolSlots > POOL_CAPACITY) [[unlikely]]
				ResetEEBlockCache();

			const u32 pool_offset = s_pool_cursor;
			u32* const dst_code = &g_ee_pool_code[pool_offset];
			EEInterpretFn* const dst_fn = &g_ee_pool_fn[pool_offset];

			const u32* const host_words = reinterpret_cast<const u32*>(host_start);
			const u32 words_to_page_edge = (0x1000u - (pc & 0xFFFu)) >> 2;
			const u32 max_body = std::min(BLOCK_INSTRUCTION_CAPACITY, words_to_page_edge);

			R5900::Issue::State sim;
			R5900::Issue::Reset(sim);
			u32 total_cycles = 0;

			u32 count = 0;
			u32 instruction_pc = pc;
			bool last_is_branch = false;
			bool last_ends_path = false;
			bool last_is_cop0 = false;

			for (; count < max_body; instruction_pc += sizeof(u32))
			{
				const u32 code = host_words[count];
				const R5900::OPCODE& opcode = R5900::GetInstruction(code);
				dst_code[count] = code;
				dst_fn[count] = opcode.interpret;
				++count;

				total_cycles += R5900::Issue::Step(sim, instruction_pc, code);

				last_is_branch = R5900::Issue::IsBranch(code);
				last_ends_path = R5900::Issue::EndsPath(code);
				last_is_cop0 = (code >> 26) == 0x10;

				if (last_is_branch || last_ends_path || last_is_cop0)
					break;
			}

			const bool hit_page_edge = (count == words_to_page_edge);
			u8 flags = 0;
			u16 taken_total = 0;
			u16 not_taken_total = 0;
			u32 pool_used = count;

			if (last_is_branch)
			{
				flags |= BLOCK_FLAG_ENDS_WITH_BRANCH | BLOCK_FLAG_ENDS_ISSUE_PATH;
				const u32 branch_pc = pc + ((count - 1) * sizeof(u32));
				const bool is_likely =
					(R5900::Issue::ExitFor(sim, branch_pc + 8) == R5900::Issue::Exit::LikelyNotTaken);
				if (is_likely)
				{
					flags |= BLOCK_FLAG_IS_LIKELY_BRANCH;
					not_taken_total = static_cast<u16>(
						total_cycles + R5900::Issue::EndCost(sim, R5900::Issue::Exit::LikelyNotTaken));
				}

				if (count < words_to_page_edge)
				{
					const u32 delay_pc = branch_pc + sizeof(u32);
					const u32 delay_code = host_words[count];
					if (!R5900::Issue::IsBranch(delay_code) &&
						!R5900::Issue::EndsPath(delay_code) &&
						(delay_code >> 26) != 0x10)
					{
						dst_code[count] = delay_code;
						dst_fn[count] = R5900::GetInstruction(delay_code).interpret;
						flags |= BLOCK_FLAG_HAS_CACHED_DELAY;
						pool_used = count + 1;

						const u32 with_delay =
							total_cycles + R5900::Issue::Step(sim, delay_pc, delay_code);
						taken_total = static_cast<u16>(
							with_delay + R5900::Issue::EndCost(sim, R5900::Issue::TakenExit(sim)));
						if (!is_likely)
						{
							not_taken_total = static_cast<u16>(
								with_delay + R5900::Issue::EndCost(
												 sim, R5900::Issue::ExitFor(sim, branch_pc + 8)));
						}
					}
				}
			}
			else if (last_ends_path || (hit_page_edge && !last_is_cop0))
			{
				flags |= BLOCK_FLAG_ENDS_ISSUE_PATH;
			}

			s_pool_cursor = pool_offset + pool_used;

			hdr.start_pc = pc;
			hdr.phys_page = phys_page;
			hdr.pool_offset = pool_offset;
			hdr.body_cycles = static_cast<u16>(total_cycles);
			hdr.end_none_total =
				static_cast<u16>(total_cycles + R5900::Issue::EndCost(sim, R5900::Issue::Exit::None));
			hdr.taken_total = taken_total;
			hdr.not_taken_total = not_taken_total;
			hdr.instruction_count = static_cast<u8>(count);
			hdr.flags = flags;

			if (phys_page != kRomPageSentinel)
			{
				hdr.page_gen = s_page_gen[phys_page];
				g_ee_code_page_bits[phys_page >> 6] |= (1ULL << (phys_page & 63));
			}
			else
			{
				hdr.page_gen = 0;
			}

			// Publish cache_gen last so a partial rebuild never looks valid.
			hdr.cache_gen = s_cache_gen;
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
			// differing from RAM, so RAM dirty tracking cannot be used with it.
			return !CHECK_EEREC && !CHECK_CACHE;
		}
	}

	const EEBlockHeader* LookupOrBuildEEBlock(u32 pc)
	{
		if (!IsCacheEnabled())
			return nullptr;

		EEBlockHeader& hdr = s_ee_blocks[GetCacheIndex(pc)];
		if (hdr.cache_gen == s_cache_gen && hdr.start_pc == pc &&
			(hdr.phys_page == kRomPageSentinel || hdr.page_gen == s_page_gen[hdr.phys_page])) [[likely]]
		{
			return &hdr;
		}

		if (!BuildBlock(hdr, pc))
			return nullptr;

		return &hdr;
	}

	void ResetEEBlockCache()
	{
		if (++s_cache_gen == 0)
		{
			std::memset(s_ee_blocks.data(), 0, sizeof(s_ee_blocks));
			s_cache_gen = 1;
		}
		s_pool_cursor = 0;
		std::memset(g_ee_code_page_bits, 0, sizeof(g_ee_code_page_bits));
		g_active_block_invalidated = true;
	}

	__noinline void OnCodePageWritten(u32 phys_page)
	{
		if (++s_page_gen[phys_page] == 0) [[unlikely]]
		{
			ResetEEBlockCache();
			return;
		}

		g_ee_code_page_bits[phys_page >> 6] &= ~(1ULL << (phys_page & 63));
		if (g_active_block_phys_page == phys_page) [[unlikely]]
			g_active_block_invalidated = true;
	}

	void InvalidateHostRange(const void* host_ptr, u32 byte_size)
	{
		if (!host_ptr || byte_size == 0 || !eeMem)
			return;

		const uptr base = reinterpret_cast<uptr>(eeMem->Main);
		const uptr ptr = reinterpret_cast<uptr>(host_ptr);
		const uptr start_off = ptr - base;
		if (start_off >= kTrackedRamBytes)
			return;

		const uptr clamped_bytes = std::min<uptr>(byte_size, kTrackedRamBytes - start_off);
		const u32 first_page = static_cast<u32>(start_off >> 12);
		const u32 last_page = static_cast<u32>((start_off + clamped_bytes - 1) >> 12);

		if ((last_page - first_page) >= 4096u)
		{
			ResetEEBlockCache();
			return;
		}

		for (u32 page = first_page; page <= last_page; ++page)
		{
			if ((g_ee_code_page_bits[page >> 6] & (1ULL << (page & 63))) != 0)
				OnCodePageWritten(page);
		}
	}

	void InvalidateEEBlockCache(u32 address, u32 size_in_words)
	{
		if (size_in_words == 0)
			return;

		if (size_in_words >= 4096u)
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

		const u64 lookbehind = BLOCK_INSTRUCTION_CAPACITY * sizeof(u32);
		const u64 candidate_start = (clear_start > lookbehind) ? (clear_start - lookbehind) : 0;
		for (u64 candidate_pc = candidate_start & ~static_cast<u64>(3);
			 candidate_pc < clear_end; candidate_pc += sizeof(u32))
		{
			EEBlockHeader& hdr = s_ee_blocks[GetCacheIndex(static_cast<u32>(candidate_pc))];
			if (hdr.cache_gen != s_cache_gen)
				continue;

			const u64 word_count =
				static_cast<u64>(hdr.instruction_count) +
				((hdr.flags & BLOCK_FLAG_HAS_CACHED_DELAY) ? 1u : 0u);
			const u64 block_start = hdr.start_pc;
			const u64 block_end = block_start + (word_count * sizeof(u32));
			if (clear_start < block_end && block_start < clear_end)
			{
				hdr.cache_gen = 0;
				if (hdr.phys_page == g_active_block_phys_page && g_active_block_phys_page != kNoActiveBlock)
					g_active_block_invalidated = true;
			}
		}
	}

#ifdef PCSX2_RECOMPILER_TESTS
	bool IsCacheEnabledForTest()
	{
		return IsCacheEnabled();
	}

	u64 GetTapeSpecializedOpCountForTest()
	{
		return 0;
	}
#endif
}
