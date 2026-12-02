// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "MemoryTypes.h"
#include "common/Pcsx2Defs.h"

namespace NoJITImprovements
{
	static constexpr u32 BLOCK_INSTRUCTION_CAPACITY = 64;
	static constexpr u32 BLOCK_CACHE_SIZE = 65536;
	static constexpr u32 POOL_CAPACITY = 524288;
	static constexpr u32 kTrackedRamBytes = Ps2MemSize::TotalRam + Ps2MemSize::Scratch;
	static constexpr u32 kTrackedPageCount = kTrackedRamBytes >> 12;
	static constexpr u32 kCodePageBitmapWords = (kTrackedPageCount + 63) / 64;
	static constexpr u32 kRomPageSentinel = 0xFFFFFFFFu;
	static constexpr u32 kNoActiveBlock = 0xFFFFFFFEu;

	using EEInterpretFn = void (*)();

	enum EEBlockFlags : u8
	{
		BLOCK_FLAG_ENDS_WITH_BRANCH = 1u << 0,
		BLOCK_FLAG_IS_LIKELY_BRANCH = 1u << 1,
		BLOCK_FLAG_HAS_CACHED_DELAY = 1u << 2,
		BLOCK_FLAG_ENDS_ISSUE_PATH = 1u << 3,
	};

	struct EEBlockHeader
	{
		u32 start_pc = 0;
		u32 phys_page = 0;
		u32 page_gen = 0;
		u32 pool_offset = 0;
		u32 cache_gen = 0;
		u16 body_cycles = 0;
		u16 end_none_total = 0;
		u16 taken_total = 0;
		u16 not_taken_total = 0;
		u8 instruction_count = 0;
		u8 flags = 0;
		u16 pad = 0;
	};
	static_assert(sizeof(EEBlockHeader) == 32);

	alignas(64) extern u64 g_ee_code_page_bits[kCodePageBitmapWords];
	extern u32 g_ee_pool_code[POOL_CAPACITY];
	extern EEInterpretFn g_ee_pool_fn[POOL_CAPACITY];
	extern u32 g_active_block_phys_page;
	extern bool g_active_block_invalidated;

	const EEBlockHeader* LookupOrBuildEEBlock(u32 pc);
	void ResetEEBlockCache();
	void InvalidateEEBlockCache(u32 address, u32 size_in_words);
	void OnCodePageWritten(u32 phys_page);
	void InvalidateHostRange(const void* host_ptr, u32 byte_size);

	static __fi void NotifyHostWrite(uptr host_ptr)
	{
		const uptr offset = host_ptr - reinterpret_cast<uptr>(eeMem);
		if (offset < kTrackedRamBytes) [[likely]]
		{
			const u32 page = static_cast<u32>(offset >> 12);
			if ((g_ee_code_page_bits[page >> 6] & (1ULL << (page & 63))) != 0) [[unlikely]]
				OnCodePageWritten(page);
		}
	}

	static __fi void BeginActiveBlock(u32 phys_page)
	{
		g_active_block_phys_page = phys_page;
		g_active_block_invalidated = false;
	}

	static __fi void ClearActiveBlock()
	{
		g_active_block_phys_page = kNoActiveBlock;
		g_active_block_invalidated = false;
	}

	static __fi bool ConsumeActiveBlockInvalidated()
	{
		if (!g_active_block_invalidated) [[likely]]
			return false;
		g_active_block_invalidated = false;
		return true;
	}

#ifdef PCSX2_RECOMPILER_TESTS
	bool IsCacheEnabledForTest();
	u64 GetTapeSpecializedOpCountForTest();
#endif
}
