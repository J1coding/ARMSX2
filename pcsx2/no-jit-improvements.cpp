// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "no-jit-improvements.h"

#include "Common.h"
#include "Config.h"
#include "DebugTools/Breakpoints.h"
#include "EECycleRate.h"
#include "EeFpuModel.h"
#include "IopThread/IopThreadMode.h"
#include "R5900IssueModel.h"
#include "R5900OpcodeTables.h"
#include "VU.h"
#include "VUmicro.h"
#include "VuNeonInterp.h"
#include "ee_divtrace.h"
#include "vtlb.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
#include <utility>
#include <type_traits>

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

#ifdef PCSX2_RECOMPILER_TESTS
extern void (*g_cop2ReadHook)(u32 ee_pc, u32 op, u32 fs, const u32* lanes);
#endif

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
	u16 g_ee_pool_prefix[POOL_CAPACITY]{};
	EEInterpretFn g_ee_pool_fn[POOL_CAPACITY]{};
	alignas(64) EeTapeOp g_ee_pool_tape[POOL_CAPACITY]{};
	u32 g_active_block_phys_page = kNoActiveBlock;
	bool g_active_block_invalidated = false;
	DeferredIssue g_deferred{};
	bool g_branch_handled = false;

	namespace
	{
		static constexpr u32 kRomBytes = Ps2MemSize::Rom + Ps2MemSize::Rom1 + Ps2MemSize::Rom2;
		static constexpr u32 kMaxBlockPoolSlots = BLOCK_INSTRUCTION_CAPACITY + 2;

		// Headers in build order, so the hot ones share cache lines and no two pcs fight for one. 0 is no block.
		static std::array<EEBlockHeader, BLOCK_CACHE_SIZE> s_ee_blocks{};
		static std::array<u32, BLOCK_CACHE_SIZE> s_block_index{}; // the first header of each hash chain
		static u32 s_header_cursor = 1;
		static std::array<u32, kTrackedPageCount> s_page_gen{};
		static u32 s_cache_gen = 1;
		static std::array<u32, 4> s_chain_barriers{~0u, ~0u, ~0u, ~0u};
		static u32 s_pool_cursor = 0;
		static bool s_last_skip_mpeg = false;
		// For a header that carries on another block's issue path, that block's header; 0 for one that starts a path.
		// Those headers are not in the hash chains: only the block before them links to them.
		static std::array<u16, BLOCK_CACHE_SIZE> s_path_prev{};
		// A tape stopped where this block's path goes on into its fall-through.
		static EEBlockHeader* s_goes_on = nullptr;

#ifdef PCSX2_RECOMPILER_TESTS
		static u64 s_tape_specialized_ops = 0;
		static u64 s_tape_chain_count = 0;
		static u64 s_tape_fused_ops = 0;
		static u64 s_tape_mmi_ops = 0;
		static u64 s_tape_cop2_ops = 0;
		static u64 s_tape_cop2_transfer_ops = 0;
		static u64 s_tape_run_ops = 0;
		static u64 s_tape_fpu_ops = 0;
		static u64 s_block_builds = 0;
		static u64 s_built_words = 0;
		static u64 s_build_classifies = 0;
		static u64 s_spin_skips = 0;
#define EE_TAPE_NOTE_CHAIN() \
	do \
	{ \
		++ctx->chainedBlocks; \
		++s_tape_chain_count; \
	} while (0)
#else
#define EE_TAPE_NOTE_CHAIN() ((void)0)
#endif

#if EE_TAPE_DIRECT_THREADED
#define EE_RET_TYPE void EE_TAPE_CC
#define EE_TAPE_COLD [[gnu::cold, gnu::noinline]]
#define EE_NEXT() \
	do \
	{ \
		const EeTapeOp* const nextOp = op + 1; \
		EE_TAPE_MUSTTAIL return nextOp->fn(nextOp, gpr, vmap, ctx, blk, br, rem, cycle); \
	} while (0)
#define EE_TAIL(...) \
	do \
	{ \
		EE_TAPE_MUSTTAIL return (__VA_ARGS__)(op, gpr, vmap, ctx, blk, br, rem, cycle); \
	} while (0)
#define EE_CHAIN_TO(next_blk) \
	do \
	{ \
		EEBlockHeader* const _next = (next_blk); \
		EE_TAPE_NOTE_CHAIN(); \
		const EeTapeOp* const _nextOp = &g_ee_pool_tape[_next->pool_offset]; \
		EE_TAPE_MUSTTAIL return _nextOp->fn(_nextOp, gpr, vmap, ctx, _next, br, rem, cycle); \
	} while (0)
#define EE_STOP() \
	do \
	{ \
		cpuRegs.cycle = cycle; \
		return; \
	} while (0)
#else
#define EE_RET_TYPE const EeTapeOp*
#define EE_TAPE_COLD __noinline
#define EE_NEXT() return op + 1
#define EE_TAIL(...) return (__VA_ARGS__)(op, gpr, vmap, ctx, blk, br, rem, cycle)
#define EE_CHAIN_TO(next_blk) \
	do \
	{ \
		blk = (next_blk); \
		EE_TAPE_NOTE_CHAIN(); \
		return &g_ee_pool_tape[blk->pool_offset]; \
	} while (0)
#define EE_STOP() \
	do \
	{ \
		cpuRegs.cycle = cycle; \
		return nullptr; \
	} while (0)
#endif

		// The handlers hand on the running block, its branch and the cycles not charged yet, in eighths (rem).
		// br: the target under these two bits. kSlotSlow: an exception or a sync in the delay slot ended the issue path.
		static constexpr u64 kTaken = 1ull << 32;
		static constexpr u64 kSlotSlow = 1ull << 33;

		static __fi u32 GetCacheIndex(u32 pc)
		{
			return ((pc >> 2) ^ (pc >> 18)) & (BLOCK_CACHE_SIZE - 1);
		}

		static __fi EEBlockHeader* FindBlock(u32 pc)
		{
			u32 id = s_block_index[GetCacheIndex(pc)];
			while (id != 0 && s_ee_blocks[id].start_pc != pc)
				id = s_ee_blocks[id].hash_next;
			return id != 0 ? &s_ee_blocks[id] : nullptr;
		}

		static __fi bool IsChainable(const EEBlockHeader* next, u32 expected_pc, const EeExecCtx* ctx)
		{
			if (next->chain_pc != expected_pc)
				return false;
			if (next->cache_gen != ctx->cacheGen)
				return false;
			if (next->phys_page != kRomPageSentinel && next->page_gen != ctx->pageGen[next->phys_page])
				return false;
#ifdef PCSX2_RECOMPILER_TESTS
			if (expected_pc == ctx->parkPc || ctx->chainedBlocks >= ctx->chainBudget)
				return false;
#endif
			return true;
		}

		// While the tape runs, g_deferred, the active page, cpuBlockCycles, cpuRegs.cycle and cpuRegs.branch are stale.
		// Whatever calls out to code that can read them, throw or stop the tape writes them first.
		static __fi void PublishBlock(const EeExecCtx* ctx, const EEBlockHeader* blk, u32 rem, u64 cycle)
		{
			g_deferred.block = blk;
			BeginActiveBlock(blk->phys_page);
			*ctx->cpuBlockCycles = rem;
			cpuRegs.cycle = cycle;
		}

		static __fi void SyncFaultState(const EeTapeOp* op, const EeExecCtx* ctx, const EEBlockHeader* blk, u64 br, u32 rem, u64 cycle)
		{
			PublishBlock(ctx, blk, rem, cycle);
			const u32 idx = op->meta;
			cpuRegs.pc = blk->start_pc + ((idx + 1u) << 2);
			cpuRegs.code = g_ee_pool_code[blk->pool_offset + idx];
			if (idx < blk->instruction_count)
			{
				g_deferred.count = idx + 1u;
				g_deferred.delay_ran = false;
			}
			else
			{
				g_deferred.count = blk->instruction_count;
				g_deferred.delay_ran = true;
				if (br & kTaken)
					cpuRegs.branch = 1;
			}
			*ctx->lastBranchToPtr = ctx->lastBranchTo;
		}

		// After a call-out from `op`: false if the tape has to stop. Otherwise picks up the cycles the call left and, in
		// a delay slot, what it did to the branch.
		static __fi bool ResumeAfterCall(const EeTapeOp* op, const EeExecCtx* ctx, const EEBlockHeader* blk, u64& br, u32& rem, u64& cycle)
		{
			cycle = cpuRegs.cycle;
			if (op->meta < blk->instruction_count)
			{
				if (!g_deferred.block) [[unlikely]]
					return false;
				if (ConsumeActiveBlockInvalidated()) [[unlikely]]
				{
					IntMaterializeIssue();
					return false;
				}
			}
			else if (!g_deferred.block || ((br & kTaken) != 0 && cpuRegs.branch == 0)) [[unlikely]]
			{
				br |= kSlotSlow;
			}
			else if (br & kTaken)
			{
				cpuRegs.branch = 0;
			}
			rem = *ctx->cpuBlockCycles;
			return true;
		}

		// Cold slowpaths (all EE_TAPE_CC + noinline so hot handlers stay frameless).
		template <bool IsStore>
		EE_TAPE_COLD static EE_RET_TYPE Slow_AddrErr(EE_ARGS)
		{
			SyncFaultState(op, ctx, blk, br, rem, cycle);
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			Console.Error("Address Error, addr=0x%x [%s]", addr, IsStore ? "store" : "load");
			Cpu->CancelInstruction();
			cycle = cpuRegs.cycle;
			EE_STOP();
		}

		template <bool IsStore>
		EE_TAPE_COLD static EE_RET_TYPE Slow_Lwc1Swc1Unaligned(EE_ARGS)
		{
			Console.Error(IsStore ? "FPU (SWC1 Opcode): Invalid Unaligned Memory Address" :
									"FPU (LWC1 Opcode): Invalid Unaligned Memory Address");
			EE_NEXT();
		}

		template <typename T, bool Signed, bool WriteDest, bool TimerSync>
		EE_TAPE_COLD static EE_RET_TYPE Slow_Read(EE_ARGS)
		{
			SyncFaultState(op, ctx, blk, br, rem, cycle);
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			const T val = vtlb_memRead<T>(addr);
			if constexpr (WriteDest)
			{
				if constexpr (Signed)
					gpr[op->rd].SD[0] = static_cast<std::make_signed_t<T>>(val);
				else
					gpr[op->rd].UD[0] = static_cast<u64>(val);

				if constexpr (TimerSync)
				{
					if ((addr & 0xFFFFE000u) == 0x10000000u)
					{
						intUpdateCPUCycles();
						intEventTest();
					}
				}
			}
			if (!ResumeAfterCall(op, ctx, blk, br, rem, cycle)) [[unlikely]]
				EE_STOP();
			EE_NEXT();
		}

		template <bool WriteDest>
		EE_TAPE_COLD static EE_RET_TYPE Slow_LQ(EE_ARGS)
		{
			SyncFaultState(op, ctx, blk, br, rem, cycle);
			const u32 addr = (gpr[op->rs].UL[0] + op->imm) & ~0xFu;
			const r128 val = vtlb_memRead128(addr);
			if constexpr (WriteDest)
				r128_store(&gpr[op->rd].UQ, val);
			if (!ResumeAfterCall(op, ctx, blk, br, rem, cycle)) [[unlikely]]
				EE_STOP();
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_LWC1(EE_ARGS)
		{
			SyncFaultState(op, ctx, blk, br, rem, cycle);
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			fpuRegs.fpr[op->rd].SetWord(vtlb_memRead<u32>(addr));
			if (!ResumeAfterCall(op, ctx, blk, br, rem, cycle)) [[unlikely]]
				EE_STOP();
			EE_NEXT();
		}

		template <typename T>
		EE_TAPE_COLD static EE_RET_TYPE Slow_Write(EE_ARGS)
		{
			SyncFaultState(op, ctx, blk, br, rem, cycle);
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if constexpr (sizeof(T) == 1)
				vtlb_memWrite<u8>(addr, gpr[op->rt].UC[0]);
			else if constexpr (sizeof(T) == 2)
				vtlb_memWrite<u16>(addr, gpr[op->rt].US[0]);
			else if constexpr (sizeof(T) == 4)
				vtlb_memWrite<u32>(addr, gpr[op->rt].UL[0]);
			else
				vtlb_memWrite<u64>(addr, gpr[op->rt].UD[0]);
			if (!ResumeAfterCall(op, ctx, blk, br, rem, cycle)) [[unlikely]]
				EE_STOP();
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_SQ(EE_ARGS)
		{
			SyncFaultState(op, ctx, blk, br, rem, cycle);
			const u32 addr = (gpr[op->rs].UL[0] + op->imm) & ~0xFu;
			vtlb_memWrite128(addr, r128_load(&gpr[op->rt].UQ));
			if (!ResumeAfterCall(op, ctx, blk, br, rem, cycle)) [[unlikely]]
				EE_STOP();
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_SWC1(EE_ARGS)
		{
			SyncFaultState(op, ctx, blk, br, rem, cycle);
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			vtlb_memWrite<u32>(addr, fpuRegs.fpr[op->rt].Word());
			if (!ResumeAfterCall(op, ctx, blk, br, rem, cycle)) [[unlikely]]
				EE_STOP();
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_SmcWrite(EE_ARGS)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			const uptr p = vmap[addr >> 12].assumePtr(addr);
			const u32 page = static_cast<u32>((p - ctx->eeMemBase) >> 12);
			BeginActiveBlock(blk->phys_page);
			OnCodePageWritten(page);
			if (op->meta < blk->instruction_count && ConsumeActiveBlockInvalidated()) [[unlikely]]
			{
				SyncFaultState(op, ctx, blk, br, rem, cycle);
				IntMaterializeIssue();
				cycle = cpuRegs.cycle;
				EE_STOP();
			}
			EE_NEXT();
		}

		// Steps a pair's two instructions, or a run's op->rd, through the pool.
		template <bool Run = false>
		EE_TAPE_COLD static EE_RET_TYPE Slow_PairFallback(EE_ARGS)
		{
			PublishBlock(ctx, blk, rem, cycle);
			const u32 base_idx = op->meta;
			const u32 steps = Run ? op->rd : 2u;
			for (u32 step = 0; step < steps; ++step)
			{
				const u32 idx = base_idx + step;
				const u32 next_pc = blk->start_pc + ((idx + 1u) << 2);
				cpuRegs.pc = next_pc;
				cpuRegs.code = g_ee_pool_code[blk->pool_offset + idx];
				g_deferred.count = idx + 1u;
				g_deferred.delay_ran = false;
				g_ee_pool_fn[blk->pool_offset + idx]();

				if (!ResumeAfterCall(op, ctx, blk, br, rem, cycle)) [[unlikely]]
					EE_STOP();
				if (cpuRegs.pc != next_pc) [[unlikely]]
				{
					IntMaterializeIssue();
					cycle = cpuRegs.cycle;
					EE_STOP();
				}
			}
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_BeqBneNotTaken(EE_ARGS)
		{
			SyncFaultState(op, ctx, blk, br, rem, cycle);
			intEventTest();
			if (!ResumeAfterCall(op, ctx, blk, br, rem, cycle)) [[unlikely]]
				EE_STOP();
			br = 0;
			EE_NEXT();
		}

		// No link leads to the next block yet, or its block changed: look it up, or leave the tape.
		template <bool Taken>
		EE_TAPE_COLD static EE_RET_TYPE Slow_Chain(EE_ARGS)
		{
			const u32 pc = Taken ? static_cast<u32>(br) : blk->fallthrough_pc;
			if constexpr (Taken)
			{
				// JR/JALR never fall through. Reuse that link for a second caller
				// without growing the cache line or touching the single-target hot path.
				if (blk->taken_pc == 0 && (blk->flags & BLOCK_FLAG_HAS_CACHED_DELAY))
				{
					const u32 jump = g_ee_pool_code[blk->pool_offset + blk->instruction_count - 1u];
					if ((jump & 0xFC00003Eu) == 0x08u)
					{
						if (IsChainable(blk->fallthrough_link, pc, ctx))
							EE_CHAIN_TO(blk->fallthrough_link);
						blk->fallthrough_link = blk->taken_link;
					}
				}
			}
			EEBlockHeader* const next = FindBlock(pc);
			if (next && IsChainable(next, pc, ctx))
			{
				(Taken ? blk->taken_link : blk->fallthrough_link) = next;
				EE_CHAIN_TO(next);
			}
			cpuRegs.pc = pc;
			g_deferred.block = nullptr;
			*ctx->cpuBlockCycles = rem;
			EE_STOP();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_NotTakenEvent(EE_ARGS)
		{
			cpuRegs.pc = blk->fallthrough_pc;
			cpuRegs.cycle = cycle;
			g_deferred.block = nullptr;
			*ctx->cpuBlockCycles = rem;
			*ctx->lastBranchToPtr = ctx->lastBranchTo;
			intEventTest();
			cycle = cpuRegs.cycle;
			EE_STOP();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_TakenBranchExit(EE_ARGS)
		{
			cpuRegs.cycle = cycle;
			const u32 tar = static_cast<u32>(br);
			if (br & kSlotSlow)
			{
				if (cpuRegs.branch == 0)
				{
					// An exception: the branch is not taken, but it still settles the clock, as doBranch does.
					*ctx->lastBranchToPtr = ctx->lastBranchTo;
					intUpdateCPUCycles();
					if (static_cast<s64>(cpuRegs.cycle - cpuRegs.nextEventCycle) >= 0)
						intEventTest();
					cycle = cpuRegs.cycle;
					EE_STOP();
				}
				IntIssueEndPathForTarget(tar);
			}
			else
			{
				*ctx->cpuBlockCycles = rem + static_cast<u32>(blk->taken_total) * ctx->eighths;
				g_deferred.block = nullptr;
			}
			cpuRegs.pc = blk->fallthrough_pc;
			*ctx->lastBranchToPtr = ctx->lastBranchTo;
			IntFinishTakenBranch(tar);
			ctx->lastBranchTo = tar;
			cycle = cpuRegs.cycle;
			EE_STOP();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_TakenEventExit(EE_ARGS)
		{
			cpuRegs.pc = static_cast<u32>(br);
			cpuRegs.cycle = cycle;
			g_deferred.block = nullptr;
			*ctx->cpuBlockCycles = rem;
			*ctx->lastBranchToPtr = ctx->lastBranchTo;
			intEventTest();
			cycle = cpuRegs.cycle;
			EE_STOP();
		}

		// The selector is stable until the tape returns to the CPU event loop.
		// Keep the scaled charge local across links, without the 1x spin shortcut.
		static EE_RET_TYPE ScaledExit(EE_ARGS)
		{
			const u32 tar = static_cast<u32>(br);
			ctx->lastBranchTo = tar;
			rem += static_cast<u32>(blk->taken_total) * ctx->eighths;
			if (ctx->scaledRate != 0) [[likely]]
				cycle += ChargeBlockCycles(rem, ctx->scaledRate);
			else
			{
				// Pending delay-slot exception or instrumented cycle accounting.
				cpuRegs.branch = 0;
				cpuRegs.cycle = cycle;
				g_deferred.block = nullptr;
				*ctx->cpuBlockCycles = rem;
				intUpdateCPUCycles();
				rem = *ctx->cpuBlockCycles;
				cycle = cpuRegs.cycle;
			}
			if (static_cast<s64>(cycle - cpuRegs.nextEventCycle) >= 0) [[unlikely]]
				EE_TAIL(Slow_TakenEventExit);
			if (IsChainable(blk->taken_link, tar, ctx)) [[likely]]
				EE_CHAIN_TO(blk->taken_link);
			EE_TAIL(Slow_Chain<true>);
		}

		// The not-taken exit at another EE cycle rate: the interpreter scales the charge.
		EE_TAPE_COLD static EE_RET_TYPE Slow_ScaledNotTaken(EE_ARGS)
		{
			cpuRegs.cycle = cycle;
			g_deferred.block = nullptr;
			*ctx->cpuBlockCycles = rem + static_cast<u32>(blk->not_taken_total) * ctx->eighths;
			intUpdateCPUCycles();
			rem = *ctx->cpuBlockCycles;
			cycle = cpuRegs.cycle;
			if (static_cast<s64>(cycle - cpuRegs.nextEventCycle) >= 0) [[unlikely]]
				EE_TAIL(Slow_NotTakenEvent);
			if (IsChainable(blk->fallthrough_link, blk->fallthrough_pc, ctx)) [[likely]]
				EE_CHAIN_TO(blk->fallthrough_link);
			EE_TAIL(Slow_Chain<false>);
		}

		// A branch not taken ends the block as a taken one does, as in the JIT: the clock moves on and events get
		// their turn. Otherwise a DMA the block started waits for the next taken branch, behind the next one started.
		[[gnu::always_inline]] static EE_RET_TYPE NotTakenExit(EE_ARGS)
		{
			const u32 eighths = ctx->exitEighths;
			if (eighths == 0) [[unlikely]]
				EE_TAIL(Slow_ScaledNotTaken);
			const u32 bc = rem + static_cast<u32>(blk->not_taken_total) * eighths;
			cycle += (bc >> 3);
			rem = bc & 7u;
			if (static_cast<s64>(cycle - cpuRegs.nextEventCycle) >= 0) [[unlikely]]
				EE_TAIL(Slow_NotTakenEvent);
			if (IsChainable(blk->fallthrough_link, blk->fallthrough_pc, ctx)) [[likely]]
				EE_CHAIN_TO(blk->fallthrough_link);
			EE_TAIL(Slow_Chain<false>);
		}

		// How a branch goes on. OnTape: the delay slot and an Op_Term_BranchExit follow it. The others leave the block:
		// Spin offers each back edge of a pure block to SkipSpinLaps, WaitLoop may be a loop intCheckWaitLoop skips.
		enum class Exit : u8
		{
			OnTape,
			Plain,
			WaitLoop,
			Spin,
		};

		template <Exit kExit>
		[[gnu::always_inline]] static EE_RET_TYPE BranchExit(EE_ARGS);

		template <Exit kExit>
		static EE_RET_TYPE Op_Term_BranchExit(EE_ARGS);

		// kSucc is the handler of the next op on the tape, when the block build put it there: a direct jump instead
		// of a dispatch. The exit of a branch whose delay slot this op is runs in place.
#define EE_NEXT_OR_SUCC() \
	do \
	{ \
		if constexpr (kSucc == nullptr) \
			EE_NEXT(); \
		else \
		{ \
			++op; \
			if constexpr (kSucc == &Op_Term_BranchExit<Exit::Plain>) \
				EE_TAIL(BranchExit<Exit::Plain>); \
			else if constexpr (kSucc == &Op_Term_BranchExit<Exit::WaitLoop>) \
				EE_TAIL(BranchExit<Exit::WaitLoop>); \
			else \
				EE_TAIL(kSucc); \
		} \
	} while (0)

		// Hot ALU / immediate handlers.
		static EE_RET_TYPE Op_NOP(EE_ARGS)
		{
			EE_NEXT();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_ADDIU(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].UL[0] + op->imm);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_DADDIU(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] + static_cast<u64>(static_cast<s64>(static_cast<s32>(op->imm)));
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_ANDI(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] & static_cast<u64>(op->imm);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_ORI(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] | static_cast<u64>(op->imm);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_XORI(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] ^ static_cast<u64>(op->imm);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_LUI(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(op->imm);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SLTI(EE_ARGS)
		{
			gpr[op->rd].UD[0] = (gpr[op->rs].SD[0] < static_cast<s64>(static_cast<s32>(op->imm))) ? 1u : 0u;
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SLTIU(EE_ARGS)
		{
			gpr[op->rd].UD[0] =
				(gpr[op->rs].UD[0] < static_cast<u64>(static_cast<s64>(static_cast<s32>(op->imm)))) ? 1u : 0u;
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_ADDU(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].UL[0] + gpr[op->rt].UL[0]);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SUBU(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].UL[0] - gpr[op->rt].UL[0]);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_DADDU(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] + gpr[op->rt].UD[0];
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_DSUBU(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] - gpr[op->rt].UD[0];
			EE_NEXT_OR_SUCC();
		}

		// Half 1 is MULT1 and MULTU1, which use the upper words of HI and LO.
		template <bool Unsigned, int Half, bool WriteRd, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_Mult(EE_ARGS)
		{
			const s64 res = Unsigned ? static_cast<s64>(static_cast<u64>(gpr[op->rs].UL[0]) * gpr[op->rt].UL[0]) :
									   static_cast<s64>(gpr[op->rs].SL[0]) * gpr[op->rt].SL[0];
			cpuRegs.LO.SD[Half] = static_cast<s32>(res);
			cpuRegs.HI.SD[Half] = static_cast<s32>(res >> 32);
			if constexpr (WriteRd)
				gpr[op->rd].UD[0] = cpuRegs.LO.UD[Half];
			EE_NEXT_OR_SUCC();
		}

		template <bool Hi, int Half, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_MFHiLo(EE_ARGS)
		{
			gpr[op->rd].UD[0] = (Hi ? cpuRegs.HI : cpuRegs.LO).UD[Half];
			EE_NEXT_OR_SUCC();
		}

		template <bool Hi, int Half, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_MTHiLo(EE_ARGS)
		{
			(Hi ? cpuRegs.HI : cpuRegs.LO).UD[Half] = gpr[op->rs].UD[0];
			EE_NEXT_OR_SUCC();
		}

		static EE_RET_TYPE Op_PLZCW(EE_ARGS)
		{
			const s32 lo = gpr[op->rs].SL[0];
			const s32 hi = gpr[op->rs].SL[1];
			gpr[op->rd].UL[0] = Common::CountLeadingSignBits(lo) - 1;
			gpr[op->rd].UL[1] = Common::CountLeadingSignBits(hi) - 1;
			EE_NEXT();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_AND(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] & gpr[op->rt].UD[0];
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_OR(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] | gpr[op->rt].UD[0];
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_XOR(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] ^ gpr[op->rt].UD[0];
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_NOR(EE_ARGS)
		{
			gpr[op->rd].UD[0] = ~(gpr[op->rs].UD[0] | gpr[op->rt].UD[0]);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SLT(EE_ARGS)
		{
			gpr[op->rd].UD[0] = (gpr[op->rs].SD[0] < gpr[op->rt].SD[0]) ? 1u : 0u;
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SLTU(EE_ARGS)
		{
			gpr[op->rd].UD[0] = (gpr[op->rs].UD[0] < gpr[op->rt].UD[0]) ? 1u : 0u;
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_MOVZ(EE_ARGS)
		{
			if (gpr[op->rt].UD[0] == 0)
				gpr[op->rd].UD[0] = gpr[op->rs].UD[0];
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_MOVN(EE_ARGS)
		{
			if (gpr[op->rt].UD[0] != 0)
				gpr[op->rd].UD[0] = gpr[op->rs].UD[0];
			EE_NEXT_OR_SUCC();
		}

		// Hot COP0 / COP1 register transfers.
		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_MTC1(EE_ARGS)
		{
			fpuRegs.fpr[op->rd].SetWord(gpr[op->rt].UL[0]);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_MFC1(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(fpuRegs.fpr[op->rs].Word());
			EE_NEXT_OR_SUCC();
		}

		/*	COP1 .S ops: fd in rd, fs in rs, ft in rt. The adder and multiplier
			run EeFpuModel::Chop in any host round mode; anything it declines goes to
			the interpreter's own op, which runs the full model. */
		static constexpr u32 kFcrOU = 0x00008000u | 0x00004000u;
		static constexpr u32 kFcrC = 0x00800000u;

		EE_TAPE_COLD static EE_RET_TYPE Slow_Cop1(EE_ARGS)
		{
			const u32 slot = blk->pool_offset + op->meta;
			cpuRegs.code = g_ee_pool_code[slot];
			g_ee_pool_fn[slot]();
			EE_NEXT();
		}

		template <bool IsSub, bool ToAcc, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_AddSubS(EE_ARGS)
		{
			const u32 fs = fpuRegs.fpr[op->rs].Word();
			const u32 ft = fpuRegs.fpr[op->rt].Word();
			if (!EeFpuModel::Chop::AddSubOperand(fs) || !EeFpuModel::Chop::AddSubOperand(ft)) [[unlikely]]
				EE_TAIL(Slow_Cop1);
			const u32 r = EeFpuModel::Chop::AddSub(fs, ft, IsSub);
			if constexpr (ToAcc)
				fpuRegs.ACC.SetWord(r);
			else
				fpuRegs.fpr[op->rd].SetWord(r);
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT_OR_SUCC();
		}

		template <bool ToAcc, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_MulS(EE_ARGS)
		{
			u32 r;
			if (!EeFpuModel::Chop::Mul(fpuRegs.fpr[op->rs].Word(), fpuRegs.fpr[op->rt].Word(), r)) [[unlikely]]
				EE_TAIL(Slow_Cop1);
			if constexpr (ToAcc)
				fpuRegs.ACC.SetWord(r);
			else
				fpuRegs.fpr[op->rd].SetWord(r);
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT_OR_SUCC();
		}

		template <bool IsSub, bool ToAcc>
		static EE_RET_TYPE Op_MaddSubS(EE_ARGS)
		{
			u32 r;
			if (!EeFpuModel::Chop::MulAdd(fpuRegs.ACC.Word(), fpuRegs.fpr[op->rs].Word(),
					fpuRegs.fpr[op->rt].Word(), IsSub, r)) [[unlikely]]
				EE_TAIL(Slow_Cop1);
			if constexpr (ToAcc)
				fpuRegs.ACC.SetWord(r);
			else
				fpuRegs.fpr[op->rd].SetWord(r);
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_ABS_S(EE_ARGS)
		{
			fpuRegs.fpr[op->rd].SetWord(fpuRegs.fpr[op->rs].Word() & 0x7FFFFFFFu);
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_NEG_S(EE_ARGS)
		{
			fpuRegs.fpr[op->rd].SetWord(fpuRegs.fpr[op->rs].Word() ^ 0x80000000u);
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_MOV_S(EE_ARGS)
		{
			fpuRegs.fpr[op->rd].SetWord(fpuRegs.fpr[op->rs].Word());
			EE_NEXT_OR_SUCC();
		}

		template <bool IsMax>
		static __fi u32 MaxMinWord(u32 fs, u32 ft)
		{
			const s32 a = static_cast<s32>(fs);
			const s32 b = static_cast<s32>(ft);
			// fp_max/fp_min: two negatives order backwards as integers.
			const bool pick_max = IsMax != (a < 0 && b < 0);
			return static_cast<u32>(pick_max ? std::max(a, b) : std::min(a, b));
		}

		template <bool IsMax>
		static EE_RET_TYPE Op_MaxMinS(EE_ARGS)
		{
			fpuRegs.fpr[op->rd].SetWord(MaxMinWord<IsMax>(fpuRegs.fpr[op->rs].Word(), fpuRegs.fpr[op->rt].Word()));
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT();
		}

		// Keep EE rounding and operand order. Commit neither result until both
		// operations succeed, so the full interpreter can replay the pair on a miss.
		template <u32 Func>
		static __fi bool EvaluateCop1(u32 fs, u32 ft, u32& result)
		{
			if constexpr (Func == 2)
				return EeFpuModel::Chop::Mul(fs, ft, result);
			else if constexpr (Func <= 1)
			{
				if (!EeFpuModel::Chop::AddSubOperand(fs) || !EeFpuModel::Chop::AddSubOperand(ft))
					return false;
				result = EeFpuModel::Chop::AddSub(fs, ft, Func == 1);
			}
			else
				result = MaxMinWord<Func == 0x28>(fs, ft);
			return true;
		}

		template <u32 First, u32 Second, bool Forward>
		static EE_RET_TYPE Op_Cop1Pair(EE_ARGS)
		{
			u32 a, b;
			if (!EvaluateCop1<First>(fpuRegs.fpr[op->rs].Word(), fpuRegs.fpr[op->rt].Word(), a)) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const auto operand = [&](u32 reg) {
				if constexpr (Forward)
				{
					if (reg == op->rd)
						return a;
				}
				return fpuRegs.fpr[reg].Word();
			};
			if (!EvaluateCop1<Second>(operand((op->imm >> 11) & 31), operand((op->imm >> 16) & 31), b)) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			fpuRegs.fpr[op->rd].SetWord(a);
			fpuRegs.fpr[(op->imm >> 6) & 31].SetWord(b);
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_CVT_W_S(EE_ARGS)
		{
			const u32 fs = fpuRegs.fpr[op->rs].Word();
			u32 r;
			if ((fs & 0x7F800000u) <= 0x4E800000u)
				r = static_cast<u32>(static_cast<s32>(std::bit_cast<float>(fs)));
			else
				r = (fs & 0x80000000u) ? 0x80000000u : 0x7FFFFFFFu;
			fpuRegs.fpr[op->rd].SetWord(r);
			EE_NEXT();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_CVT_S_W(EE_ARGS)
		{
			const s32 w = static_cast<s32>(fpuRegs.fpr[op->rs].Word());
			fpuRegs.fpr[op->rd].SetWord(std::bit_cast<u32>(static_cast<float>(w)));
			EE_NEXT_OR_SUCC();
		}

		// C_cond_S on eeToDouble's values: a zero exponent field is zero, and the
		// rest order as sign-magnitude integers.
		static __fi s32 Cop1CompareKey(u32 w)
		{
			const s32 mag = static_cast<s32>(w & 0x7FFFFFFFu);
			return (w & 0x7F800000u) == 0 ? 0 : (w & 0x80000000u) ? -mag : mag;
		}

		template <u32 Cond> // 0 F, 1 EQ, 2 LT, 3 LE
		static EE_RET_TYPE Op_CmpS(EE_ARGS)
		{
			bool c = false;
			if constexpr (Cond != 0)
			{
				const s32 a = Cop1CompareKey(fpuRegs.fpr[op->rs].Word());
				const s32 b = Cop1CompareKey(fpuRegs.fpr[op->rt].Word());
				c = Cond == 1 ? a == b : Cond == 2 ? a < b : a <= b;
			}
			fpuRegs.fprc[31] = c ? (fpuRegs.fprc[31] | kFcrC) : (fpuRegs.fprc[31] & ~kFcrC);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_MFC0_Status(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(cpuRegs.CP0.r[12] & 0xF0C79C1Fu);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_MFC0_Simple(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(cpuRegs.CP0.r[op->rs]);
			EE_NEXT();
		}

		// Hot shift handlers (const shifts hold value reg in op->rs, amount in op->rt).
		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SLL(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].UL[0] << op->rt);
			EE_NEXT_OR_SUCC();
		}

		// A scaled index or packed field followed by its consumer. The shift
		// destination stays visible, including when both source operands alias it.
		template <bool Wide, bool Add>
		static EE_RET_TYPE Op_ShiftCombine(EE_ARGS)
		{
			const u32 shift = op->imm & 63;
			const u32 dst = op->imm >> 6;
			if constexpr (Wide)
				gpr[op->rd].UD[0] = gpr[op->rs].UD[0] << shift;
			else
				gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].UL[0] << shift);
			if constexpr (Add)
				gpr[dst].SD[0] = static_cast<s32>(gpr[op->rd].UL[0] + gpr[op->rt].UL[0]);
			else
				gpr[dst].UD[0] = gpr[op->rd].UD[0] | gpr[op->rt].UD[0];
			EE_NEXT();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SRL(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].UL[0] >> op->rt);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SRA(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].SL[0] >> op->rt);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_DSLL(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] << op->rt;
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_DSRL(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] >> op->rt;
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_DSRA(EE_ARGS)
		{
			gpr[op->rd].SD[0] = gpr[op->rs].SD[0] >> op->rt;
			EE_NEXT_OR_SUCC();
		}

		static EE_RET_TYPE Op_SLLV(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rt].UL[0] << (gpr[op->rs].UL[0] & 0x1Fu));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SRLV(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rt].UL[0] >> (gpr[op->rs].UL[0] & 0x1Fu));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SRAV(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rt].SL[0] >> (gpr[op->rs].UL[0] & 0x1Fu));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DSLLV(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rt].UD[0] << (gpr[op->rs].UL[0] & 0x3Fu);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DSRLV(EE_ARGS)
		{
			gpr[op->rd].UD[0] = gpr[op->rt].UD[0] >> (gpr[op->rs].UL[0] & 0x3Fu);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DSRAV(EE_ARGS)
		{
			gpr[op->rd].SD[0] = gpr[op->rt].SD[0] >> (gpr[op->rs].UL[0] & 0x3Fu);
			EE_NEXT();
		}

		// Hot load / store handlers (inline VTLB direct-RAM fastpath).
		template <typename T, bool Signed, u32 AlignMask, bool WriteDest, bool TimerSync, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_Load(EE_ARGS)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if constexpr (AlignMask != 0)
			{
				if (addr & AlignMask) [[unlikely]]
					EE_TAIL(Slow_AddrErr<false>);
			}
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_Read<T, Signed, WriteDest, TimerSync>);
			if constexpr (WriteDest)
			{
				if constexpr (Signed)
					gpr[op->rd].SD[0] = *reinterpret_cast<const std::make_signed_t<T>*>(p);
				else
					gpr[op->rd].UD[0] = static_cast<u64>(*reinterpret_cast<const T*>(p));
			}
			EE_NEXT_OR_SUCC();
		}

		template <bool WriteDest, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_LQ(EE_ARGS)
		{
			const u32 addr = (gpr[op->rs].UL[0] + op->imm) & ~0xFu;
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_LQ<WriteDest>);
			if constexpr (WriteDest)
				r128_store(&gpr[op->rd].UQ, r128_load(reinterpret_cast<const void*>(p)));
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_LWC1(EE_ARGS)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if (addr & 3u) [[unlikely]]
				EE_TAIL(Slow_Lwc1Swc1Unaligned<false>);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_LWC1);
			fpuRegs.fpr[op->rd].SetWord(*reinterpret_cast<const u32*>(p));
			EE_NEXT_OR_SUCC();
		}

		template <typename T, u32 AlignMask, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_Store(EE_ARGS)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if constexpr (AlignMask != 0)
			{
				if (addr & AlignMask) [[unlikely]]
					EE_TAIL(Slow_AddrErr<true>);
			}
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_Write<T>);
			if constexpr (sizeof(T) == 1)
				*reinterpret_cast<u8*>(p) = gpr[op->rt].UC[0];
			else if constexpr (sizeof(T) == 2)
				*reinterpret_cast<u16*>(p) = gpr[op->rt].US[0];
			else if constexpr (sizeof(T) == 4)
				*reinterpret_cast<u32*>(p) = gpr[op->rt].UL[0];
			else
				*reinterpret_cast<u64*>(p) = gpr[op->rt].UD[0];
			const uptr off = p - ctx->eeMemBase;
			if (off < kTrackedRamBytes) [[likely]]
			{
				const u32 page = static_cast<u32>(off >> 12);
				if ((ctx->codePageBits[page >> 6] & (1ULL << (page & 63))) != 0) [[unlikely]]
					EE_TAIL(Slow_SmcWrite);
			}
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SQ(EE_ARGS)
		{
			const u32 addr = (gpr[op->rs].UL[0] + op->imm) & ~0xFu;
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_SQ);
			r128_store(reinterpret_cast<void*>(p), r128_load(&gpr[op->rt].UQ));
			const uptr off = p - ctx->eeMemBase;
			if (off < kTrackedRamBytes) [[likely]]
			{
				const u32 page = static_cast<u32>(off >> 12);
				if ((ctx->codePageBits[page >> 6] & (1ULL << (page & 63))) != 0) [[unlikely]]
					EE_TAIL(Slow_SmcWrite);
			}
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SWC1(EE_ARGS)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if (addr & 3u) [[unlikely]]
				EE_TAIL(Slow_Lwc1Swc1Unaligned<true>);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_SWC1);
			*reinterpret_cast<u32*>(p) = fpuRegs.fpr[op->rt].Word();
			const uptr off = p - ctx->eeMemBase;
			if (off < kTrackedRamBytes) [[likely]]
			{
				const u32 page = static_cast<u32>(off >> 12);
				if ((ctx->codePageBits[page >> 6] & (1ULL << (page & 63))) != 0) [[unlikely]]
					EE_TAIL(Slow_SmcWrite);
			}
			EE_NEXT_OR_SUCC();
		}

		// Fused contiguous load/store pair handlers (1 VTLB lookup, pre-store SMC guard).
		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SQ2(EE_ARGS)
		{
			const u32 addr = (gpr[op->rs].UL[0] + op->imm) & ~0xFu;
			if ((addr & 0xFFFu) > 0xFE0u) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr off = p - ctx->eeMemBase;
			if (off < kTrackedRamBytes) [[likely]]
			{
				const u32 page = static_cast<u32>(off >> 12);
				if ((ctx->codePageBits[page >> 6] & (1ULL << (page & 63))) != 0) [[unlikely]]
					EE_TAIL(Slow_PairFallback);
			}
			r128_store(reinterpret_cast<void*>(p), r128_load(&gpr[op->rt].UQ));
			r128_store(reinterpret_cast<void*>(p + 16), r128_load(&gpr[op->rd].UQ));
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_LQ2(EE_ARGS)
		{
			const u32 addr = (gpr[op->rs].UL[0] + op->imm) & ~0xFu;
			if ((addr & 0xFFFu) > 0xFE0u) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			r128_store(&gpr[op->rd].UQ, r128_load(reinterpret_cast<const void*>(p)));
			r128_store(&gpr[op->rt].UQ, r128_load(reinterpret_cast<const void*>(p + 16)));
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SD2(EE_ARGS)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if ((addr & 7u) != 0 || (addr & 0xFFFu) > 0xFF0u) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr off = p - ctx->eeMemBase;
			if (off < kTrackedRamBytes) [[likely]]
			{
				const u32 page = static_cast<u32>(off >> 12);
				if ((ctx->codePageBits[page >> 6] & (1ULL << (page & 63))) != 0) [[unlikely]]
					EE_TAIL(Slow_PairFallback);
			}
			*reinterpret_cast<u64*>(p) = gpr[op->rt].UD[0];
			*reinterpret_cast<u64*>(p + 8) = gpr[op->rd].UD[0];
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_LD2(EE_ARGS)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if ((addr & 7u) != 0 || (addr & 0xFFFu) > 0xFF0u) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			gpr[op->rd].UD[0] = *reinterpret_cast<const u64*>(p);
			gpr[op->rt].UD[0] = *reinterpret_cast<const u64*>(p + 8);
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SWC1_2(EE_ARGS)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if ((addr & 3u) != 0 || (addr & 0xFFFu) > 0xFF8u) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr off = p - ctx->eeMemBase;
			if (off < kTrackedRamBytes) [[likely]]
			{
				const u32 page = static_cast<u32>(off >> 12);
				if ((ctx->codePageBits[page >> 6] & (1ULL << (page & 63))) != 0) [[unlikely]]
					EE_TAIL(Slow_PairFallback);
			}
			*reinterpret_cast<u32*>(p) = fpuRegs.fpr[op->rt].Word();
			*reinterpret_cast<u32*>(p + 4) = fpuRegs.fpr[op->rd].Word();
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_LWC1_2(EE_ARGS)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if ((addr & 3u) != 0 || (addr & 0xFFFu) > 0xFF8u) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			fpuRegs.fpr[op->rd].SetWord(*reinterpret_cast<const u32*>(p));
			fpuRegs.fpr[op->rt].SetWord(*reinterpret_cast<const u32*>(p + 4));
			EE_NEXT_OR_SUCC();
		}

		// A run of one load or store op on one base with consecutive offsets: one lookup
		// and one code page check for the whole run. imm always names the lowest
		// address. Sequential quads use rt as the register at that address.
		enum class TransferBank { Gpr, UnsignedHalf, Cop1, Cop2 };
		static constexpr u8 kDescendingRun = 0x80;
		template <u32 Size, bool Store, TransferBank Bank = TransferBank::Gpr, bool Sequential = false>
		static EE_RET_TYPE Op_TransferRun(EE_ARGS)
		{
			constexpr bool Cop2 = Bank == TransferBank::Cop2;
			u32 addr = gpr[op->rs].UL[0] + op->imm;
			if constexpr (Cop2)
			{
				// LQC2/SQC2 keep the low address bits. A running VU0 needs
				// per-instruction synchronization before touching its registers.
				static_assert(Size == 16);
				if (VU0.VI[REG_VPU_STAT].UL & 1) [[unlikely]]
					EE_TAIL(Slow_PairFallback<true>);
			}
			else if constexpr (Size == 16)
				addr &= ~0xFu;
			else if (addr & (Size - 1u)) [[unlikely]]
				EE_TAIL(Slow_PairFallback<true>);
			if ((addr & 0xFFFu) + op->rd * Size > 0x1000u) [[unlikely]]
				EE_TAIL(Slow_PairFallback<true>);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_PairFallback<true>);
			if constexpr (Store)
			{
				const uptr off = p - ctx->eeMemBase;
				if (off < kTrackedRamBytes) [[likely]]
				{
					const u32 page = static_cast<u32>(off >> 12);
					if ((ctx->codePageBits[page >> 6] & (1ULL << (page & 63))) != 0) [[unlikely]]
						EE_TAIL(Slow_PairFallback<true>);
				}
			}
			// Adjacent GPR/VF quadwords occupy the same byte layout as guest RAM.
			// Copy fixed-size chunks without reading the cached instruction stream.
			if constexpr (Size == 16 && Sequential)
			{
				static_assert(sizeof(GPR_reg) == 16 && sizeof(VECTOR) == 16);
				u8* const regs = reinterpret_cast<u8*>(Cop2 ? static_cast<void*>(VU0.VF) : static_cast<void*>(gpr)) + op->rt * 16u;
				u8* const data = reinterpret_cast<u8*>(p);
				u8* const dst = Store ? data : regs;
				const u8* const src = Store ? regs : data;
				const u32 bytes = op->rd * 16u;
				u32 i = 0;
				for (; i + 64u <= bytes; i += 64u)
					std::memcpy(dst + i, src + i, 64);
				if (bytes & 32u)
				{
					std::memcpy(dst + i, src + i, 32);
					i += 32;
				}
				if (bytes & 16u)
					std::memcpy(dst + i, src + i, 16);
				EE_NEXT();
			}
			const u32* const code = &g_ee_pool_code[blk->pool_offset + op->meta];
			const u32 n = op->rd;
			// Keep guest order even if two loads write the same register.
			const bool descending = (op->rt & kDescendingRun) != 0;
			const sptr step = descending ? -static_cast<sptr>(Size) : Size;
			uptr m = descending ? p + (n - 1u) * Size : p;
			for (u32 i = 0; i < n; ++i, m += step)
			{
				const u32 rt = (code[i] >> 16) & 0x1Fu;
				GPR_reg& r = gpr[rt];
				if constexpr (Cop2 && Store)
					r128_store_unaligned(reinterpret_cast<void*>(m), r128_load(&VU0.VF[rt].UQ));
				else if constexpr (Cop2)
					r128_store(&VU0.VF[rt].UQ, r128_load_unaligned(reinterpret_cast<const void*>(m)));
				else if constexpr (Bank == TransferBank::Cop1 && Store)
					*reinterpret_cast<u32*>(m) = fpuRegs.fpr[rt].Word();
				else if constexpr (Bank == TransferBank::Cop1)
					fpuRegs.fpr[rt].SetWord(*reinterpret_cast<const u32*>(m));
				else if constexpr (Size == 2 && Store)
					*reinterpret_cast<u16*>(m) = r.US[0];
				else if constexpr (Bank == TransferBank::UnsignedHalf)
					r.UD[0] = *reinterpret_cast<const u16*>(m);
				else if constexpr (Size == 2)
					r.SD[0] = *reinterpret_cast<const s16*>(m);
				else if constexpr (Size == 16 && Store)
					r128_store(reinterpret_cast<void*>(m), r128_load(&r.UQ));
				else if constexpr (Size == 16)
					r128_store(&r.UQ, r128_load(reinterpret_cast<const void*>(m)));
				else if constexpr (Size == 8 && Store)
					*reinterpret_cast<u64*>(m) = r.UD[0];
				else if constexpr (Size == 8)
					r.UD[0] = *reinterpret_cast<const u64*>(m);
				else if constexpr (Store)
					*reinterpret_cast<u32*>(m) = r.UL[0];
				else
					r.SD[0] = *reinterpret_cast<const s32*>(m);
			}
			EE_NEXT();
		}

		// Hot 128-bit packed MMI handlers (ARM64 NEON, frameless direct-threaded).
#if defined(__aarch64__) || defined(_M_ARM64)
		// Decode independent pairs in masks, color packing and comparisons as
		// one dispatch. Both destinations are architectural, including aliases.
		template <u32 Function>
		static EE_RET_TYPE Op_PackedPair(EE_ARGS)
		{
			const auto apply = [](uint32x4_t a, uint32x4_t b) {
				if constexpr (Function == 0x0A8)
					return vceqq_u32(a, b);
				else if constexpr (Function == 0x489)
					return vandq_u32(a, b);
				else if constexpr (Function == 0x4C9)
					return veorq_u32(a, b);
				else
					return vorrq_u32(a, b);
			};
			const auto first = apply(vld1q_u32(gpr[op->rs].UL), vld1q_u32(gpr[op->rt].UL));
			const auto second = apply(vld1q_u32(gpr[(op->imm >> 21) & 31].UL), vld1q_u32(gpr[(op->imm >> 16) & 31].UL));
			vst1q_u32(gpr[op->rd].UL, first);
			vst1q_u32(gpr[(op->imm >> 11) & 31].UL, second);
			EE_NEXT();
		}

#define EE_MMI_BIN(Name, LoadFn, Field, StoreFn, Expr) \
		static EE_RET_TYPE Op_##Name(EE_ARGS) \
		{ \
			const auto rs = LoadFn(gpr[op->rs].Field); \
			const auto rt = LoadFn(gpr[op->rt].Field); \
			StoreFn(gpr[op->rd].Field, (Expr)); \
			EE_NEXT(); \
		}

		EE_MMI_BIN(PADDW, vld1q_u32, UL, vst1q_u32, vaddq_u32(rs, rt))
		EE_MMI_BIN(PSUBW, vld1q_u32, UL, vst1q_u32, vsubq_u32(rs, rt))
		EE_MMI_BIN(PADDH, vld1q_u16, US, vst1q_u16, vaddq_u16(rs, rt))
		EE_MMI_BIN(PSUBH, vld1q_u16, US, vst1q_u16, vsubq_u16(rs, rt))
		EE_MMI_BIN(PADDB, vld1q_u8, UC, vst1q_u8, vaddq_u8(rs, rt))
		EE_MMI_BIN(PSUBB, vld1q_u8, UC, vst1q_u8, vsubq_u8(rs, rt))
		EE_MMI_BIN(PADDSW, vld1q_s32, SL, vst1q_s32, vqaddq_s32(rs, rt))
		EE_MMI_BIN(PSUBSW, vld1q_s32, SL, vst1q_s32, vqsubq_s32(rs, rt))
		EE_MMI_BIN(PADDSH, vld1q_s16, SS, vst1q_s16, vqaddq_s16(rs, rt))
		EE_MMI_BIN(PSUBSH, vld1q_s16, SS, vst1q_s16, vqsubq_s16(rs, rt))
		EE_MMI_BIN(PADDSB, vld1q_s8, SC, vst1q_s8, vqaddq_s8(rs, rt))
		EE_MMI_BIN(PSUBSB, vld1q_s8, SC, vst1q_s8, vqsubq_s8(rs, rt))
		EE_MMI_BIN(PADDUW, vld1q_u32, UL, vst1q_u32, vqaddq_u32(rs, rt))
		EE_MMI_BIN(PSUBUW, vld1q_u32, UL, vst1q_u32, vqsubq_u32(rs, rt))
		EE_MMI_BIN(PADDUH, vld1q_u16, US, vst1q_u16, vqaddq_u16(rs, rt))
		EE_MMI_BIN(PSUBUH, vld1q_u16, US, vst1q_u16, vqsubq_u16(rs, rt))
		EE_MMI_BIN(PADDUB, vld1q_u8, UC, vst1q_u8, vqaddq_u8(rs, rt))
		EE_MMI_BIN(PSUBUB, vld1q_u8, UC, vst1q_u8, vqsubq_u8(rs, rt))
		EE_MMI_BIN(PADSBH, vld1q_u16, US, vst1q_u16,
			vcombine_u16(vsub_u16(vget_low_u16(rs), vget_low_u16(rt)),
				vadd_u16(vget_high_u16(rs), vget_high_u16(rt))))

		EE_MMI_BIN(PMAXW, vld1q_s32, SL, vst1q_s32, vmaxq_s32(rs, rt))
		EE_MMI_BIN(PMINW, vld1q_s32, SL, vst1q_s32, vminq_s32(rs, rt))
		EE_MMI_BIN(PMAXH, vld1q_s16, SS, vst1q_s16, vmaxq_s16(rs, rt))
		EE_MMI_BIN(PMINH, vld1q_s16, SS, vst1q_s16, vminq_s16(rs, rt))
		EE_MMI_BIN(PCGTW, vld1q_s32, SL, vst1q_s32, vreinterpretq_s32_u32(vcgtq_s32(rs, rt)))
		EE_MMI_BIN(PCGTH, vld1q_s16, SS, vst1q_s16, vreinterpretq_s16_u16(vcgtq_s16(rs, rt)))
		EE_MMI_BIN(PCGTB, vld1q_s8, SC, vst1q_s8, vreinterpretq_s8_u8(vcgtq_s8(rs, rt)))
		EE_MMI_BIN(PCEQW, vld1q_u32, UL, vst1q_u32, vceqq_u32(rs, rt))
		EE_MMI_BIN(PCEQH, vld1q_u16, US, vst1q_u16, vceqq_u16(rs, rt))
		EE_MMI_BIN(PCEQB, vld1q_u8, UC, vst1q_u8, vceqq_u8(rs, rt))

		EE_MMI_BIN(PAND, vld1q_u32, UL, vst1q_u32, vandq_u32(rs, rt))
		EE_MMI_BIN(POR, vld1q_u32, UL, vst1q_u32, vorrq_u32(rs, rt))
		EE_MMI_BIN(PXOR, vld1q_u32, UL, vst1q_u32, veorq_u32(rs, rt))
		EE_MMI_BIN(PNOR, vld1q_u32, UL, vst1q_u32, vmvnq_u32(vorrq_u32(rs, rt)))

		EE_MMI_BIN(PEXTLW, vld1q_u32, UL, vst1q_u32, vzip1q_u32(rt, rs))
		EE_MMI_BIN(PEXTUW, vld1q_u32, UL, vst1q_u32, vzip2q_u32(rt, rs))
		EE_MMI_BIN(PEXTLH, vld1q_u16, US, vst1q_u16, vzip1q_u16(rt, rs))
		EE_MMI_BIN(PEXTUH, vld1q_u16, US, vst1q_u16, vzip2q_u16(rt, rs))
		EE_MMI_BIN(PEXTLB, vld1q_u8, UC, vst1q_u8, vzip1q_u8(rt, rs))
		EE_MMI_BIN(PEXTUB, vld1q_u8, UC, vst1q_u8, vzip2q_u8(rt, rs))
		EE_MMI_BIN(PPACW, vld1q_u32, UL, vst1q_u32, vuzp1q_u32(rt, rs))
		EE_MMI_BIN(PPACH, vld1q_u16, US, vst1q_u16, vuzp1q_u16(rt, rs))
		EE_MMI_BIN(PPACB, vld1q_u8, UC, vst1q_u8, vuzp1q_u8(rt, rs))
		EE_MMI_BIN(PCPYLD, vld1q_u64, UD, vst1q_u64, vzip1q_u64(rt, rs))
		EE_MMI_BIN(PCPYUD, vld1q_u64, UD, vst1q_u64, vzip2q_u64(rs, rt))
		EE_MMI_BIN(PINTH, vld1q_u16, US, vst1q_u16, vzip1q_u16(rt, vextq_u16(rs, rs, 4)))
		EE_MMI_BIN(PINTEH, vld1q_u16, US, vst1q_u16, vtrn1q_u16(rt, rs))
#undef EE_MMI_BIN

		static EE_RET_TYPE Op_PABSW(EE_ARGS)
		{
			vst1q_s32(gpr[op->rd].SL, vqabsq_s32(vld1q_s32(gpr[op->rt].SL)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PABSH(EE_ARGS)
		{
			vst1q_s16(gpr[op->rd].SS, vqabsq_s16(vld1q_s16(gpr[op->rt].SS)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PREVH(EE_ARGS)
		{
			vst1q_u16(gpr[op->rd].US, vrev64q_u16(vld1q_u16(gpr[op->rt].US)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PCPYH(EE_ARGS)
		{
			static constexpr u8 kIdx[16] = {0, 1, 0, 1, 0, 1, 0, 1, 8, 9, 8, 9, 8, 9, 8, 9};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PEXCH(EE_ARGS)
		{
			static constexpr u8 kIdx[16] = {0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PEXEH(EE_ARGS)
		{
			static constexpr u8 kIdx[16] = {4, 5, 2, 3, 0, 1, 6, 7, 12, 13, 10, 11, 8, 9, 14, 15};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PEXCW(EE_ARGS)
		{
			static constexpr u8 kIdx[16] = {0, 1, 2, 3, 8, 9, 10, 11, 4, 5, 6, 7, 12, 13, 14, 15};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PEXEW(EE_ARGS)
		{
			static constexpr u8 kIdx[16] = {8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3, 12, 13, 14, 15};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PROT3W(EE_ARGS)
		{
			static constexpr u8 kIdx[16] = {4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3, 12, 13, 14, 15};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PEXT5(EE_ARGS)
		{
			const uint32x4_t v = vld1q_u32(gpr[op->rt].UL);
			const uint32x4_t r = vshlq_n_u32(vandq_u32(v, vdupq_n_u32(0x0000001Fu)), 3);
			const uint32x4_t g = vshlq_n_u32(vandq_u32(v, vdupq_n_u32(0x000003E0u)), 6);
			const uint32x4_t b = vshlq_n_u32(vandq_u32(v, vdupq_n_u32(0x00007C00u)), 9);
			const uint32x4_t a = vshlq_n_u32(vandq_u32(v, vdupq_n_u32(0x00008000u)), 16);
			vst1q_u32(gpr[op->rd].UL, vorrq_u32(vorrq_u32(r, g), vorrq_u32(b, a)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PPAC5(EE_ARGS)
		{
			const uint32x4_t v = vld1q_u32(gpr[op->rt].UL);
			const uint32x4_t r = vandq_u32(vshrq_n_u32(v, 3), vdupq_n_u32(0x0000001Fu));
			const uint32x4_t g = vandq_u32(vshrq_n_u32(v, 6), vdupq_n_u32(0x000003E0u));
			const uint32x4_t b = vandq_u32(vshrq_n_u32(v, 9), vdupq_n_u32(0x00007C00u));
			const uint32x4_t a = vandq_u32(vshrq_n_u32(v, 16), vdupq_n_u32(0x00008000u));
			vst1q_u32(gpr[op->rd].UL, vorrq_u32(vorrq_u32(r, g), vorrq_u32(b, a)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSLLH(EE_ARGS)
		{
			vst1q_u16(gpr[op->rd].US, vshlq_u16(vld1q_u16(gpr[op->rs].US), vdupq_n_s16(static_cast<s16>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRLH(EE_ARGS)
		{
			vst1q_u16(gpr[op->rd].US, vshlq_u16(vld1q_u16(gpr[op->rs].US), vdupq_n_s16(-static_cast<s16>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRAH(EE_ARGS)
		{
			vst1q_s16(gpr[op->rd].SS, vshlq_s16(vld1q_s16(gpr[op->rs].SS), vdupq_n_s16(-static_cast<s16>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSLLW(EE_ARGS)
		{
			vst1q_u32(gpr[op->rd].UL, vshlq_u32(vld1q_u32(gpr[op->rs].UL), vdupq_n_s32(static_cast<s32>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRLW(EE_ARGS)
		{
			vst1q_u32(gpr[op->rd].UL, vshlq_u32(vld1q_u32(gpr[op->rs].UL), vdupq_n_s32(-static_cast<s32>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRAW(EE_ARGS)
		{
			vst1q_s32(gpr[op->rd].SL, vshlq_s32(vld1q_s32(gpr[op->rs].SL), vdupq_n_s32(-static_cast<s32>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSLLVW(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s64>(static_cast<s32>(gpr[op->rt].UL[0] << (gpr[op->rs].UL[0] & 0x1Fu)));
			gpr[op->rd].SD[1] = static_cast<s64>(static_cast<s32>(gpr[op->rt].UL[2] << (gpr[op->rs].UL[2] & 0x1Fu)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRLVW(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s64>(static_cast<s32>(gpr[op->rt].UL[0] >> (gpr[op->rs].UL[0] & 0x1Fu)));
			gpr[op->rd].SD[1] = static_cast<s64>(static_cast<s32>(gpr[op->rt].UL[2] >> (gpr[op->rs].UL[2] & 0x1Fu)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRAVW(EE_ARGS)
		{
			gpr[op->rd].SD[0] = static_cast<s64>(gpr[op->rt].SL[0] >> (gpr[op->rs].UL[0] & 0x1Fu));
			gpr[op->rd].SD[1] = static_cast<s64>(gpr[op->rt].SL[2] >> (gpr[op->rs].UL[2] & 0x1Fu));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PMFHI(EE_ARGS)
		{
			vst1q_u64(gpr[op->rd].UD, vld1q_u64(cpuRegs.HI.UD));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PMFLO(EE_ARGS)
		{
			vst1q_u64(gpr[op->rd].UD, vld1q_u64(cpuRegs.LO.UD));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PMTHI(EE_ARGS)
		{
			vst1q_u64(cpuRegs.HI.UD, vld1q_u64(gpr[op->rs].UD));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PMTLO(EE_ARGS)
		{
			vst1q_u64(cpuRegs.LO.UD, vld1q_u64(gpr[op->rs].UD));
			EE_NEXT();
		}

		template <bool WriteRd>
		static EE_RET_TYPE Op_PMULTH(EE_ARGS)
		{
			const int16x8_t rs = vld1q_s16(gpr[op->rs].SS);
			const int16x8_t rt = vld1q_s16(gpr[op->rt].SS);
			const int32x4_t p_lo = vmull_s16(vget_low_s16(rs), vget_low_s16(rt));
			const int32x4_t p_hi = vmull_high_s16(rs, rt);
			const int32x4_t lo = vcombine_s32(vget_low_s32(p_lo), vget_low_s32(p_hi));
			const int32x4_t hi = vcombine_s32(vget_high_s32(p_lo), vget_high_s32(p_hi));
			vst1q_s32(cpuRegs.LO.SL, lo);
			vst1q_s32(cpuRegs.HI.SL, hi);
			if constexpr (WriteRd)
				vst1q_s32(gpr[op->rd].SL, vtrn1q_s32(lo, hi));
			EE_NEXT();
		}

		template <bool WriteRd, bool Sub>
		static EE_RET_TYPE Op_PMADDH_Sub(EE_ARGS)
		{
			const int16x8_t rs = vld1q_s16(gpr[op->rs].SS);
			const int16x8_t rt = vld1q_s16(gpr[op->rt].SS);
			const int32x4_t p_lo = vmull_s16(vget_low_s16(rs), vget_low_s16(rt));
			const int32x4_t p_hi = vmull_high_s16(rs, rt);
			const int32x4_t lo_p = vcombine_s32(vget_low_s32(p_lo), vget_low_s32(p_hi));
			const int32x4_t hi_p = vcombine_s32(vget_high_s32(p_lo), vget_high_s32(p_hi));
			const int32x4_t lo = Sub ? vsubq_s32(vld1q_s32(cpuRegs.LO.SL), lo_p) : vaddq_s32(vld1q_s32(cpuRegs.LO.SL), lo_p);
			const int32x4_t hi = Sub ? vsubq_s32(vld1q_s32(cpuRegs.HI.SL), hi_p) : vaddq_s32(vld1q_s32(cpuRegs.HI.SL), hi_p);
			vst1q_s32(cpuRegs.LO.SL, lo);
			vst1q_s32(cpuRegs.HI.SL, hi);
			if constexpr (WriteRd)
				vst1q_s32(gpr[op->rd].SL, vtrn1q_s32(lo, hi));
			EE_NEXT();
		}

		template <bool WriteRd, bool Sub>
		static EE_RET_TYPE Op_PHMADH_Sub(EE_ARGS)
		{
			const int16x8_t rs = vld1q_s16(gpr[op->rs].SS);
			const int16x8_t rt = vld1q_s16(gpr[op->rt].SS);
			const int32x4_t p_lo = vmull_s16(vget_low_s16(rs), vget_low_s16(rt));
			const int32x4_t p_hi = vmull_high_s16(rs, rt);
			const int32x4_t lo_p = vcombine_s32(vget_low_s32(p_lo), vget_low_s32(p_hi));
			const int32x4_t hi_p = vcombine_s32(vget_high_s32(p_lo), vget_high_s32(p_hi));
			const int32x4_t even = vuzp1q_s32(lo_p, hi_p);
			const int32x4_t odd = vuzp2q_s32(lo_p, hi_p);
			const int32x4_t acc = Sub ? vsubq_s32(odd, even) : vaddq_s32(odd, even);
			const int32x4_t odd_out = Sub ? vmvnq_s32(odd) : odd;
			const int32x4_t lo = vzip1q_s32(acc, odd_out);
			const int32x4_t hi = vzip2q_s32(acc, odd_out);
			vst1q_s32(cpuRegs.LO.SL, lo);
			vst1q_s32(cpuRegs.HI.SL, hi);
			if constexpr (WriteRd)
				vst1q_s32(gpr[op->rd].SL, vtrn1q_s32(lo, hi));
			EE_NEXT();
		}
#endif

		EE_TAPE_COLD static EE_RET_TYPE Slow_SpinBackEdge(EE_ARGS);

		template <Exit kExit>
		[[gnu::always_inline]] static EE_RET_TYPE BranchExit(EE_ARGS)
		{
			if (br & kTaken)
			{
				const u32 tar = static_cast<u32>(br);
				if (br & kSlotSlow) [[unlikely]]
					EE_TAIL(Slow_TakenBranchExit);
				if constexpr (kExit == Exit::WaitLoop)
				{
					if (tar == ctx->lastBranchTo && ctx->waitLoopEnabled) [[unlikely]]
						EE_TAIL(Slow_TakenBranchExit);
				}

				const u32 eighths = ctx->exitEighths;
				if (eighths == 0) [[unlikely]]
					EE_TAIL(ScaledExit);

				ctx->lastBranchTo = tar;
				// Taking the branch costs at least a cycle, even when a sync in the block already charged its words.
				const u32 bc = rem + static_cast<u32>(blk->taken_total) * eighths;
				cycle += (bc >> 3);
				rem = bc & 7u;

				if (static_cast<s64>(cycle - cpuRegs.nextEventCycle) >= 0) [[unlikely]]
					EE_TAIL(Slow_TakenEventExit);

				if constexpr (kExit == Exit::Spin)
					EE_TAIL(Slow_SpinBackEdge);

				if (IsChainable(blk->taken_link, tar, ctx)) [[likely]]
					EE_CHAIN_TO(blk->taken_link);
				EE_TAIL(Slow_Chain<true>);
			}

			if (br & kSlotSlow) [[unlikely]]
				EE_STOP();
			EE_TAIL(NotTakenExit);
		}

		static EE_RET_TYPE Op_SkipMpeg(EE_ARGS)
		{
			gpr[2].UD[0] = 1;
			br = kTaken | gpr[31].UL[0];
			EE_TAIL(BranchExit<Exit::Plain>);
		}

#define EE_BRANCH_NEXT() \
	do \
	{ \
		if constexpr (kNext == Exit::OnTape) \
			EE_NEXT_OR_SUCC(); \
		else \
			EE_TAIL(BranchExit<kNext>); \
	} while (0)

		// Hot branch / jump handlers (used when BLOCK_FLAG_HAS_CACHED_DELAY is set).
		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BEQ(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] == gpr[op->rt].SD[0])
			{
				br = kTaken | op->imm;
				EE_BRANCH_NEXT();
			}
			if (static_cast<s64>(cycle - cpuRegs.nextEventCycle) >= 0) [[unlikely]]
				EE_TAIL(Slow_BeqBneNotTaken);
			br = 0;
			EE_BRANCH_NEXT();
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BNE(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] != gpr[op->rt].SD[0])
			{
				br = kTaken | op->imm;
				EE_BRANCH_NEXT();
			}
			if (static_cast<s64>(cycle - cpuRegs.nextEventCycle) >= 0) [[unlikely]]
				EE_TAIL(Slow_BeqBneNotTaken);
			br = 0;
			EE_BRANCH_NEXT();
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BLEZ(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] <= 0)
			{
				br = kTaken | op->imm;
			}
			else
			{
				br = 0;
			}
			EE_BRANCH_NEXT();
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BGTZ(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] > 0)
			{
				br = kTaken | op->imm;
			}
			else
			{
				br = 0;
			}
			EE_BRANCH_NEXT();
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BLTZ(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] < 0)
			{
				br = kTaken | op->imm;
			}
			else
			{
				br = 0;
			}
			EE_BRANCH_NEXT();
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BGEZ(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] >= 0)
			{
				br = kTaken | op->imm;
			}
			else
			{
				br = 0;
			}
			EE_BRANCH_NEXT();
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BLTZAL(EE_ARGS)
		{
			gpr[31].UD[0] = static_cast<u64>(static_cast<u32>(blk->start_pc + ((op->meta + 2u) << 2)));
			if (gpr[op->rs].SD[0] < 0)
			{
				br = kTaken | op->imm;
			}
			else
			{
				br = 0;
			}
			EE_BRANCH_NEXT();
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BGEZAL(EE_ARGS)
		{
			gpr[31].UD[0] = static_cast<u64>(static_cast<u32>(blk->start_pc + ((op->meta + 2u) << 2)));
			if (gpr[op->rs].SD[0] >= 0)
			{
				br = kTaken | op->imm;
			}
			else
			{
				br = 0;
			}
			EE_BRANCH_NEXT();
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BEQL(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] == gpr[op->rt].SD[0])
			{
				br = kTaken | op->imm;
				EE_BRANCH_NEXT();
			}
			EE_TAIL(NotTakenExit);
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BNEL(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] != gpr[op->rt].SD[0])
			{
				br = kTaken | op->imm;
				EE_BRANCH_NEXT();
			}
			EE_TAIL(NotTakenExit);
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BLEZL(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] <= 0)
			{
				br = kTaken | op->imm;
				EE_BRANCH_NEXT();
			}
			EE_TAIL(NotTakenExit);
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BGTZL(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] > 0)
			{
				br = kTaken | op->imm;
				EE_BRANCH_NEXT();
			}
			EE_TAIL(NotTakenExit);
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BLTZL(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] < 0)
			{
				br = kTaken | op->imm;
				EE_BRANCH_NEXT();
			}
			EE_TAIL(NotTakenExit);
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BGEZL(EE_ARGS)
		{
			if (gpr[op->rs].SD[0] >= 0)
			{
				br = kTaken | op->imm;
				EE_BRANCH_NEXT();
			}
			EE_TAIL(NotTakenExit);
		}

		// BC1F, BC1T, BC1FL and BC1TL. Unlike BEQ and BNE, a BC1F or BC1T not taken tests for events only after its delay slot.
		template <bool IfSet, bool Likely, Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_BC1(EE_ARGS)
		{
			if (((fpuRegs.fprc[31] & kFcrC) != 0) == IfSet)
			{
				br = kTaken | op->imm;
				EE_BRANCH_NEXT();
			}
			if constexpr (Likely)
				EE_TAIL(NotTakenExit);
			br = 0;
			EE_BRANCH_NEXT();
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_J(EE_ARGS)
		{
			br = kTaken | op->imm;
			EE_BRANCH_NEXT();
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_JAL(EE_ARGS)
		{
			gpr[31].UD[0] = static_cast<u64>(static_cast<u32>(blk->start_pc + ((op->meta + 2u) << 2)));
			br = kTaken | op->imm;
			EE_BRANCH_NEXT();
		}

		template <Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_JR(EE_ARGS)
		{
			br = kTaken | gpr[op->rs].UL[0];
			EE_BRANCH_NEXT();
		}

		template <bool WriteLink, Exit kNext, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_JALR(EE_ARGS)
		{
			const u32 tar = gpr[op->rs].UL[0];
			if constexpr (WriteLink)
				gpr[op->rd].UD[0] =
					static_cast<u64>(static_cast<u32>(blk->start_pc + ((op->meta + 2u) << 2)));
			br = kTaken | tar;
			EE_BRANCH_NEXT();
		}

		// Compiler-generated calls often pass the last argument in the delay
		// slot; returns restore SP there. Resolve the target before writing the
		// link, then run the slot with the new link visible. Keep the original
		// issue costs and the regular event and wait-loop checks on exit.
		template <bool Indirect, EeTapeFn Slot>
		static EE_RET_TYPE Op_CallWithSlot(EE_ARGS)
		{
			br = kTaken | (Indirect ? gpr[op->rs].UL[0] : op->imm);
			if (op->rd)
				gpr[op->rd].UD[0] = blk->fallthrough_pc;
			const EeTapeOp& slot = op[1];
			if constexpr (Slot == Op_ADDIU<>)
				gpr[slot.rd].SD[0] = static_cast<s32>(gpr[slot.rs].UL[0] + slot.imm);
			else if constexpr (Slot == Op_ADDU<>)
				gpr[slot.rd].SD[0] = static_cast<s32>(gpr[slot.rs].UL[0] + gpr[slot.rt].UL[0]);
			else
			{
				static_assert(Slot == Op_DADDU<>);
				gpr[slot.rd].UD[0] = gpr[slot.rs].UD[0] + gpr[slot.rt].UD[0];
			}
			EE_TAIL(BranchExit<Indirect ? Exit::WaitLoop : Exit::Plain>);
		}

		static bool FuseCallSlot(EeTapeOp& jump, const EeTapeOp& slot, bool wait)
		{
			const bool direct = jump.fn == Op_JAL<Exit::OnTape> && !wait;
			if (!direct && !(wait && (jump.fn == Op_JR<Exit::OnTape> ||
				jump.fn == Op_JALR<true, Exit::OnTape> || jump.fn == Op_JALR<false, Exit::OnTape>)))
				return false;
			if (slot.fn == Op_ADDIU<>)
				jump.fn = direct ? Op_CallWithSlot<false, Op_ADDIU<>> : Op_CallWithSlot<true, Op_ADDIU<>>;
			else if (slot.fn == Op_DADDU<>)
				jump.fn = direct ? Op_CallWithSlot<false, Op_DADDU<>> : Op_CallWithSlot<true, Op_DADDU<>>;
			else if (slot.fn == Op_ADDU<>)
				jump.fn = direct ? Op_CallWithSlot<false, Op_ADDU<>> : Op_CallWithSlot<true, Op_ADDU<>>;
			else
				return false;
			if (direct)
				jump.rd = 31;
			return true;
		}

		// Cold fallbacks and hot chaining block terminators.
		EE_TAPE_COLD static EE_RET_TYPE Op_Generic(EE_ARGS)
		{
			SyncFaultState(op, ctx, blk, br, rem, cycle);
			const u32 idx = op->meta;
			const u32 next_pc = cpuRegs.pc;
			g_ee_pool_fn[blk->pool_offset + idx]();

			if (!ResumeAfterCall(op, ctx, blk, br, rem, cycle)) [[unlikely]]
				EE_STOP();
			if (cpuRegs.pc != next_pc && idx < blk->instruction_count) [[unlikely]]
			{
				const u32 body_end =
					(blk->flags & BLOCK_FLAG_ENDS_WITH_BRANCH) ? (blk->instruction_count - 1u) :
																 blk->instruction_count;
				if ((idx + 1u) < body_end)
				{
					IntMaterializeIssue();
				}
				else if ((blk->flags & BLOCK_FLAG_ENDS_WITH_BRANCH) == 0)
				{
					*ctx->cpuBlockCycles += static_cast<u32>(blk->not_taken_total) * ctx->eighths;
					g_deferred.block = nullptr;
				}
				EE_STOP();
			}
			EE_NEXT();
		}

		// ADD, SUB and ADDI. A result that overflows is left to the interpreter, which traps.
		template <bool Imm, bool Sub>
		static EE_RET_TYPE Op_AddTrap(EE_ARGS)
		{
			const s32 rs = gpr[op->rs].SL[0];
			const s32 rt = static_cast<s32>(Imm ? op->imm : gpr[op->rt].UL[0]);
			s32 sum;
			if (Sub ? __builtin_sub_overflow(rs, rt, &sum) : __builtin_add_overflow(rs, rt, &sum)) [[unlikely]]
				EE_TAIL(Op_Generic);
			gpr[op->rd].SD[0] = sum;
			EE_NEXT();
		}

		// With VU0 idle, COP2_SPECIAL's _vu0FinishMicro returns at once, so the
		// op is its table entry alone. rs picks SPECIAL2 over SPECIAL1, rd the slot.
		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_Cop2Macro(EE_ARGS)
		{
			if (VU0.VI[REG_VPU_STAT].UL & 1) [[unlikely]]
				EE_TAIL(Op_Generic);
			cpuRegs.code = op->imm;
			(op->rs ? Int_COP2SPECIAL2PrintTable : Int_COP2SPECIAL1PrintTable)[op->rd]();
			EE_NEXT_OR_SUCC();
		}

#if VU_NEON_INTERP
		// Sticky lanes of the FMACs since the last one that wrote the flags. Zero wherever the tape can stop.
		static uint32x4_t s_fmac_sticky{};

		// The op's own function, for a lane the kernel leaves undecided or another host rounding mode.
		EE_TAPE_COLD static EE_RET_TYPE Slow_Cop2Fmac(EE_ARGS)
		{
			VU0.statusflag |= VuNeonInterp::StatusFromLanes(s_fmac_sticky) << 6;
			s_fmac_sticky = vdupq_n_u32(0);
			cpuRegs.code = op->imm;
			Int_COP2SPECIAL1PrintTable[op->imm & 0x3Fu]();
			EE_NEXT();
		}

		enum class Fmac : u8
		{
			Add,
			Sub,
			Mul,
			Madd,
			Msub,
		};

		template <bool WriteFlags>
		static __fi void CommitCop2Flags(const EeTapeOp* op, VuNeonInterp::FlagLanes mac, VuNeonInterp::FlagLanes sticky)
		{
			s_fmac_sticky = WriteFlags ? vdupq_n_u32(0) : sticky;
			if constexpr (WriteFlags)
			{
				VuNeonInterp::detail::CommitMac(&VU0, {mac, sticky});
				VU0.code = op->imm;
				VU0.VI[REG_STATUS_FLAG].UL = (VU0.VI[REG_STATUS_FLAG].UL & 0xFF0) | (VU0.statusflag & 0xFCF);
				VU0.VI[REG_MAC_FLAG].UL = VU0.macflag;
			}
		}

		// rd/rs/rt are fd/fs/ft. Lanes 0–3 broadcast, 4 reads ft, 5 reads Q/I. Without WriteFlags a later
		// FMAC writes the flags, and this one only leaves it its sticky lanes.
		template <bool WriteFlags, Fmac Kind, bool ToAcc, u32 Lane>
		static EE_RET_TYPE Op_Cop2Fmac(EE_ARGS)
		{
			using namespace VuNeonInterp;
			using namespace VuNeonInterp::detail;
			if (VU0.VI[REG_VPU_STAT].UL & 1) [[unlikely]]
				EE_TAIL(Op_Generic);
			if (!IsFpcrChopZero()) [[unlikely]]
				EE_TAIL(Slow_Cop2Fmac);
			const u32 xyzw = (op->imm >> 21) & 0xFu;
			const uint32x4_t fs = vld1q_u32(VU0.VF[op->rs].UL);
			// Both SPECIAL encodings use bit 1 to distinguish I from Q.
			// Read the live register here, never its value at decode time.
			const u32* const ft = Lane == 5 ? &VU0.VI[(op->imm & 2u) ? REG_I : REG_Q].UL : VU0.VF[op->rt].UL;
			constexpr u32 index = Lane == 5 ? 0 : Lane;
			uint32x4_t undecided, res, product;
			if constexpr (Kind == Fmac::Add || Kind == Fmac::Sub)
			{
				res = AddSubLanes(fs, Lane == 4 ? vld1q_u32(ft) : vld1q_dup_u32(ft + index), Kind == Fmac::Sub, undecided);
				product = res;
			}
			else
			{
				if constexpr (Lane == 4)
					product = MulLanes(fs, vld1q_u32(ft), undecided);
				else
					product = MulLanes(fs, ft[index], undecided);
				res = Kind == Fmac::Mul ? product : AccumulateLanes(vld1q_u32(VU0.ACC.UL), product, Kind == Fmac::Msub, undecided);
			}
			if (AnyLane(undecided, xyzw)) [[unlikely]]
				EE_TAIL(Slow_Cop2Fmac);

			StoreMasked(ToAcc ? VU0.ACC.UL : VU0.VF[op->rd].UL, res, xyzw);
			const FlagLanes mac = FastLanes(res, xyzw);
			FlagLanes sticky = OrLanes(s_fmac_sticky, mac);
			if constexpr (Kind == Fmac::Madd || Kind == Fmac::Msub)
				sticky = OrLanes(sticky, FastLanes(product, xyzw));
			CommitCop2Flags<WriteFlags>(op, mac, sticky);
			EE_NEXT();
		}

		// A three-column transform leaves XY in ACC; a four-column one leaves XYZ.
		// Don't commit either output until all participating lanes are decided:
		// exceptional arithmetic must be able to replay the original tape unmodified.
		template <bool WriteFlags, u32 Columns, u32 Mask, bool Translation = false>
		static EE_RET_TYPE Op_Cop2Matrix(EE_ARGS)
		{
			using namespace VuNeonInterp;
			using namespace VuNeonInterp::detail;
			if ((VU0.VI[REG_VPU_STAT].UL & 1) || !IsFpcrChopZero()) [[unlikely]]
				EE_TAIL(Op_Cop2Fmac<false, Fmac::Mul, true, 0>);

			const auto parts = PrepareFt(vld1q_u32(VU0.VF[op->rt].UL));
			const auto scale = vdupq_n_u32(0x4F000000u);
			uint32x4_t ux, uy, uz;
			const auto x = MulLanes<0>(vld1q_u32(VU0.VF[op[0].rs].UL), parts, ux, scale);
			const auto y = MulLanes<1>(vld1q_u32(VU0.VF[op[1].rs].UL), parts, uy, scale);
			const auto z = MulLanes<2>(vld1q_u32(VU0.VF[op[2].rs].UL), parts, uz, scale);
			const auto xy = AccumulateLanes(x, y, false, uy);
			const auto xyz = AccumulateLanes(xy, z, false, uz);
			auto result = xyz;
			auto undecided = vorrq_u32(vorrq_u32(ux, uy), uz);
			auto products = vorrq_u32(vorrq_u32(FastLanes(x, Mask), FastLanes(y, Mask)), FastLanes(z, Mask));
			if constexpr (Columns == 4)
			{
				uint32x4_t uw;
				const auto column = vld1q_u32(VU0.VF[op[3].rs].UL);
				const auto w = Translation ? MulLanes(column, 0x3F800000u, uw) : MulLanes<3>(column, parts, uw, scale);
				result = AccumulateLanes(xyz, w, false, uw);
				undecided = vorrq_u32(undecided, uw);
				products = vorrq_u32(products, FastLanes(w, Mask));
			}
			if (AnyLane(undecided, Mask)) [[unlikely]]
				EE_TAIL(Op_Cop2Fmac<false, Fmac::Mul, true, 0>);

			op += Columns - 1;
			StoreMasked(VU0.ACC.UL, Columns == 4 ? xyz : xy, Mask);
			StoreMasked(VU0.VF[op->rd].UL, result, Mask);
			const auto mac = FastLanes(result, Mask);
			const auto sums = vorrq_u32(vorrq_u32(FastLanes(xy, Mask), FastLanes(xyz, Mask)), mac);
			CommitCop2Flags<WriteFlags>(op, mac, vorrq_u32(s_fmac_sticky, vorrq_u32(products, sums)));
			EE_NEXT();
		}

		template <u32 Columns>
		static void TryCop2Matrix(EeTapeOp* ops)
		{
			static_assert(Columns == 3 || Columns == 4);
			if (ops[0].fn != Op_Cop2Fmac<false, Fmac::Mul, true, 0> ||
				ops[1].fn != Op_Cop2Fmac<false, Fmac::Madd, true, 1> ||
				(Columns == 4 && ops[2].fn != Op_Cop2Fmac<false, Fmac::Madd, true, 2>))
				return;
			const u32 mask = (ops[0].imm >> 21) & 15u;
			if (mask != 15 && mask != 14 && mask != 12)
				return;
			// The last MADDw may use VF00.w (1.0) instead of the prepared
			// vector. Keep the same multiply kernel for tiny and signed-zero inputs.
			const bool translation = Columns == 4 && ops[3].rt == 0;
			for (u32 i = 1; i < Columns; ++i)
			{
				if ((ops[i].rt != ops[0].rt && !(i == 3 && translation)) || ((ops[i].imm >> 21) & 15u) != mask)
					return;
			}
			const EeTapeFn last = ops[Columns - 1].fn;
			const bool flags = last == Op_Cop2Fmac<true, Fmac::Madd, false, Columns - 1>;
			if (!flags && last != Op_Cop2Fmac<false, Fmac::Madd, false, Columns - 1>)
				return;
			// UV transforms use XY only; leave the other ACC and VF lanes intact.
			const auto select = [&]<u32 Mask>() -> EeTapeFn {
				if constexpr (Columns == 4)
				{
					if (translation)
						return flags ? Op_Cop2Matrix<true, 4, Mask, true> : Op_Cop2Matrix<false, 4, Mask, true>;
				}
				return flags ? Op_Cop2Matrix<true, Columns, Mask> : Op_Cop2Matrix<false, Columns, Mask>;
			};
			switch (mask)
			{
				case 12: ops[0].fn = select.template operator()<12>(); break;
				case 14: ops[0].fn = select.template operator()<14>(); break;
				case 15: ops[0].fn = select.template operator()<15>(); break;
			}
		}

		template <bool WriteFlags, Fmac Kind>
		static EeTapeFn Cop2FmacOf(bool to_acc, u32 lane)
		{
			static constexpr EeTapeFn fns[2][6] = {
				{Op_Cop2Fmac<WriteFlags, Kind, false, 0>, Op_Cop2Fmac<WriteFlags, Kind, false, 1>, Op_Cop2Fmac<WriteFlags, Kind, false, 2>,
					Op_Cop2Fmac<WriteFlags, Kind, false, 3>, Op_Cop2Fmac<WriteFlags, Kind, false, 4>, Op_Cop2Fmac<WriteFlags, Kind, false, 5>},
				{Op_Cop2Fmac<WriteFlags, Kind, true, 0>, Op_Cop2Fmac<WriteFlags, Kind, true, 1>, Op_Cop2Fmac<WriteFlags, Kind, true, 2>,
					Op_Cop2Fmac<WriteFlags, Kind, true, 3>, Op_Cop2Fmac<WriteFlags, Kind, true, 4>, Op_Cop2Fmac<WriteFlags, Kind, true, 5>}};
			return fns[to_acc][lane];
		}

		static __fi u32 Cop2Special2Slot(u32 code)
		{
			return (code & 3u) | ((code >> 4) & 0x7Cu);
		}

		// Decode the second COP2 dispatch once per cached EE block. These operations
		// use the same masked kernels as the interpreter and never change MAC/STATUS.
		template <auto Apply>
		static EE_RET_TYPE Op_Cop2Unary(EE_ARGS)
		{
			if (VU0.VI[REG_VPU_STAT].UL & 1) [[unlikely]]
				EE_TAIL(Op_Generic);
			VU0.code = cpuRegs.code = op->imm;
			if (op->rt)
				Apply(&VU0.VF[op->rt], VU0.VF[op->rs], (op->imm >> 21) & 15u);
			EE_NEXT();
		}

		template <bool Minimum, bool Broadcast>
		static EE_RET_TYPE Op_Cop2MinMax(EE_ARGS)
		{
			if (VU0.VI[REG_VPU_STAT].UL & 1) [[unlikely]]
				EE_TAIL(Op_Generic);
			VU0.code = cpuRegs.code = op->imm;
			if (op->rd)
			{
				VECTOR* dst = &VU0.VF[op->rd];
				const VECTOR& fs = VU0.VF[op->rs];
				const VECTOR& ft = VU0.VF[op->rt];
				const u32 mask = (op->imm >> 21) & 15u;
				if constexpr (Broadcast)
				{
					const u32 value = ft.UL[op->imm & 3u];
					if constexpr (Minimum)
						VuNeonInterp::MiniBroadcast(dst, fs, value, mask);
					else
						VuNeonInterp::MaxBroadcast(dst, fs, value, mask);
				}
				else if constexpr (Minimum)
					VuNeonInterp::Mini(dst, fs, ft, mask);
				else
					VuNeonInterp::Max(dst, fs, ft, mask);
			}
			EE_NEXT();
		}

		static EE_RET_TYPE Op_Cop2Clip(EE_ARGS)
		{
			if (VU0.VI[REG_VPU_STAT].UL & 1) [[unlikely]]
				EE_TAIL(Op_Generic);
			VU0.code = cpuRegs.code = op->imm;
			VuNeonInterp::Clip(&VU0, VU0.VF[op->rs], VU0.VF[op->rt].UL[3]);
			VU0.VI[REG_CLIP_FLAG].UL = VU0.clipflag;
			EE_NEXT();
		}

		static EeTapeFn Cop2VectorFor(u32 code)
		{
			using namespace VuNeonInterp;
			const u32 funct = code & 0x3Fu;
			if (funct < 0x3Cu)
			{
				switch (funct)
				{
					case 0x10: case 0x11: case 0x12: case 0x13: return Op_Cop2MinMax<false, true>;
					case 0x14: case 0x15: case 0x16: case 0x17: return Op_Cop2MinMax<true, true>;
					case 0x2B: return Op_Cop2MinMax<false, false>;
					case 0x2F: return Op_Cop2MinMax<true, false>;
					default: return nullptr;
				}
			}
			switch (Cop2Special2Slot(code))
			{
				case 0x10: return Op_Cop2Unary<Itof<0>>;
				case 0x11: return Op_Cop2Unary<Itof<4>>;
				case 0x12: return Op_Cop2Unary<Itof<12>>;
				case 0x13: return Op_Cop2Unary<Itof<15>>;
				case 0x14: return Op_Cop2Unary<Ftoi<0>>;
				case 0x15: return Op_Cop2Unary<Ftoi<4>>;
				case 0x16: return Op_Cop2Unary<Ftoi<12>>;
				case 0x17: return Op_Cop2Unary<Ftoi<15>>;
				case 0x1D: return Op_Cop2Unary<Abs>;
				case 0x1F: return Op_Cop2Clip;
				case 0x30: return Op_Cop2Unary<Move>;
				case 0x31: return Op_Cop2Unary<Mr32>;
				default: return nullptr;
			}
		}

		// Null for any other op, and for a write to vf0.
		template <bool WriteFlags>
		static EeTapeFn Cop2FmacFor(u32 code)
		{
			const bool to_acc = (code & 0x3Fu) >= 0x3Cu;
			if ((code >> 25) != 0x25u || (!to_acc && ((code >> 6) & 0x1Fu) == 0))
				return nullptr;
			const u32 slot = to_acc ? Cop2Special2Slot(code) : (code & 0x3Fu);
			switch (slot)
			{
				case 0x1C: case 0x1E: return Cop2FmacOf<WriteFlags, Fmac::Mul>(to_acc, 5);
				case 0x20: case 0x22: return Cop2FmacOf<WriteFlags, Fmac::Add>(to_acc, 5);
				case 0x21: case 0x23: return Cop2FmacOf<WriteFlags, Fmac::Madd>(to_acc, 5);
				case 0x24: case 0x26: return Cop2FmacOf<WriteFlags, Fmac::Sub>(to_acc, 5);
				case 0x25: case 0x27: return Cop2FmacOf<WriteFlags, Fmac::Msub>(to_acc, 5);
				case 0x28: return Cop2FmacOf<WriteFlags, Fmac::Add>(to_acc, 4);
				case 0x29: return Cop2FmacOf<WriteFlags, Fmac::Madd>(to_acc, 4);
				case 0x2A: return Cop2FmacOf<WriteFlags, Fmac::Mul>(to_acc, 4);
				case 0x2C: return Cop2FmacOf<WriteFlags, Fmac::Sub>(to_acc, 4);
				case 0x2D: return Cop2FmacOf<WriteFlags, Fmac::Msub>(to_acc, 4);
				default: break;
			}
			switch (slot >> 2)
			{
				case 0: return Cop2FmacOf<WriteFlags, Fmac::Add>(to_acc, slot & 3u);
				case 1: return Cop2FmacOf<WriteFlags, Fmac::Sub>(to_acc, slot & 3u);
				case 2: return Cop2FmacOf<WriteFlags, Fmac::Madd>(to_acc, slot & 3u);
				case 3: return Cop2FmacOf<WriteFlags, Fmac::Msub>(to_acc, slot & 3u);
				case 6: return Cop2FmacOf<WriteFlags, Fmac::Mul>(to_acc, slot & 3u);
				default: return nullptr;
			}
		}
#endif

		// The COP2 transfers below: with VU0 idle, vu0Sync returns at once, so each is its move alone. While VU0 runs,
		// that holds if the sync can be put off. This charges the same cycles as intUpdateCPUCycles.
		static __fi bool Cop2SkipsSync(const EeTapeOp* op, const EeExecCtx* ctx, const EEBlockHeader* blk, u32& rem, u64& cycle, u32 reg, bool ee_writes)
		{
			if (!(VU0.VI[REG_VPU_STAT].UL & 1)) [[likely]]
				return true;
			if (!ctx->exitEighths && !ctx->scaledRate)
				return false;
			const u32 prefix = g_ee_pool_prefix[blk->pool_offset + op->meta] * ctx->eighths;
			u32 charge = rem + prefix;
			const u64 nextCycle = cycle + ChargeBlockCycles(charge, ctx->scaledRate);
			// A VF register may still be in VU0's pipe, and then a read has to wait.
			if (!ee_writes && reg < 32 && nextCycle - VU0.cycle < 4)
				return false;
			if (!vu0OweSync(nextCycle, 1ull << reg, ee_writes))
				return false;
			cycle = nextCycle;
			rem = charge - prefix;
			return true;
		}

		// A read with the harness's read hook set goes to the interpreter, which calls it.
		static __fi bool Cop2ReadIsHooked()
		{
#ifdef PCSX2_RECOMPILER_TESTS
			return g_cop2ReadHook != nullptr;
#else
			return false;
#endif
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_QMFC2(EE_ARGS)
		{
			if (Cop2ReadIsHooked() || !Cop2SkipsSync(op, ctx, blk, rem, cycle, op->rd, false)) [[unlikely]]
				EE_TAIL(Op_Generic);
			if (op->rt)
				r128_store(&gpr[op->rt].UQ, r128_load(&VU0.VF[op->rd].UQ));
			EE_NEXT_OR_SUCC();
		}

		template <bool IsVi, EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_CFC2(EE_ARGS)
		{
			if (Cop2ReadIsHooked() || (IsVi ? !Cop2SkipsSync(op, ctx, blk, rem, cycle, 32u + op->rd, false) :
											  (VU0.VI[REG_VPU_STAT].UL & 1) != 0)) [[unlikely]]
				EE_TAIL(Op_Generic);
			if (op->rt)
			{
				if (op->rd == REG_R)
					gpr[op->rt].UL[0] = VU0.VI[REG_R].UL & 0x7FFFFFu;
				else
					gpr[op->rt].SD[0] = static_cast<s32>(VU0.VI[op->rd].UL);
			}
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_QMTC2(EE_ARGS)
		{
			if (!Cop2SkipsSync(op, ctx, blk, rem, cycle, op->rd, true)) [[unlikely]]
				EE_TAIL(Op_Generic);
			if (op->rd)
				r128_store(&VU0.VF[op->rd].UQ, r128_load(&gpr[op->rt].UQ));
			EE_NEXT_OR_SUCC();
		}

		// VI0 to VI15 only: the control registers have side effects.
		static EE_RET_TYPE Op_CTC2Vi(EE_ARGS)
		{
			if (!Cop2SkipsSync(op, ctx, blk, rem, cycle, 32u + op->rd, true)) [[unlikely]]
				EE_TAIL(Op_Generic);
			if (op->rd)
				VU0.VI[op->rd].US[0] = gpr[op->rt].US[0];
			EE_NEXT();
		}

		// Like the interpreter, LQC2 and SQC2 keep the address's low four bits.
		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_LQC2(EE_ARGS)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0 || (addr & 0xFFFu) > 0xFF0u ||
				!Cop2SkipsSync(op, ctx, blk, rem, cycle, op->rt, true)) [[unlikely]]
				EE_TAIL(Op_Generic);
			if (op->rt)
				r128_store(&VU0.VF[op->rt].UQ, r128_load_unaligned(reinterpret_cast<const void*>(p)));
			EE_NEXT_OR_SUCC();
		}

		template <EeTapeFn kSucc = nullptr>
		static EE_RET_TYPE Op_SQC2(EE_ARGS)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0 || (addr & 0xFFFu) > 0xFF0u ||
				!Cop2SkipsSync(op, ctx, blk, rem, cycle, op->rt, false)) [[unlikely]]
				EE_TAIL(Op_Generic);
			r128_store_unaligned(reinterpret_cast<void*>(p), r128_load(&VU0.VF[op->rt].UQ));
			const uptr off = p - ctx->eeMemBase;
			if (off < kTrackedRamBytes) [[likely]]
			{
				const u32 page = static_cast<u32>(off >> 12);
				if ((ctx->codePageBits[page >> 6] & (1ULL << (page & 63))) != 0) [[unlikely]]
					EE_TAIL(Slow_SmcWrite);
			}
			EE_NEXT_OR_SUCC();
		}

		EE_TAPE_COLD static EE_RET_TYPE Op_BranchGeneric(EE_ARGS)
		{
			SyncFaultState(op, ctx, blk, br, rem, cycle);
			g_branch_handled = false;
			g_ee_pool_fn[blk->pool_offset + op->meta]();
			cycle = cpuRegs.cycle;
			ctx->lastBranchTo = *ctx->lastBranchToPtr;
			if (g_branch_handled || !g_deferred.block)
				EE_STOP();
			rem = *ctx->cpuBlockCycles;
			br = 0;
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Op_BranchUncached(EE_ARGS)
		{
			SyncFaultState(op, ctx, blk, br, rem, cycle);
			g_branch_handled = false;
			g_ee_pool_fn[blk->pool_offset + op->meta]();
			cycle = cpuRegs.cycle;
			ctx->lastBranchTo = *ctx->lastBranchToPtr;
			if (g_branch_handled || !g_deferred.block)
				EE_STOP();
			IntMaterializeIssue();
			cycle = cpuRegs.cycle;
			EE_STOP();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_Continue(EE_ARGS)
		{
			cpuRegs.pc = blk->fallthrough_pc;
			g_deferred.block = nullptr;
			*ctx->cpuBlockCycles = rem;
			s_goes_on = blk;
			EE_STOP();
		}

		// The path goes on past the capacity: no end cost, and only the block built to carry it on may follow.
		static EE_RET_TYPE Op_Term_EndContinue(EE_ARGS)
		{
			rem += static_cast<u32>(blk->taken_total) * ctx->eighths;
			if (IsChainable(blk->fallthrough_link, blk->fallthrough_pc, ctx)) [[likely]]
				EE_CHAIN_TO(blk->fallthrough_link);
			EE_TAIL(Slow_Continue);
		}

		static EE_RET_TYPE Op_Term_EndNone(EE_ARGS)
		{
			rem += static_cast<u32>(blk->not_taken_total) * ctx->eighths;
			if (IsChainable(blk->fallthrough_link, blk->fallthrough_pc, ctx)) [[likely]]
				EE_CHAIN_TO(blk->fallthrough_link);
			EE_TAIL(Slow_Chain<false>);
		}

		// GTA SA waits for its frame in a lap of pure blocks that reads two RAM words. A lap run from the state at its
		// back edge that comes back with the same registers and cycle remainder repeats until an event handler changes
		// what it reads, and no event test inside a lap compares a later cycle than the lap's end. So every lap that
		// ends before the next event can be skipped, and the lap after them fires that event where it would.
		static bool IsSpinLoad(u32 code)
		{
			switch (code >> 26)
			{
				case 0x20: case 0x21: case 0x23: case 0x24: case 0x25: case 0x27: case 0x37:
					return true;
				default:
					return false;
			}
		}

		// A JAL or BAL links a fixed return a lap may not come back through; JR and JALR go where a register says.
		static bool IsSpinPureOp(u32 code)
		{
			switch (code >> 26)
			{
				case 0x00:
					switch (code & 0x3Fu)
					{
						case 0x08:
							return true;
						case 0x09:
						case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07: case 0x0A: case 0x0B:
						case 0x14: case 0x16: case 0x17: case 0x21: case 0x23: case 0x24: case 0x25: case 0x26:
						case 0x27: case 0x2A: case 0x2B: case 0x2D: case 0x2F: case 0x38: case 0x3A: case 0x3B:
						case 0x3C: case 0x3E: case 0x3F:
							return true;
						default:
							return false;
					}
				case 0x01:
					return ((code >> 16) & 0x1Fu) <= 0x03u;
				case 0x02: case 0x04: case 0x05: case 0x06: case 0x07: case 0x14: case 0x15: case 0x16: case 0x17:
					return true;
				case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: case 0x0F: case 0x19:
					return true;
				default:
					return IsSpinLoad(code);
			}
		}

		// Whether a pure block's closing jump or branch is taken (BuildBlock never puts one in a body slot).
		static bool SpinBranchTaken(u32 code, const GPR_reg* gpr)
		{
			const s64 rs = gpr[(code >> 21) & 0x1Fu].SD[0];
			const s64 rt = gpr[(code >> 16) & 0x1Fu].SD[0];
			switch (code >> 26)
			{
				case 0x01: return ((code >> 16) & 1u) ? rs >= 0 : rs < 0;
				case 0x04: case 0x14: return rs == rt;
				case 0x05: case 0x15: return rs != rt;
				case 0x06: case 0x16: return rs <= 0;
				case 0x07: case 0x17: return rs > 0;
				default: return true;
			}
		}

		// One load, read as Op_Load reads it, when it is aligned and its address is EE RAM or the scratchpad.
		static bool SpinLoad(u32 code, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, const EeExecCtx* ctx)
		{
			const u32 rt = (code >> 16) & 0x1Fu;
			const u32 addr = gpr[(code >> 21) & 0x1Fu].UL[0] + static_cast<u32>(static_cast<s32>(static_cast<s16>(code)));
			const u32 size_mask = (code >> 26) == 0x37u ? 7u : ((code >> 26) & 3u) == 3u ? 3u : ((code >> 26) & 1u);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if ((addr & size_mask) != 0 || static_cast<sptr>(p) < 0 || p - ctx->eeMemBase >= kTrackedRamBytes)
				return false;
			if (rt == 0)
				return true;
			switch (code >> 26)
			{
				case 0x20: gpr[rt].SD[0] = *reinterpret_cast<const s8*>(p); break;
				case 0x21: gpr[rt].SD[0] = *reinterpret_cast<const s16*>(p); break;
				case 0x23: gpr[rt].SD[0] = *reinterpret_cast<const s32*>(p); break;
				case 0x24: gpr[rt].UD[0] = *reinterpret_cast<const u8*>(p); break;
				case 0x25: gpr[rt].UD[0] = *reinterpret_cast<const u16*>(p); break;
				case 0x27: gpr[rt].UD[0] = *reinterpret_cast<const u32*>(p); break;
				default: gpr[rt].UD[0] = *reinterpret_cast<const u64*>(p); break;
			}
			return true;
		}

		// One body or delay word of a pure block: a load as above, anything else through its interpreter function.
		static bool SpinRunWord(const EEBlockHeader* b, u32 w, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap,
			const EeExecCtx* ctx)
		{
			const u32 code = g_ee_pool_code[b->pool_offset + w];
			if (IsSpinLoad(code))
				return SpinLoad(code, gpr, vmap, ctx);
			cpuRegs.code = code;
			g_ee_pool_fn[b->pool_offset + w]();
			return true;
		}

		static EEBlockHeader* SpinNextBlock(EEBlockHeader* link, u32 pc, const EeExecCtx* ctx)
		{
			if (IsChainable(link, pc, ctx))
				return link;
			EEBlockHeader* const next = FindBlock(pc);
			return (next && IsChainable(next, pc, ctx)) ? next : nullptr;
		}

		constexpr u32 kSpinMaxBlocks = 8;
		constexpr u8 kSpinMissLimit = 4;

		// A taken or fallen-through branch with its delay slot on the tape.
		template <Exit kExit>
		static EE_RET_TYPE Op_Term_BranchExit(EE_ARGS)
		{
			EE_TAIL(BranchExit<kExit>);
		}

		struct EeSuccPair
		{
			EeTapeFn fn;
			EeTapeFn next;
			EeTapeFn joined;
		};

		// The handler pairs that follow each other most on the tapes of SotC and Bully, each with the handler that goes
		// on to the second without a dispatch. Picked by share of all dispatches (at least 0.05% each).
		static constexpr EeSuccPair kSuccPairs[] = {
#define EE_SUCC(next, name, ...) {name<__VA_ARGS__>, next, name<__VA_ARGS__ __VA_OPT__(, ) next>},
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_DADDU)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_ADDIU)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_Term_BranchExit<Exit::WaitLoop>), Op_ADDIU)
			EE_SUCC((Op_ADDIU<>), Op_JR, Exit::OnTape)
			EE_SUCC((Op_ADDU<>), Op_SLL)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_ADDU)
			EE_SUCC((Op_LWC1_2<>), Op_LWC1_2)
			EE_SUCC((Op_SWC1_2<>), Op_SWC1_2)
			EE_SUCC((Op_DADDU<>), Op_BEQ, Exit::OnTape)
			EE_SUCC((Op_Store<u64, 7>), Op_ADDIU)
			EE_SUCC((Op_LQ<true>), Op_LQ, true)
			EE_SUCC((Op_DADDU<>), Op_JAL, Exit::OnTape)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_BNEL, Exit::OnTape)
			EE_SUCC((Op_ADDIU<>), Op_ADDIU)
			EE_SUCC((Op_LQC2<>), Op_LQC2)
			EE_SUCC((Op_ADDIU<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_Store<u64, 7>), Op_DADDU)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_Store, u32, 3)
			EE_SUCC((Op_DADDU<>), Op_Store, u64, 7)
			EE_SUCC((Op_Cop2Macro<>), Op_Cop2Macro)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_ADDIU)
			EE_SUCC((Op_ADDIU<>), Op_BEQ, Exit::OnTape)
			EE_SUCC((Op_ADDU<>), Op_LUI)
			EE_SUCC((Op_SLL<>), Op_ADDU)
			EE_SUCC((Op_ADDU<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_LWC1<>), Op_LWC1)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_ADDU)
			EE_SUCC((Op_SQ<>), Op_SQ)
			EE_SUCC((Op_Store<u32, 3>), Op_ADDIU)
			EE_SUCC((Op_DSRL<>), Op_DSLL)
			EE_SUCC((Op_DADDU<>), Op_SQ)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_BEQL, Exit::OnTape)
			EE_SUCC((Op_SLL<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_SLL)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_LUI)
			EE_SUCC((Op_ADDIU<>), Op_BNE, Exit::OnTape)
			EE_SUCC((Op_Term_BranchExit<Exit::WaitLoop>), Op_DADDU)
			EE_SUCC((Op_JAL<Exit::OnTape>), Op_DADDU)
			EE_SUCC((Op_JR<Exit::OnTape>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_ADDIU<>), Op_LUI)
			EE_SUCC((Op_JR<Exit::OnTape>), Op_LQ, true)
			EE_SUCC((Op_ADDIU<>), Op_BNEL, Exit::OnTape)
			EE_SUCC((Op_LUI<>), Op_SLL)
			EE_SUCC((Op_Load<u64, false, 7, true, false>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_MTC1<>), Op_LUI)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_DADDU)
			EE_SUCC((Op_DADDU<>), Op_DADDU)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_Store, u32, 3)
			EE_SUCC((Op_DADDU<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_ADDU<>), Op_ADDIU)
			EE_SUCC((Op_LWC1<>), Op_SWC1)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_BEQ, Exit::OnTape)
			EE_SUCC((Op_BNEL<Exit::OnTape>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_BNEL<Exit::OnTape>), Op_SLT)
			EE_SUCC((Op_ADDU<>), Op_ADDU)
			EE_SUCC((Op_SLTU<>), Op_ADDIU)
			EE_SUCC((Op_Store<u32, 3>), Op_BEQ, Exit::OnTape)
			EE_SUCC((Op_ADDIU<>), Op_BEQL, Exit::OnTape)
			EE_SUCC((Op_ADDIU<>), Op_Load, u8, false, 0, true, true)
			EE_SUCC((Op_BEQL<Exit::OnTape>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_LUI<>), Op_ADDIU)
			EE_SUCC((Op_ADDIU<>), Op_DADDU)
			EE_SUCC((Op_SQ<>), Op_Store, u64, 7)
			EE_SUCC((Op_Load<u8, false, 0, true, true>), Op_ADDU)
			EE_SUCC((Op_ADDIU<>), Op_DSLL)
			EE_SUCC((Op_SLL<>), Op_ADDIU)
			EE_SUCC((Op_DADDU<>), Op_JALR, true, Exit::OnTape)
			EE_SUCC((Op_BEQL<Exit::OnTape>), Op_ANDI)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_SLTU)
			EE_SUCC((Op_SQ<>), Op_DADDU)
			EE_SUCC((Op_ADDIU<>), Op_SLL)
			EE_SUCC((Op_ADDIU<>), Op_JAL, Exit::OnTape)
			EE_SUCC((Op_ADDIU<>), Op_ADDU)
			EE_SUCC((Op_ADDIU<>), Op_Store, u64, 7)
			EE_SUCC((Op_LUI<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_LQ<true>), Op_LUI)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_LUI)
			EE_SUCC((Op_DSLL<>), Op_ORI)
			EE_SUCC((Op_BNE<Exit::Plain>), Op_ADDIU)
			EE_SUCC((Op_ANDI<>), Op_Load, u8, false, 0, true, true)
			EE_SUCC((Op_DSRA<>), Op_DSLL)
			EE_SUCC((Op_ADDU<>), Op_BEQ, Exit::OnTape)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_SLL)
			EE_SUCC((Op_JR<Exit::WaitLoop>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_ADDU<>), Op_Mult, false, 0, true)
			EE_SUCC((Op_LQ<true>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_JAL, Exit::OnTape)
			EE_SUCC((Op_Store<u64, 7>), Op_LUI)
			EE_SUCC((Op_MulS<false>), Op_LWC1)
			EE_SUCC((Op_DADDU<>), Op_BNE, Exit::OnTape)
			EE_SUCC((Op_Mult<false, 0, true>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_DADDU<>), Op_ADDIU)
			EE_SUCC((Op_Store<u64, 7>), Op_Store, u64, 7)
			EE_SUCC((Op_SQC2<>), Op_SQC2)
			EE_SUCC((Op_SLL<>), Op_BNEL, Exit::OnTape)
			EE_SUCC((Op_JALR<true, Exit::OnTape>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_SWC1<>), Op_LWC1)
			EE_SUCC((Op_BNEL<Exit::OnTape>), Op_SLTU)
			EE_SUCC((Op_SLL<>), Op_LUI)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_ANDI)
			EE_SUCC((Op_BNEL<Exit::OnTape>), Op_SLTI)
			EE_SUCC((Op_ANDI<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_BNE<Exit::OnTape>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_JAL<Exit::OnTape>), Op_ADDIU)
			EE_SUCC((Op_Term_BranchExit<Exit::WaitLoop>), Op_Store, u32, 3)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_ADDIU)
			EE_SUCC((Op_LUI<>), Op_Store, u32, 3)
			EE_SUCC((Op_Store<u32, 3>), Op_ADDU)
			EE_SUCC((Op_Generic), Op_Store, u32, 3)
			EE_SUCC((Op_ORI<>), Op_DSLL)
			EE_SUCC((Op_LUI<>), Op_LUI)
			EE_SUCC((Op_BNE<Exit::OnTape>), Op_ANDI)
			EE_SUCC((Op_Store<u32, 3>), Op_JR, Exit::OnTape)
			EE_SUCC((Op_JR<Exit::OnTape>), Op_LUI)
			EE_SUCC((Op_SLTI<>), Op_ADDIU)
			EE_SUCC((Op_Store<u32, 3>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_BEQ<Exit::Plain>), Op_ANDI)
			EE_SUCC((Op_LUI<>), Op_Store, u64, 7)
			EE_SUCC((Op_DSLL<>), Op_Load, u8, false, 0, true, true)
			EE_SUCC((Op_ANDI<>), Op_DSRA)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_Store, u64, 7)
			EE_SUCC((Op_MulS<false>), Op_MulS, false)
			EE_SUCC((Op_MaddSubS<false, false>), Op_AddSubS, false, true)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_ANDI)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_BNE, Exit::OnTape)
			EE_SUCC((Op_ADDIU<>), Op_SQ)
			EE_SUCC((Op_Store<u32, 3>), Op_LUI)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_Load, u16, false, 1, true, true)
			EE_SUCC((Op_SQ<>), Op_LQ, true)
			EE_SUCC((Op_DADDU<>), Op_BEQL, Exit::OnTape)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_SRL)
			EE_SUCC((Op_BNE<Exit::OnTape>), Op_ADDIU)
			EE_SUCC((Op_AND<>), Op_ADDIU)
			EE_SUCC((Op_Store<u32, 3>), Op_Store, u32, 3)
			EE_SUCC((Op_LUI<>), Op_DADDU)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_DADDU)
			EE_SUCC((Op_BNE<Exit::OnTape>), Op_SLT)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_SLL)
			EE_SUCC((Op_BEQL<Exit::OnTape>), Op_SLTIU)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_SWC1)
			EE_SUCC((Op_SLT<>), Op_ADDIU)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_SWC1)
			EE_SUCC((Op_Load<u16, false, 1, true, true>), Op_ADDU)
			EE_SUCC((Op_CmpS<2>), Op_MTC1)
			EE_SUCC((Op_JALR<true, Exit::WaitLoop>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_LUI<>), Op_BEQ, Exit::OnTape)
			EE_SUCC((Op_BNEL<Exit::OnTape>), Op_ADDIU)
			EE_SUCC((Op_SLT<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_Generic), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_Load<u64, false, 7, true, false>), Op_DADDU)
			EE_SUCC((Op_SWC1<>), Op_SWC1)
			EE_SUCC((Op_ADDU<>), Op_ANDI)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_Store, u32, 3)
			EE_SUCC((Op_SLL<>), Op_DSRL)
			EE_SUCC((Op_LQ<true>), Op_LWC1)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_MOV_S)
			EE_SUCC((Op_DSLL<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_SLTU<>), Op_SLL)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_AND)
			EE_SUCC((Op_AddSubS<false, false>), Op_MulS, false)
			EE_SUCC((Op_OR<>), Op_AND)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_MTC1)
			EE_SUCC((Op_LWC1<>), Op_ADDIU)
			EE_SUCC((Op_Store<u32, 3>), Op_BNE, Exit::OnTape)
			EE_SUCC((Op_BEQL<Exit::OnTape>), Op_ADDIU)
			EE_SUCC((Op_BEQ<Exit::Plain>), Op_SLTU)
			EE_SUCC((Op_BNEL<Exit::OnTape>), Op_ANDI)
			EE_SUCC((Op_SLTIU<>), Op_ADDIU)
			EE_SUCC((Op_Store<u64, 7>), Op_BEQ, Exit::OnTape)
			EE_SUCC((Op_SLL<>), Op_BEQL, Exit::OnTape)
			EE_SUCC((Op_ADDIU<>), Op_Load, u16, false, 1, true, true)
			EE_SUCC((Op_Term_BranchExit<Exit::WaitLoop>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_Generic), Op_ADDIU)
			EE_SUCC((Op_ANDI<>), Op_DSRL)
			EE_SUCC((Op_OR<>), Op_DSLL)
			EE_SUCC((Op_DADDU<>), Op_BNEL, Exit::OnTape)
			EE_SUCC((Op_ANDI<>), Op_ANDI)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_Store, u64, 7)
			EE_SUCC((Op_ANDI<>), Op_LUI)
			EE_SUCC((Op_Load<u64, false, 7, true, false>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_JR, Exit::OnTape)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_CVT_S_W)
			EE_SUCC((Op_AddSubS<false, true>), Op_LWC1)
			EE_SUCC((Op_CVT_S_W<>), Op_BEQ, Exit::OnTape)
			EE_SUCC((Op_TransferRun<4, true>), Op_ADDIU)
			EE_SUCC((Op_DSRL<>), Op_ADDIU)
			EE_SUCC((Op_MTC1<>), Op_MTC1)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_Load, u16, true, 1, true, true)
			EE_SUCC((Op_BNE<Exit::OnTape>), Op_SLTI)
			EE_SUCC((Op_LWC1<>), Op_ADDU)
			EE_SUCC((Op_Load<u8, false, 0, true, true>), Op_ADDIU)
			EE_SUCC((Op_Generic), Op_AND)
			EE_SUCC((Op_AND<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_BNE, Exit::OnTape)
			EE_SUCC((Op_LWC1<>), Op_MTC1)
			EE_SUCC((Op_Generic), Op_ORI)
			EE_SUCC((Op_AND<>), Op_ANDI)
			EE_SUCC((Op_TransferRun<16, true>), Op_LUI)
			EE_SUCC((Op_Term_BranchExit<Exit::WaitLoop>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_Load<u64, false, 7, true, false>), Op_JR, Exit::OnTape)
			EE_SUCC((Op_ADDIU<>), Op_BLTZL, Exit::OnTape)
			EE_SUCC((Op_MFC0_Simple), Op_Store, u64, 7)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_LWC1)
			EE_SUCC((Op_JAL<Exit::OnTape>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_CmpS<2>), Op_LWC1)
			EE_SUCC((Op_ANDI<>), Op_ADDIU)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_Store, u16, 1)
			EE_SUCC((Op_Load<u16, false, 1, true, true>), Op_Load, u16, false, 1, true, true)
			EE_SUCC((Op_DSLL<>), Op_LUI)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_ADDU)
			EE_SUCC((Op_ADDU<>), Op_BNE, Exit::OnTape)
			EE_SUCC((Op_Load<u16, true, 1, true, true>), Op_BNEL, Exit::OnTape)
			EE_SUCC((Op_LQC2<>), Op_ADDIU)
			EE_SUCC((Op_LWC1<>), Op_LWC1_2)
			EE_SUCC((Op_SQ<>), Op_ADDIU)
			EE_SUCC((Op_SLTU<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_BNEL<Exit::OnTape>), Op_Load, u8, false, 0, true, true)
			EE_SUCC((Op_LWC1<>), Op_MulS, false)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_SQ)
			EE_SUCC((Op_LUI<>), Op_SQ)
			EE_SUCC((Op_BEQ<Exit::Plain>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_LUI<>), Op_BEQL, Exit::OnTape)
			EE_SUCC((Op_DSLL<>), Op_ADDIU)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_Load, u8, false, 0, true, true)
			EE_SUCC((Op_LWC1<>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_Store<u8, 0>), Op_ADDIU)
			EE_SUCC((Op_ADDIU<>), Op_LQ, true)
			EE_SUCC((Op_CVT_S_W<>), Op_MTC1)
			EE_SUCC((Op_MulS<true>), Op_LWC1)
			EE_SUCC((Op_Term_BranchExit<Exit::WaitLoop>), Op_SUBU)
			EE_SUCC((Op_BEQL<Exit::OnTape>), Op_SLTU)
			EE_SUCC((Op_MTC1<>), Op_QMFC2)
			EE_SUCC((Op_AddSubS<true, false>), Op_LWC1)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_DSRL<>), Op_DSRL)
			EE_SUCC((Op_MTC1<>), Op_LWC1)
			EE_SUCC((Op_SWC1<>), Op_MulS, false)
			EE_SUCC((Op_SUBU<>), Op_JR, Exit::OnTape)
			EE_SUCC((Op_SLL<>), Op_DADDU)
			EE_SUCC((Op_Load<u8, false, 0, true, true>), Op_Store, u64, 7)
			EE_SUCC((Op_ADDIU<>), Op_Store, u32, 3)
			EE_SUCC((Op_LWC1<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_ADDIU<>), Op_Store, u8, 0)
			EE_SUCC((Op_BNEL<Exit::OnTape>), Op_SLTIU)
			EE_SUCC((Op_Store<u32, 3>), Op_DADDU)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_Store, u64, 7)
			EE_SUCC((Op_OR<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_SLTU<>), Op_ANDI)
			EE_SUCC((Op_SLL<>), Op_BNE, Exit::OnTape)
			EE_SUCC((Op_ANDI<>), Op_Load, u16, false, 1, true, true)
			EE_SUCC((Op_Load<u8, false, 0, true, true>), Op_LWC1)
			EE_SUCC((Op_Load<u64, false, 7, true, false>), Op_ADDU)
			EE_SUCC((Op_AND<>), Op_LUI)
			EE_SUCC((Op_SRL<>), Op_BNEL, Exit::OnTape)
			EE_SUCC((Op_Store<u32, 3>), Op_OR)
			EE_SUCC((Op_SLL<>), Op_SLL)
			EE_SUCC((Op_JALR<true, Exit::OnTape>), Op_ADDU)
			EE_SUCC((Op_Load<u8, true, 0, true, true>), Op_BNEL, Exit::OnTape)
			EE_SUCC((Op_Store<u16, 1>), Op_BEQ, Exit::OnTape)
			EE_SUCC((Op_ADDIU<>), Op_LWC1)
			EE_SUCC((Op_ADDIU<>), Op_SQC2)
			EE_SUCC((Op_ADDIU<>), Op_ANDI)
			EE_SUCC((Op_SRL<>), Op_ADDIU)
			EE_SUCC((Op_LWC1<>), Op_LUI)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_Load, u8, true, 0, true, true)
			EE_SUCC((Op_Load<u8, false, 0, true, true>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_CFC2<false>), Op_Cop2Macro)
			EE_SUCC((Op_JR<Exit::OnTape>), Op_ADDU)
			EE_SUCC((Op_Mult<false, 0, true>), Op_DADDU)
			EE_SUCC((Op_JR<Exit::OnTape>), Op_Load, u16, false, 1, true, true)
			EE_SUCC((Op_DSLL<>), Op_MulS, false)
			EE_SUCC((Op_Store<u64, 7>), Op_SLTIU)
			EE_SUCC((Op_BNEL<Exit::OnTape>), Op_DADDU)
			EE_SUCC((Op_LQ<true>), Op_DADDU)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_SQ)
			EE_SUCC((Op_AddSubS<false, false>), Op_LWC1)
			EE_SUCC((Op_BNE<Exit::OnTape>), Op_SLTU)
			EE_SUCC((Op_MulS<false>), Op_AddSubS, false, false)
			EE_SUCC((Op_DADDU<>), Op_JR, Exit::OnTape)
			EE_SUCC((Op_SLL<>), Op_BEQ, Exit::OnTape)
			EE_SUCC((Op_BNE<Exit::OnTape>), Op_AND)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_Load, u8, false, 0, true, true)
			EE_SUCC((Op_BEQ<Exit::Plain>), Op_ADDIU)
			EE_SUCC((Op_Load<u16, false, 1, true, true>), Op_BEQ, Exit::OnTape)
			EE_SUCC((Op_Load<u64, false, 7, true, false>), Op_Store, u32, 3)
			EE_SUCC((Op_SLL<>), Op_ANDI)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_Mult, false, 0, true)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_ORI)
			EE_SUCC((Op_BNE<Exit::Plain>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_Load<u8, false, 0, true, true>), Op_BNEL, Exit::OnTape)
			EE_SUCC((Op_ORI<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_SWC1<>), Op_DADDU)
			EE_SUCC((Op_BNEL<Exit::OnTape>), Op_SRL)
			EE_SUCC((Op_LWC1_2<>), Op_LQ, true)
			EE_SUCC((Op_MTHiLo<true, 0>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_MTHiLo<true, 1>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_MTHiLo<false, 0>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_MTHiLo<false, 1>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_Load<u64, false, 7, true, false>), Op_MTHiLo, true, 0)
			EE_SUCC((Op_Load<u64, false, 7, true, false>), Op_MTHiLo, true, 1)
			EE_SUCC((Op_Load<u64, false, 7, true, false>), Op_MTHiLo, false, 0)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_SLTIU)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_ANDI)
			EE_SUCC((Op_SWC1_2<>), Op_SQ)
			EE_SUCC((Op_TransferRun<16, true>), Op_LQ, true)
			EE_SUCC((Op_Store<u64, 7>), Op_OR)
			EE_SUCC((Op_MFHiLo<true, 1>), Op_Store, u64, 7)
			EE_SUCC((Op_MFHiLo<false, 0>), Op_Store, u64, 7)
			EE_SUCC((Op_MFHiLo<false, 1>), Op_Store, u64, 7)
			EE_SUCC((Op_Store<u64, 7>), Op_MFHiLo, true, 0)
			EE_SUCC((Op_Store<u64, 7>), Op_MFHiLo, true, 1)
			EE_SUCC((Op_Store<u64, 7>), Op_MFHiLo, false, 0)
			EE_SUCC((Op_Store<u64, 7>), Op_MFHiLo, false, 1)
			EE_SUCC((Op_MaddSubS<false, false>), Op_MTC1)
			EE_SUCC((Op_JR<Exit::WaitLoop>), Op_ADDU)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_ADDIU<>), Op_BLEZ, Exit::OnTape)
			EE_SUCC((Op_BEQ<Exit::Plain>), Op_AND)
			EE_SUCC((Op_LUI<>), Op_SQ2)
			EE_SUCC((Op_ANDI<>), Op_DADDU)
			EE_SUCC((Op_Load<u64, false, 7, true, false>), Op_LQ, true)
			EE_SUCC((Op_DADDU<>), Op_Store, u32, 3)
			EE_SUCC((Op_MOV_S<>), Op_JAL, Exit::OnTape)
			EE_SUCC((Op_DADDU<>), Op_LWC1_2)
			EE_SUCC((Op_Store<u64, 7>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_ORI<>), Op_ADDIU)
			EE_SUCC((Op_Generic), Op_SWC1_2)
			EE_SUCC((Op_SQ2<>), Op_LQ, true)
			EE_SUCC((Op_LQ<true>), Op_JR, Exit::OnTape)
			EE_SUCC((Op_TransferRun<16, false>), Op_MTHiLo, false, 1)
			EE_SUCC((Op_MFHiLo<true, 0>), Op_SWC1)
			EE_SUCC((Op_Term_BranchExit<Exit::WaitLoop>), Op_LQ, true)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_AddSubS, false, true)
			EE_SUCC((Op_ADDU<>), Op_BLEZL, Exit::OnTape)
			EE_SUCC((Op_SLTIU<>), Op_Store, u64, 7)
			EE_SUCC((Op_DADDU<>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_JR<Exit::OnTape>), Op_LWC1)
			EE_SUCC((Op_SRA<>), Op_SLL)
			EE_SUCC((Op_CmpS<3>), Op_LWC1)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_SUBU)
			EE_SUCC((Op_SLTI<>), Op_Load, u32, true, 3, true, true)
			EE_SUCC((Op_SWC1<>), Op_AddSubS, false, false)
			EE_SUCC((Op_Load<u32, true, 3, true, true>), Op_Mult, false, 0, true)
			EE_SUCC((Op_SWC1<>), Op_SQ)
			EE_SUCC((Op_SD2<>), Op_ADDIU)
			EE_SUCC((Op_ANDI<>), Op_BNEL, Exit::OnTape)
			EE_SUCC((Op_BEQ<Exit::OnTape>), Op_Load, u16, false, 1, true, true)
			EE_SUCC((Op_DSLL<>), Op_Load, u64, false, 7, true, false)
			EE_SUCC((Op_Term_BranchExit<Exit::Plain>), Op_XORI)
			EE_SUCC((Op_SWC1<>), Op_SWC1_2)
			EE_SUCC((Op_Load<u16, false, 1, true, true>), Op_BNEL, Exit::OnTape)
#undef EE_SUCC
		};

		static_assert([] {
			for (const EeSuccPair& p : kSuccPairs)
			{
				if (p.next == &Op_Term_BranchExit<Exit::Spin>)
					return false;
			}
			return true;
		}(), "MissSpin rewrites a Spin exit on the tape while the block runs, so it can't end a pair");

		static EeTapeFn JoinedFn(EeTapeFn fn, EeTapeFn next)
		{
			for (const EeSuccPair& p : kSuccPairs)
			{
				if (p.fn == fn && p.next == next)
					return p.joined;
			}
			return nullptr;
		}

		// After kSpinMissLimit failed checks in a row the block gets the plain exit back until it is rebuilt.
		static void MissSpin(EEBlockHeader* blk)
		{
			if (++blk->spin_misses < kSpinMissLimit)
				return;
			EeTapeOp* op = &g_ee_pool_tape[blk->pool_offset];
			while (op->fn != Op_Term_BranchExit<Exit::Spin>)
				++op;
			op->fn = Op_Term_BranchExit<Exit::Plain>;
		}

		// Runs one lap from tar on the registers as they are, with the block words and charges the tape would use,
		// and puts the registers back. Returns the lap's cycles if it ends at tar in the state it started from.
		static u64 SpinLapCycles(EeExecCtx* ctx, EEBlockHeader* blk, GPR_reg* gpr,
			const vtlb_private::VTLBVirtual* vmap, u32 tar)
		{
			GPR_reg start[32];
			std::memcpy(start, gpr, sizeof(start));
			const u32 saved_code = cpuRegs.code;
			const u32 rem = *ctx->cpuBlockCycles;
			u32 lap_rem = rem;
			u64 lap_cycles = 0;
			u32 last_tar = tar;
			bool closed = false;
			bool goes_on = false;
			u32 pc = tar;
			EEBlockHeader* link = blk->taken_link;
			for (u32 n = 0; n < kSpinMaxBlocks && !closed; ++n)
			{
				EEBlockHeader* const b = goes_on ? (IsChainable(link, pc, ctx) ? link : nullptr) : SpinNextBlock(link, pc, ctx);
				if (!b || (b->flags & BLOCK_FLAG_PURE) == 0)
					break;
				goes_on = b->goes_on;
				const bool ends_branch = (b->flags & BLOCK_FLAG_ENDS_WITH_BRANCH) != 0;
				const u32 body = b->instruction_count - (ends_branch ? 1u : 0u);
				bool ran = true;
				for (u32 w = 0; ran && w < body; ++w)
					ran = SpinRunWord(b, w, gpr, vmap, ctx);
				if (!ran)
					break;
				bool taken = false;
				u32 to = b->taken_pc;
				if (ends_branch)
				{
					const u32 code = g_ee_pool_code[b->pool_offset + body];
					taken = SpinBranchTaken(code, gpr);
					if ((code >> 26) == 0)
					{
						to = gpr[(code >> 21) & 0x1Fu].UL[0];
						if ((code & 0x3Fu) == 0x09 && ((code >> 11) & 0x1Fu) != 0)
							gpr[(code >> 11) & 0x1Fu].UD[0] = static_cast<u32>(b->start_pc + ((body + 2u) << 2));
					}
					const bool likely = (b->flags & BLOCK_FLAG_IS_LIKELY_BRANCH) != 0;
					if ((taken || !likely) && !SpinRunWord(b, b->instruction_count, gpr, vmap, ctx))
						break;
				}
				// The same target twice in a row sends a WaitLoop exit to intCheckWaitLoop.
				if (taken && (b->flags & BLOCK_FLAG_MAY_WAITLOOP) != 0 && to == last_tar)
					break;
				if (taken)
				{
					last_tar = to;
					const u32 bc = lap_rem + static_cast<u32>(b->taken_total) * ctx->eighths;
					lap_cycles += std::max(1u, bc >> 3);
					lap_rem = bc & 7u;
					pc = to;
					link = b->taken_link;
				}
				else if (ends_branch)
				{
					const u32 bc = lap_rem + static_cast<u32>(b->not_taken_total) * ctx->eighths;
					lap_cycles += bc >> 3;
					lap_rem = bc & 7u;
					pc = b->fallthrough_pc;
					link = b->fallthrough_link;
				}
				else
				{
					lap_rem += static_cast<u32>(b->goes_on ? b->taken_total : b->not_taken_total) * ctx->eighths;
					pc = b->fallthrough_pc;
					link = b->fallthrough_link;
				}
				closed = (pc == tar);
			}
			const bool fixed = closed && lap_cycles != 0 && lap_rem == rem && std::memcmp(start, gpr, sizeof(start)) == 0;
			std::memcpy(gpr, start, sizeof(start));
			cpuRegs.code = saved_code;
			return fixed ? lap_cycles : 0;
		}

		// Every lap of a countdown costs the same whole number of cycles and takes one off the counter. Returns how
		// many more laps branch back, and takes `most` of them at most.
		static u64 TakeCountdownLaps(const EEBlockHeader* blk, GPR_reg* gpr, u64 most)
		{
			const u32 slot = blk->pool_offset + blk->instruction_count;
			GPR_reg& counter = gpr[(g_ee_pool_code[slot - 1u] >> 21) & 0x1Fu];
			// The branch reads the counter after a step in the body, before a step in the delay slot.
			const u64 left = counter.UL[0] - (g_ee_pool_code[slot] == 0 ? 1u : 0u);
			const u64 laps = std::min(left, most);
			counter.SD[0] = static_cast<s32>(counter.UL[0] - static_cast<u32>(laps));
			return laps;
		}

		[[gnu::cold, gnu::noinline]] static void SkipSpinLaps(
			EeExecCtx* ctx, EEBlockHeader* blk, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, u32 tar)
		{
			const bool countdown = (blk->flags & BLOCK_FLAG_COUNTDOWN) != 0;
			// Another IOP thread mode lets the IOP write EE memory while the lap runs.
			const u64 lap_cycles = (IopThread::GetMode() != IopThreadMode::Off) ? 0 :
								   countdown ? (static_cast<u32>(blk->taken_total) * ctx->eighths) >> 3 :
											   SpinLapCycles(ctx, blk, gpr, vmap, tar);
			if (lap_cycles == 0)
			{
				MissSpin(blk);
				return;
			}
			blk->spin_misses = 0;
			u64 laps = (cpuRegs.nextEventCycle - cpuRegs.cycle - 1u) / lap_cycles;
			if (countdown)
				laps = TakeCountdownLaps(blk, gpr, laps);
			cpuRegs.cycle += laps * lap_cycles;
#ifdef PCSX2_RECOMPILER_TESTS
			s_spin_skips += (laps != 0) ? 1u : 0u;
#endif
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_SpinBackEdge(EE_ARGS)
		{
			const u32 tar = static_cast<u32>(br);
			*ctx->cpuBlockCycles = rem;
			cpuRegs.cycle = cycle;
			SkipSpinLaps(ctx, blk, gpr, vmap, tar);
			cycle = cpuRegs.cycle;
			if (IsChainable(blk->taken_link, tar, ctx)) [[likely]]
				EE_CHAIN_TO(blk->taken_link);
			EE_TAIL(Slow_Chain<true>);
		}

#if VU_NEON_INTERP
		static bool Cop2FmacFlagsDead(const u32* words, u32 i, u32 body_end);
#endif

		// The exclusive end also bounds flag lookahead for a cached delay slot.
		static bool DecodeBodyOp(EeTapeOp& out, const u32* words, u32 index, u32 end)
		{
			const u32 code = words[index];
			out = {};
			out.meta = static_cast<u8>(index);
			const u32 opcode = code >> 26;
			const u8 rs = static_cast<u8>((code >> 21) & 0x1Fu);
			const u8 rt = static_cast<u8>((code >> 16) & 0x1Fu);
			const u8 rd = static_cast<u8>((code >> 11) & 0x1Fu);
			const u8 sa = static_cast<u8>((code >> 6) & 0x1Fu);
			const u32 sext16 = static_cast<u32>(static_cast<s32>(static_cast<s16>(code)));

			switch (opcode)
			{
				case 0x00: // SPECIAL
				{
					const u32 funct = code & 0x3Fu;
					switch (funct)
					{
						case 0x00: out.fn = rd ? Op_SLL<> : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x02: out.fn = rd ? Op_SRL<> : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x03: out.fn = rd ? Op_SRA<> : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x04: out.fn = rd ? Op_SLLV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x06: out.fn = rd ? Op_SRLV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x07: out.fn = rd ? Op_SRAV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x0A: out.fn = rd ? Op_MOVZ<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x0B: out.fn = rd ? Op_MOVN<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x0F: out.fn = Op_NOP; return true; // SYNC
						case 0x10: out.fn = rd ? Op_MFHiLo<true, 0> : Op_NOP; out.rd = rd; return true;
						case 0x11: out.fn = Op_MTHiLo<true, 0>; out.rs = rs; return true;
						case 0x12: out.fn = rd ? Op_MFHiLo<false, 0> : Op_NOP; out.rd = rd; return true;
						case 0x13: out.fn = Op_MTHiLo<false, 0>; out.rs = rs; return true;
						case 0x18: out.fn = rd ? Op_Mult<false, 0, true> : Op_Mult<false, 0, false>; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x19: out.fn = rd ? Op_Mult<true, 0, true> : Op_Mult<true, 0, false>; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x14: out.fn = rd ? Op_DSLLV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x16: out.fn = rd ? Op_DSRLV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x17: out.fn = rd ? Op_DSRAV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						// Into $zero they can still overflow, so that stays generic.
						case 0x20:
						case 0x22:
							if (!rd)
								break;
							out.fn = funct == 0x20 ? Op_AddTrap<false, false> : Op_AddTrap<false, true>;
							out.rd = rd;
							out.rs = rs;
							out.rt = rt;
							return true;
						case 0x21: out.fn = rd ? Op_ADDU<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x23: out.fn = rd ? Op_SUBU<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x24: out.fn = rd ? Op_AND<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x25: out.fn = rd ? Op_OR<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x26: out.fn = rd ? Op_XOR<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x27: out.fn = rd ? Op_NOR<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x2A: out.fn = rd ? Op_SLT<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x2B: out.fn = rd ? Op_SLTU<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x2D: out.fn = rd ? Op_DADDU<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x2F: out.fn = rd ? Op_DSUBU<> : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x38: out.fn = rd ? Op_DSLL<> : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x3A: out.fn = rd ? Op_DSRL<> : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x3B: out.fn = rd ? Op_DSRA<> : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x3C: out.fn = rd ? Op_DSLL<> : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa + 32; return true;
						case 0x3E: out.fn = rd ? Op_DSRL<> : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa + 32; return true;
						case 0x3F: out.fn = rd ? Op_DSRA<> : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa + 32; return true;
						default: break;
					}
					break;
				}
				case 0x08:
					if (!rt)
						break;
					out.fn = Op_AddTrap<true, false>;
					out.rd = rt;
					out.rs = rs;
					out.imm = sext16;
					return true;
				case 0x09: out.fn = rt ? Op_ADDIU<> : Op_NOP; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x0A: out.fn = rt ? Op_SLTI<> : Op_NOP; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x0B: out.fn = rt ? Op_SLTIU<> : Op_NOP; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x0C: out.fn = rt ? Op_ANDI<> : Op_NOP; out.rd = rt; out.rs = rs; out.imm = code & 0xFFFFu; return true;
				case 0x0D: out.fn = rt ? Op_ORI<> : Op_NOP; out.rd = rt; out.rs = rs; out.imm = code & 0xFFFFu; return true;
				case 0x0E: out.fn = rt ? Op_XORI<> : Op_NOP; out.rd = rt; out.rs = rs; out.imm = code & 0xFFFFu; return true;
				case 0x0F: out.fn = rt ? Op_LUI<> : Op_NOP; out.rd = rt; out.imm = code << 16; return true;
				case 0x10: // COP0
				{
					if (rs == 0 && (code & 0x7FFu) == 0)
					{
						if (rd == 12)
						{
							out.fn = rt ? Op_MFC0_Status : Op_NOP;
							out.rd = rt;
							return true;
						}
						if (rd != 9 && rd != 24 && rd != 25)
						{
							out.fn = rt ? Op_MFC0_Simple : Op_NOP;
							out.rd = rt;
							out.rs = rd;
							return true;
						}
					}
					break;
				}
				case 0x11: // COP1
				{
					if (rs == 0)
					{
						out.fn = rt ? Op_MFC1<> : Op_NOP;
						out.rd = rt;
						out.rs = rd;
						return true;
					}
					if (rs == 4)
					{
						out.fn = Op_MTC1<>;
						out.rd = rd;
						out.rt = rt;
						return true;
					}
					EeTapeFn fn = nullptr;
					if (rs == 0x10) // .S
					{
						switch (code & 0x3Fu)
						{
							case 0x00: fn = Op_AddSubS<false, false>; break;
							case 0x01: fn = Op_AddSubS<true, false>; break;
							case 0x02: fn = Op_MulS<false>; break;
							case 0x05: fn = Op_ABS_S; break;
							case 0x06: fn = Op_MOV_S<>; break;
							case 0x07: fn = Op_NEG_S; break;
							case 0x18: fn = Op_AddSubS<false, true>; break;
							case 0x19: fn = Op_AddSubS<true, true>; break;
							case 0x1A: fn = Op_MulS<true>; break;
							case 0x1C: fn = Op_MaddSubS<false, false>; break;
							case 0x1D: fn = Op_MaddSubS<true, false>; break;
							case 0x1E: fn = Op_MaddSubS<false, true>; break;
							case 0x1F: fn = Op_MaddSubS<true, true>; break;
							case 0x24: fn = Op_CVT_W_S; break;
							case 0x28: fn = Op_MaxMinS<true>; break;
							case 0x29: fn = Op_MaxMinS<false>; break;
							case 0x30: fn = Op_CmpS<0>; break;
							case 0x32: fn = Op_CmpS<1>; break;
							case 0x34: fn = Op_CmpS<2>; break;
							case 0x36: fn = Op_CmpS<3>; break;
							default: break;
						}
					}
					else if (rs == 0x14 && (code & 0x3Fu) == 0x20) // CVT.S.W
					{
						fn = Op_CVT_S_W<>;
					}
					if (fn)
					{
						out.fn = fn;
						out.rd = sa;
						out.rs = rd;
						out.rt = rt;
#ifdef PCSX2_RECOMPILER_TESTS
						++s_tape_fpu_ops;
#endif
						return true;
					}
					break;
				}
				case 0x12: // COP2 macro ops; VCALLMS and VCALLMSR start VU0, so they stay generic
				{
					const u32 funct = code & 0x3Fu;
					if (rs < 0x10)
					{
						// A transfer with the .I bit waits for VU0.
						if (code & 1u)
							break;
						if (rs == 0x01u)
							out.fn = Op_QMFC2<>;
						else if (rs == 0x02u)
							out.fn = rd < REG_STATUS_FLAG ? Op_CFC2<true> : Op_CFC2<false>;
						else if (rs == 0x05u)
							out.fn = Op_QMTC2<>;
						else if (rs == 0x06u && rd < REG_STATUS_FLAG)
							out.fn = Op_CTC2Vi;
						else
							break;
						out.rd = rd;
						out.rt = rt;
#ifdef PCSX2_RECOMPILER_TESTS
						++s_tape_cop2_transfer_ops;
#endif
						return true;
					}
					if (funct == 0x38u || funct == 0x39u)
						break;
					out.imm = code;
#ifdef PCSX2_RECOMPILER_TESTS
					++s_tape_cop2_ops;
#endif
#if VU_NEON_INTERP
					EeTapeFn handler = Cop2FmacFor<true>(code);
					if (!handler)
						handler = Cop2VectorFor(code);
					else if (Cop2FmacFlagsDead(words, index, end))
						handler = Cop2FmacFor<false>(code);
					if (handler)
					{
						out.fn = handler;
						out.rd = sa;
						out.rs = rd;
						out.rt = rt;
						return true;
					}
#endif
					const bool special2 = funct >= 0x3Cu;
					out.fn = Op_Cop2Macro<>;
					out.rs = special2;
					out.rd = static_cast<u8>(special2 ? ((code & 3u) | ((code >> 4) & 0x7Cu)) : funct);
					return true;
				}
				case 0x19: out.fn = rt ? Op_DADDIU<> : Op_NOP; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x1C: // MMI
				{
					const u32 funct = code & 0x3Fu;
					EeTapeFn fn = nullptr;
					u8 m_rs = rs;
					u8 m_rt = rt;
					bool elide_zero = true;
					switch (funct)
					{
						case 0x04: fn = Op_PLZCW; break;
						case 0x10: fn = Op_MFHiLo<true, 1>; break;
						case 0x11: fn = Op_MTHiLo<true, 1>; elide_zero = false; break;
						case 0x12: fn = Op_MFHiLo<false, 1>; break;
						case 0x13: fn = Op_MTHiLo<false, 1>; elide_zero = false; break;
						case 0x18: fn = rd ? Op_Mult<false, 1, true> : Op_Mult<false, 1, false>; elide_zero = false; break;
						case 0x19: fn = rd ? Op_Mult<true, 1, true> : Op_Mult<true, 1, false>; elide_zero = false; break;
#if defined(__aarch64__) || defined(_M_ARM64)
						case 0x08: // MMI0
							switch (sa)
							{
								case 0x00: fn = Op_PADDW; break;
								case 0x01: fn = Op_PSUBW; break;
								case 0x02: fn = Op_PCGTW; break;
								case 0x03: fn = Op_PMAXW; break;
								case 0x04: fn = Op_PADDH; break;
								case 0x05: fn = Op_PSUBH; break;
								case 0x06: fn = Op_PCGTH; break;
								case 0x07: fn = Op_PMAXH; break;
								case 0x08: fn = Op_PADDB; break;
								case 0x09: fn = Op_PSUBB; break;
								case 0x0A: fn = Op_PCGTB; break;
								case 0x10: fn = Op_PADDSW; break;
								case 0x11: fn = Op_PSUBSW; break;
								case 0x12: fn = Op_PEXTLW; break;
								case 0x13: fn = Op_PPACW; break;
								case 0x14: fn = Op_PADDSH; break;
								case 0x15: fn = Op_PSUBSH; break;
								case 0x16: fn = Op_PEXTLH; break;
								case 0x17: fn = Op_PPACH; break;
								case 0x18: fn = Op_PADDSB; break;
								case 0x19: fn = Op_PSUBSB; break;
								case 0x1A: fn = Op_PEXTLB; break;
								case 0x1B: fn = Op_PPACB; break;
								case 0x1E: fn = Op_PEXT5; break;
								case 0x1F: fn = Op_PPAC5; break;
								default: break;
							}
							break;
						case 0x09: // MMI2
							switch (sa)
							{
								case 0x02: fn = Op_PSLLVW; break;
								case 0x03: fn = Op_PSRLVW; break;
								case 0x08: fn = Op_PMFHI; break;
								case 0x09: fn = Op_PMFLO; break;
								case 0x0A: fn = Op_PINTH; break;
								case 0x0E: fn = Op_PCPYLD; break;
								case 0x10: fn = rd ? Op_PMADDH_Sub<true, false> : Op_PMADDH_Sub<false, false>; elide_zero = false; break;
								case 0x11: fn = rd ? Op_PHMADH_Sub<true, false> : Op_PHMADH_Sub<false, false>; elide_zero = false; break;
								case 0x12: fn = Op_PAND; break;
								case 0x13: fn = Op_PXOR; break;
								case 0x14: fn = rd ? Op_PMADDH_Sub<true, true> : Op_PMADDH_Sub<false, true>; elide_zero = false; break;
								case 0x15: fn = rd ? Op_PHMADH_Sub<true, true> : Op_PHMADH_Sub<false, true>; elide_zero = false; break;
								case 0x1A: fn = Op_PEXEH; break;
								case 0x1B: fn = Op_PREVH; break;
								case 0x1C: fn = rd ? Op_PMULTH<true> : Op_PMULTH<false>; elide_zero = false; break;
								case 0x1E: fn = Op_PEXEW; break;
								case 0x1F: fn = Op_PROT3W; break;
								default: break;
							}
							break;
						case 0x28: // MMI1
							switch (sa)
							{
								case 0x01: fn = Op_PABSW; break;
								case 0x02: fn = Op_PCEQW; break;
								case 0x03: fn = Op_PMINW; break;
								case 0x04: fn = Op_PADSBH; break;
								case 0x05: fn = Op_PABSH; break;
								case 0x06: fn = Op_PCEQH; break;
								case 0x07: fn = Op_PMINH; break;
								case 0x0A: fn = Op_PCEQB; break;
								case 0x10: fn = Op_PADDUW; break;
								case 0x11: fn = Op_PSUBUW; break;
								case 0x12: fn = Op_PEXTUW; break;
								case 0x14: fn = Op_PADDUH; break;
								case 0x15: fn = Op_PSUBUH; break;
								case 0x16: fn = Op_PEXTUH; break;
								case 0x18: fn = Op_PADDUB; break;
								case 0x19: fn = Op_PSUBUB; break;
								case 0x1A: fn = Op_PEXTUB; break;
								default: break;
							}
							break;
						case 0x29: // MMI3
							switch (sa)
							{
								case 0x03: fn = Op_PSRAVW; break;
								case 0x08: fn = Op_PMTHI; elide_zero = false; break;
								case 0x09: fn = Op_PMTLO; elide_zero = false; break;
								case 0x0A: fn = Op_PINTEH; break;
								case 0x0E: fn = Op_PCPYUD; break;
								case 0x12: fn = Op_POR; break;
								case 0x13: fn = Op_PNOR; break;
								case 0x1A: fn = Op_PEXCH; break;
								case 0x1B: fn = Op_PCPYH; break;
								case 0x1E: fn = Op_PEXCW; break;
								default: break;
							}
							break;
						case 0x34: fn = Op_PSLLH; m_rs = rt; m_rt = sa & 0xFu; break;
						case 0x36: fn = Op_PSRLH; m_rs = rt; m_rt = sa & 0xFu; break;
						case 0x37: fn = Op_PSRAH; m_rs = rt; m_rt = sa & 0xFu; break;
						case 0x3C: fn = Op_PSLLW; m_rs = rt; m_rt = sa; break;
						case 0x3E: fn = Op_PSRLW; m_rs = rt; m_rt = sa; break;
						case 0x3F: fn = Op_PSRAW; m_rs = rt; m_rt = sa; break;
#endif
						default: break;
					}
					if (fn)
					{
						out.fn = (elide_zero && rd == 0) ? Op_NOP : fn;
						out.rd = rd;
						out.rs = m_rs;
						out.rt = m_rt;
#ifdef PCSX2_RECOMPILER_TESTS
						++s_tape_mmi_ops;
#endif
						return true;
					}
					break;
				}
				case 0x1E: out.fn = rt ? Op_LQ<true> : Op_LQ<false>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x1F: out.fn = Op_SQ<>; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				case 0x20: out.fn = rt ? Op_Load<u8, true, 0, true, true> : Op_Load<u8, true, 0, false, true>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x21: out.fn = rt ? Op_Load<u16, true, 1, true, true> : Op_Load<u16, true, 1, false, true>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x23: out.fn = rt ? Op_Load<u32, true, 3, true, true> : Op_Load<u32, true, 3, false, true>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x24: out.fn = rt ? Op_Load<u8, false, 0, true, true> : Op_Load<u8, false, 0, false, true>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x25: out.fn = rt ? Op_Load<u16, false, 1, true, true> : Op_Load<u16, false, 1, false, true>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x27: out.fn = rt ? Op_Load<u32, false, 3, true, false> : Op_Load<u32, false, 3, false, false>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x28: out.fn = Op_Store<u8, 0>; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				case 0x29: out.fn = Op_Store<u16, 1>; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				case 0x2B: out.fn = Op_Store<u32, 3>; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				case 0x31: out.fn = Op_LWC1<>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x33: out.fn = Op_NOP; return true; // PREF
				case 0x36:
				case 0x3E:
					out.fn = opcode == 0x36 ? Op_LQC2<> : Op_SQC2<>;
					out.rt = rt;
					out.rs = rs;
					out.imm = sext16;
#ifdef PCSX2_RECOMPILER_TESTS
					++s_tape_cop2_transfer_ops;
#endif
					return true;
				case 0x37: out.fn = rt ? Op_Load<u64, false, 7, true, false> : Op_Load<u64, false, 7, false, false>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x39: out.fn = Op_SWC1<>; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				case 0x3F: out.fn = Op_Store<u64, 7>; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				default: break;
			}

			out.fn = Op_Generic;
			return false;
		}

		// LW/SW and COP2 runs start at two; LD/SD/LQ/SQ have separate pair handlers.
		// A load into the GPR base ends the run. VF registers cannot change that base.
		static u32 TryTransferRun(EeTapeOp& out, const u32* code, u32 i, u32 end)
		{
			const u32 first = code[i];
			EeTapeFn fn;
			u32 size;
			bool load;
			switch (first >> 26)
			{
				case 0x21u: fn = Op_TransferRun<2, false>; size = 2; load = true; break;
				case 0x25u: fn = Op_TransferRun<2, false, TransferBank::UnsignedHalf>; size = 2; load = true; break;
				case 0x29u: fn = Op_TransferRun<2, true>; size = 2; load = false; break;
				case 0x31u: fn = Op_TransferRun<4, false, TransferBank::Cop1>; size = 4; load = true; break;
				case 0x39u: fn = Op_TransferRun<4, true, TransferBank::Cop1>; size = 4; load = false; break;
				case 0x23u: fn = Op_TransferRun<4, false>; size = 4; load = true; break;
				case 0x2Bu: fn = Op_TransferRun<4, true>; size = 4; load = false; break;
				case 0x37u: fn = Op_TransferRun<8, false>; size = 8; load = true; break;
				case 0x3Fu: fn = Op_TransferRun<8, true>; size = 8; load = false; break;
				case 0x1Eu: fn = Op_TransferRun<16, false>; size = 16; load = true; break;
				case 0x1Fu: fn = Op_TransferRun<16, true>; size = 16; load = false; break;
				case 0x36u: fn = Op_TransferRun<16, false, TransferBank::Cop2>; size = 16; load = true; break;
				case 0x3Eu: fn = Op_TransferRun<16, true, TransferBank::Cop2>; size = 16; load = false; break;
				default: return 0;
			}
			const bool cop1 = (first >> 26) == 0x31u || (first >> 26) == 0x39u;
			const bool cop2 = (first >> 26) == 0x36u || (first >> 26) == 0x3Eu;
			const u32 base = (first >> 21) & 0x1Fu;
			const s32 imm = static_cast<s16>(first);
			const u32 firstReg = (first >> 16) & 0x1Fu;
			if (i + 1u >= end)
				return 0;
			const bool descending = static_cast<s16>(code[i + 1u]) == imm - static_cast<s32>(size);
			const s32 stride = descending ? -static_cast<s32>(size) : static_cast<s32>(size);
			bool sequential = size == 16;
			u32 len = 0;
			while (i + len < end && len < 0xFFu)
			{
				const u32 w = code[i + len];
				const u32 rt = (w >> 16) & 0x1Fu;
				// F0 is writable; only GPR loads can change the addressing base.
				if ((w >> 21) != (first >> 21) || static_cast<s16>(w) != imm + static_cast<s32>(len) * stride || (load && !cop1 && rt == 0))
					break;
				sequential &= descending ? rt + len == firstReg : rt == firstReg + len;
				++len;
				if (load && !cop1 && !cop2 && rt == base)
					break;
			}
			// Dedicated two-word COP1 and double/quad handlers assume ascending addresses.
			if (len < (descending || (size <= 4 && !cop1) || cop2 ? 2u : 3u))
				return 0;
#ifdef PCSX2_RECOMPILER_TESTS
			if (cop2)
				s_tape_cop2_transfer_ops += len;
#endif
			if (sequential)
			{
				if (cop2)
					fn = load ? Op_TransferRun<16, false, TransferBank::Cop2, true> : Op_TransferRun<16, true, TransferBank::Cop2, true>;
				else
					fn = load ? Op_TransferRun<16, false, TransferBank::Gpr, true> : Op_TransferRun<16, true, TransferBank::Gpr, true>;
			}
			const u32 lowOffset = static_cast<u32>(imm) - (descending ? (len - 1u) * size : 0u);
			const u32 reg = !descending ? firstReg : sequential ? firstReg - (len - 1u) : kDescendingRun;
			out = EeTapeOp{fn, static_cast<u8>(len), static_cast<u8>(base), static_cast<u8>(reg), static_cast<u8>(i), lowOffset};
			return len;
		}

		template <u32 First, u32 Second = First>
		static EeTapeFn Cop1PairHandler(bool forward)
		{
			return forward ? Op_Cop1Pair<First, Second, true> : Op_Cop1Pair<First, Second, false>;
		}

		static bool TryFusePair(EeTapeOp& out, u32 code1, u32 code2, u8 meta)
		{
			const u32 op1 = code1 >> 26;
			const u32 op2 = code2 >> 26;
			const u8 rs1 = static_cast<u8>((code1 >> 21) & 0x1Fu);
			const u8 rs2 = static_cast<u8>((code2 >> 21) & 0x1Fu);
			const u8 rt1 = static_cast<u8>((code1 >> 16) & 0x1Fu);
			const u8 rt2 = static_cast<u8>((code2 >> 16) & 0x1Fu);

#if defined(__aarch64__) || defined(_M_ARM64)
			if (op1 == 0x1C && op2 == op1 && ((code1 ^ code2) & 0x7FFu) == 0)
			{
				const u8 rd1 = (code1 >> 11) & 31u;
				const u8 rd2 = (code2 >> 11) & 31u;
				if (rd1 && rd2 && rd1 != rs2 && rd1 != rt2)
				{
					EeTapeFn fn;
					switch (code1 & 0x7FFu)
					{
						case 0x0A8: fn = Op_PackedPair<0x0A8>; break; // PCEQW
						case 0x489: fn = Op_PackedPair<0x489>; break; // PAND
						case 0x4C9: fn = Op_PackedPair<0x4C9>; break; // PXOR
						case 0x4A9: fn = Op_PackedPair<0x4A9>; break; // POR
						default: return false;
					}
					out = EeTapeOp{fn, rd1, rs1, rt1, meta, code2};
					return true;
				}
			}
#endif

			if (op1 == 0 && op2 == 0 && rs1 == 0 && (code2 & 0x7C0u) == 0)
			{
				const u32 shiftFn = code1 & 63;
				const u32 combineFn = code2 & 63;
				const u8 rd1 = (code1 >> 11) & 31;
				const u32 rd2 = (code2 >> 11) & 31;
				if ((shiftFn == 0 || shiftFn == 0x38 || shiftFn == 0x3C) && (combineFn == 0x21 || combineFn == 0x25) &&
					rd1 && rd2 && (rs2 == rd1 || rt2 == rd1))
				{
					const u32 shift = ((code1 >> 6) & 31) + (shiftFn == 0x3C ? 32 : 0);
					const bool add = combineFn == 0x21;
					const EeTapeFn fn = shiftFn ? (add ? Op_ShiftCombine<true, true> : Op_ShiftCombine<true, false>) :
						(add ? Op_ShiftCombine<false, true> : Op_ShiftCombine<false, false>);
					out = EeTapeOp{fn, rd1, rt1, rs2 == rd1 ? rt2 : rs2, meta, (rd2 << 6) | shift};
					return true;
				}
			}

			if (op1 == 0x11 && rs1 == 0x10 && op2 == op1 && rs2 == rs1)
			{
				const u8 fd = (code1 >> 6) & 31;
				const u8 fs = (code1 >> 11) & 31;
				const bool forward = fd == ((code2 >> 11) & 31) || fd == rt2;
				EeTapeFn fn;
				// One dispatch, two operations: even a dependent MUL.S + ADD.S still
				// rounds twice, and MAX.S/MIN.S keep their operand order.
				switch (((code1 & 63) << 8) | (code2 & 63))
				{
					case 0x0000: fn = Cop1PairHandler<0>(forward); break;
					case 0x0101: fn = Cop1PairHandler<1>(forward); break;
					case 0x0202: fn = Cop1PairHandler<2>(forward); break;
					case 0x0200: fn = Cop1PairHandler<2, 0>(forward); break;
					case 0x0201: fn = Cop1PairHandler<2, 1>(forward); break;
					case 0x2828: fn = Cop1PairHandler<0x28>(forward); break;
					case 0x2929: fn = Cop1PairHandler<0x29>(forward); break;
					case 0x2829: fn = Cop1PairHandler<0x28, 0x29>(forward); break;
					case 0x2928: fn = Cop1PairHandler<0x29, 0x28>(forward); break;
					default: return false;
				}
				out = EeTapeOp{fn, fd, fs, rt1, meta, code2};
#ifdef PCSX2_RECOMPILER_TESTS
				s_tape_fpu_ops += 2;
#endif
				return true;
			}

			// LUI rt, hi + ORI/ADDIU rt, rt, lo -> single Op_LUI with combined imm32.
			if (op1 == 0x0Fu && rt1 != 0 && rs2 == rt1 && rt2 == rt1)
			{
				if (op2 == 0x0Du)
				{
					out = EeTapeOp{Op_LUI<>, rt1, 0, 0, meta, (code1 << 16) | (code2 & 0xFFFFu)};
					return true;
				}
				if (op2 == 0x09u)
				{
					const u32 imm32 = (code1 << 16) + static_cast<u32>(static_cast<s32>(static_cast<s16>(code2)));
					out = EeTapeOp{Op_LUI<>, rt1, 0, 0, meta, imm32};
					return true;
				}
			}

			if (op1 != op2 || rs1 != rs2)
				return false;

			const s32 imm1 = static_cast<s32>(static_cast<s16>(code1));
			const s32 imm2 = static_cast<s32>(static_cast<s16>(code2));
			switch (op1)
			{
				case 0x1Fu: // SQ + SQ (+16)
					if (imm2 == imm1 + 16)
					{
						out = EeTapeOp{Op_SQ2<>, rt2, rs1, rt1, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				case 0x1Eu: // LQ + LQ (+16)
					if (imm2 == imm1 + 16 && rt1 != 0 && rt2 != 0 && rt1 != rs1)
					{
						out = EeTapeOp{Op_LQ2<>, rt1, rs1, rt2, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				case 0x3Fu: // SD + SD (+8)
					if (imm2 == imm1 + 8)
					{
						out = EeTapeOp{Op_SD2<>, rt2, rs1, rt1, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				case 0x37u: // LD + LD (+8)
					if (imm2 == imm1 + 8 && rt1 != 0 && rt2 != 0 && rt1 != rs1)
					{
						out = EeTapeOp{Op_LD2<>, rt1, rs1, rt2, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				case 0x39u: // SWC1 + SWC1 (+4)
					if (imm2 == imm1 + 4)
					{
						out = EeTapeOp{Op_SWC1_2<>, rt2, rs1, rt1, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				case 0x31u: // LWC1 + LWC1 (+4)
					if (imm2 == imm1 + 4)
					{
						out = EeTapeOp{Op_LWC1_2<>, rt1, rs1, rt2, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				default:
					break;
			}
			return false;
		}

		// Pre-decode a branch with a cached delay slot; returns true if specialized.
		template <Exit kNext>
		static bool DecodeBranchOp(EeTapeOp& out, u32 code, u32 branch_pc, u8 meta, u32& out_static_target)
		{
			out = {};
			out.meta = meta;
			out_static_target = 0;
			const u32 opcode = code >> 26;
			const u8 rs = static_cast<u8>((code >> 21) & 0x1Fu);
			const u8 rt = static_cast<u8>((code >> 16) & 0x1Fu);
			const u8 rd = static_cast<u8>((code >> 11) & 0x1Fu);
			const u32 rel_target =
				branch_pc + 4u + (static_cast<u32>(static_cast<s32>(static_cast<s16>(code))) << 2);
			const u32 jump_target = ((branch_pc + 4u) & 0xF0000000u) | ((code & 0x03FFFFFFu) << 2);

			switch (opcode)
			{
				case 0x00:
				{
					const u32 funct = code & 0x3Fu;
					if (funct == 0x08 && !EmuConfig.Gamefixes.GoemonTlbHack)
					{
						out.fn = Op_JR<kNext>;
						out.rs = rs;
						return true;
					}
					if (funct == 0x09)
					{
						out.fn = rd ? Op_JALR<true, kNext> : Op_JALR<false, kNext>;
						out.rd = rd;
						out.rs = rs;
						return true;
					}
					break;
				}
				case 0x01:
				{
					out.rs = rs;
					out.imm = rel_target;
					switch (rt)
					{
						case 0x00: out.fn = Op_BLTZ<kNext>; out_static_target = rel_target; return true;
						case 0x01: out.fn = Op_BGEZ<kNext>; out_static_target = rel_target; return true;
						case 0x02: out.fn = Op_BLTZL<kNext>; out_static_target = rel_target; return true;
						case 0x03: out.fn = Op_BGEZL<kNext>; out_static_target = rel_target; return true;
						case 0x10: out.fn = Op_BLTZAL<kNext>; out_static_target = rel_target; return true;
						case 0x11: out.fn = Op_BGEZAL<kNext>; out_static_target = rel_target; return true;
						default: break;
					}
					break;
				}
				case 0x02: out.fn = Op_J<kNext>; out.imm = jump_target; out_static_target = jump_target; return true;
				case 0x03:
					if (!EmuConfig.Gamefixes.GoemonTlbHack || jump_target != 0x3563b8u)
					{
						out.fn = Op_JAL<kNext>;
						out.imm = jump_target;
						out_static_target = jump_target;
						return true;
					}
					break;
				case 0x04: out.fn = Op_BEQ<kNext>; out.rs = rs; out.rt = rt; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x05: out.fn = Op_BNE<kNext>; out.rs = rs; out.rt = rt; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x06: out.fn = Op_BLEZ<kNext>; out.rs = rs; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x07: out.fn = Op_BGTZ<kNext>; out.rs = rs; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x11:
				{
					static constexpr EeTapeFn fns[4] = {Op_BC1<false, false, kNext>, Op_BC1<true, false, kNext>,
						Op_BC1<false, true, kNext>, Op_BC1<true, true, kNext>};
					if (rs != 0x08 || rt > 0x03)
						break;
					out.fn = fns[rt];
					out.imm = rel_target;
					out_static_target = rel_target;
					return true;
				}
				case 0x14: out.fn = Op_BEQL<kNext>; out.rs = rs; out.rt = rt; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x15: out.fn = Op_BNEL<kNext>; out.rs = rs; out.rt = rt; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x16: out.fn = Op_BLEZL<kNext>; out.rs = rs; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x17: out.fn = Op_BGTZL<kNext>; out.rs = rs; out.imm = rel_target; out_static_target = rel_target; return true;
				default: break;
			}

			out.fn = Op_BranchGeneric;
			return false;
		}

		static __fi bool IsMtc0Config(u32 code)
		{
			return (code >> 26) == 0x10u && ((code >> 21) & 0x1Fu) == 0x04u && ((code >> 11) & 0x1Fu) == 16u;
		}

		static bool IsCountdown(const u32* words, u32 branch)
		{
			const u32 r = (words[branch] >> 21) & 0x1Fu;
			if ((words[branch] & 0xFC1F0000u) != 0x14000000u || r == 0)
				return false;
			const u32 step = 0x2400FFFFu | (r << 21) | (r << 16);
			u32 steps = 0;
			for (u32 w = 0; w <= branch + 1u; ++w)
			{
				if (words[w] == step)
					++steps;
				else if (words[w] != 0 && w != branch)
					return false;
			}
			return steps == 1;
		}

#if VU_NEON_INTERP
		// Whether another FMAC writes the flags of words[i] over before anything can read them or stop the tape.
		static bool Cop2FmacFlagsDead(const u32* words, u32 i, u32 body_end)
		{
			while (++i < body_end)
			{
				const u32 w = words[i];
				const u32 opcode = w >> 26;
				if ((w >> 25) == 0x25u)
				{
					if (Cop2FmacFor<true>(w))
						return true;
					// MAX, MINI, ITOF, FTOI, ABS, MOVE and MR32 leave the flags alone.
					const u32 funct = w & 0x3Fu;
					const u32 slot = Cop2Special2Slot(w);
					if (funct >= 0x3Cu ? ((slot < 0x10u || slot > 0x17u) && slot != 0x1Du && slot != 0x30u && slot != 0x31u) :
										 ((funct < 0x10u || funct > 0x17u) && funct != 0x2Bu && funct != 0x2Fu))
						return false;
					continue;
				}
				if ((opcode != 0 && (opcode < 0x09u || opcode > 0x0Fu) && opcode != 0x19u) || !IsSpinPureOp(w) ||
					(opcode == 0 && (w & 0x3Eu) == 0x08u))
					return false;
			}
			return false;
		}
#endif

		// The tape enters a block only where a path starts, and runs it only if the path ends in it or goes on.
		static u32 ChainPc(u32 pc, u8 flags, bool goes_on)
		{
			return (flags & BLOCK_FLAG_NO_CHAIN_IN) == 0 && ((flags & BLOCK_FLAG_ENDS_ISSUE_PATH) != 0 || goes_on) ? pc : ~0u;
		}

		// entry: the state of the issue path the block carries on, or null for a block that starts one.
		static bool BuildBlock(EEBlockHeader& hdr, u32 pc, const R5900::Issue::State* entry = nullptr)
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

			const u32 pool_offset = s_pool_cursor;
			u32* const dst_code = &g_ee_pool_code[pool_offset];
			EEInterpretFn* const dst_fn = &g_ee_pool_fn[pool_offset];
			EeTapeOp* const dst_tape = &g_ee_pool_tape[pool_offset];

			const u32* const host_words = reinterpret_cast<const u32*>(host_start);
			const u32 words_to_page_edge = (0x1000u - (pc & 0xFFFu)) >> 2;
			const u32 max_body = std::min(BLOCK_INSTRUCTION_CAPACITY, words_to_page_edge);

			if (CHECK_SKIPMPEGHACK && words_to_page_edge >= 3 &&
				IsSceMpegIsEndPattern(host_words[0], host_words[1], host_words[2])) [[unlikely]]
			{
				if (entry)
					return false;
				for (u32 i = 0; i < 3; ++i)
				{
					dst_code[i] = host_words[i];
					dst_fn[i] = R5900::GetInstruction(dst_code[i]).interpret;
					g_ee_pool_prefix[pool_offset + i] = 0;
				}
				dst_tape[0] = EeTapeOp{Op_SkipMpeg};
				s_pool_cursor = pool_offset + 3;

				u8 flags = BLOCK_FLAG_ENDS_ISSUE_PATH;
				if (std::find(s_chain_barriers.begin(), s_chain_barriers.end(), pc) != s_chain_barriers.end())
					flags |= BLOCK_FLAG_NO_CHAIN_IN;

				hdr.start_pc = pc;
				hdr.chain_pc = ChainPc(pc, flags, false);
				hdr.phys_page = phys_page;
				hdr.pool_offset = pool_offset;
				hdr.taken_total = 1;
				hdr.not_taken_total = 1;
				hdr.instruction_count = 3;
				hdr.flags = flags;
				hdr.spin_misses = 0;
				hdr.goes_on = 0;
				hdr.skip_mpeg = 1;
				hdr.taken_link = &hdr;
				hdr.fallthrough_link = &hdr;
				hdr.taken_pc = 0;
				hdr.fallthrough_pc = pc + 12u;
				if (phys_page != kRomPageSentinel)
				{
					hdr.page_gen = s_page_gen[phys_page];
					g_ee_code_page_bits[phys_page >> 6] |= (1ULL << (phys_page & 63));
				}
				else
				{
					hdr.page_gen = 0;
				}
				hdr.cache_gen = s_cache_gen;
#ifdef PCSX2_RECOMPILER_TESTS
				++s_block_builds;
#endif
				return true;
			}

			R5900::Issue::State sim;
			if (entry)
				sim = *entry;
			else
				R5900::Issue::Reset(sim);
			u32 total_cycles = 0;

			u32 count = 0;
			u32 instruction_pc = pc;
			bool last_is_branch = false;
			bool last_ends_path = false;
			bool last_is_mtc0_config = false;

			for (; count < max_body; instruction_pc += sizeof(u32))
			{
				const u32 code = host_words[count];
				const R5900::OPCODE& opcode = R5900::GetInstruction(code);
				dst_code[count] = code;
				dst_fn[count] = opcode.interpret;
				++count;

				total_cycles += R5900::Issue::Step(sim, instruction_pc, code);
				g_ee_pool_prefix[pool_offset + count - 1u] = static_cast<u16>(total_cycles);

				last_is_branch = sim.branch_pending;
				last_ends_path = R5900::Issue::EndsPath(code);
				last_is_mtc0_config = IsMtc0Config(code);

				if (last_is_branch || last_ends_path || last_is_mtc0_config)
					break;
			}

			const u32 body_end = last_is_branch ? (count - 1u) : count;
			u32 tape_len = 0;
			for (u32 i = 0; i < body_end;)
			{
				EeTapeOp op{};
				if (const u32 run = TryTransferRun(op, dst_code, i, body_end))
				{
					dst_tape[tape_len++] = op;
#ifdef PCSX2_RECOMPILER_TESTS
					++s_tape_specialized_ops;
					++s_tape_run_ops;
#endif
					i += run;
					continue;
				}
				if (i + 1u < body_end && TryFusePair(op, dst_code[i], dst_code[i + 1u], static_cast<u8>(i)))
				{
					dst_tape[tape_len++] = op;
#ifdef PCSX2_RECOMPILER_TESTS
					++s_tape_specialized_ops;
					++s_tape_fused_ops;
#endif
					i += 2u;
					continue;
				}
				const bool specialized = DecodeBodyOp(op, dst_code, i, body_end);
				if (op.fn == Op_NOP)
				{
#ifdef PCSX2_RECOMPILER_TESTS
					++s_tape_specialized_ops;
					++s_tape_fused_ops;
#endif
				}
				else
				{
					dst_tape[tape_len++] = op;
#if VU_NEON_INTERP
					if ((dst_code[i] & 0xFE00003Eu) == 0x4A00000Au) // VMADDz or VMADDw
					{
						if (tape_len >= 4 && (dst_code[i] & 1u))
							TryCop2Matrix<4>(dst_tape + tape_len - 4);
						else if (tape_len >= 3 && !(dst_code[i] & 1u))
							TryCop2Matrix<3>(dst_tape + tape_len - 3);
					}
#endif
#ifdef PCSX2_RECOMPILER_TESTS
					if (specialized)
						++s_tape_specialized_ops;
#else
					(void)specialized;
#endif
				}
				++i;
			}

			const bool hit_page_edge = (count == words_to_page_edge);
			u8 flags = 0;
			u16 taken_total = 0;
			u16 not_taken_total = 0;
			bool goes_on = false;
			u32 taken_pc = 0;
			u32 has_cached_delay = 0;

			if (last_is_branch)
			{
				flags |= BLOCK_FLAG_ENDS_WITH_BRANCH | BLOCK_FLAG_ENDS_ISSUE_PATH;
				const u32 branch_pc = pc + ((count - 1u) * sizeof(u32));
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
						has_cached_delay = 1u;

						const bool br_spec = DecodeBranchOp<Exit::OnTape>(
							dst_tape[tape_len++], dst_code[count - 1u], branch_pc,
							static_cast<u8>(count - 1u), taken_pc);
						EeTapeOp delay_op{};
						const bool ds_spec = DecodeBodyOp(delay_op, dst_code, count, count + 1u);
						if (delay_op.fn == Op_NOP)
						{
#ifdef PCSX2_RECOMPILER_TESTS
							++s_tape_specialized_ops;
							++s_tape_fused_ops;
#endif
						}
						else
						{
							dst_tape[tape_len++] = delay_op;
#ifdef PCSX2_RECOMPILER_TESTS
							if (ds_spec)
								++s_tape_specialized_ops;
#else
							(void)ds_spec;
#endif
						}
#ifdef PCSX2_RECOMPILER_TESTS
						if (br_spec)
							++s_tape_specialized_ops;
#else
						(void)br_spec;
#endif
						dst_tape[tape_len++] = EeTapeOp{Op_Term_BranchExit<Exit::Plain>};

						const u32 with_delay =
							total_cycles + R5900::Issue::Step(sim, delay_pc, delay_code);
						g_ee_pool_prefix[pool_offset + count] = static_cast<u16>(with_delay);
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

				if (has_cached_delay == 0)
					dst_tape[tape_len++] = EeTapeOp{Op_BranchUncached, 0, 0, 0, static_cast<u8>(count - 1u), 0};
			}
			else
			{
				not_taken_total = static_cast<u16>(total_cycles + R5900::Issue::EndCost(sim, R5900::Issue::Exit::None));
				if (last_ends_path || (hit_page_edge && !last_is_mtc0_config))
					flags |= BLOCK_FLAG_ENDS_ISSUE_PATH;
				// At the capacity the path goes on into the next block, which a path that ends here would not.
				goes_on = !last_ends_path && !hit_page_edge && !last_is_mtc0_config;
				if (goes_on)
					taken_total = static_cast<u16>(total_cycles);
				dst_tape[tape_len++] = EeTapeOp{goes_on ? Op_Term_EndContinue : Op_Term_EndNone};
			}

			const u32 pool_used = std::max(count + has_cached_delay, tape_len);
			s_pool_cursor = pool_offset + pool_used;
			const u32 fallthrough_pc = pc + ((count + has_cached_delay) << 2);
			if (has_cached_delay != 0 &&
				(phys_page == kRomPageSentinel || taken_pc == 0 || taken_pc == 0x81fc0u ||
				 (fallthrough_pc - taken_pc) <= 4u || (taken_pc & 3u) != 0))
				flags |= BLOCK_FLAG_MAY_WAITLOOP;

			if (std::find(s_chain_barriers.begin(), s_chain_barriers.end(), pc) != s_chain_barriers.end())
				flags |= BLOCK_FLAG_NO_CHAIN_IN;

			// intCheckWaitLoop owns MAY_WAITLOOP blocks, and a branch with its delay slot left out stops the tape.
			bool pure = phys_page != kRomPageSentinel &&
						(flags & (BLOCK_FLAG_ENDS_WITH_BRANCH | BLOCK_FLAG_HAS_CACHED_DELAY)) != BLOCK_FLAG_ENDS_WITH_BRANCH;
			for (u32 w = 0; pure && w < count + has_cached_delay; ++w)
				pure = IsSpinPureOp(dst_code[w]);
			const bool wait = (flags & BLOCK_FLAG_MAY_WAITLOOP) != 0;
			if (pure)
				flags |= BLOCK_FLAG_PURE;
			if (pure && !wait && has_cached_delay != 0 && taken_pc == pc && IsCountdown(dst_code, count - 1u))
				flags |= BLOCK_FLAG_COUNTDOWN;
			if (has_cached_delay != 0)
			{
				const bool spin = pure && !wait && taken_pc <= pc;
				dst_tape[tape_len - 1u].fn = spin ? Op_Term_BranchExit<Exit::Spin> :
											 wait ? Op_Term_BranchExit<Exit::WaitLoop> :
													Op_Term_BranchExit<Exit::Plain>;
				// With its delay slot elided the branch leaves the block itself. MissSpin needs a spin's exit on the tape.
				EeTapeOp& last = dst_tape[tape_len - 2u];
				if (!spin && last.meta == count - 1u)
				{
					(wait ? DecodeBranchOp<Exit::WaitLoop> : DecodeBranchOp<Exit::Plain>)(
						last, dst_code[count - 1u], fallthrough_pc - 8u, last.meta, taken_pc);
				}
				else if (!spin && last.meta == count && tape_len >= 3u)
				{
					[[maybe_unused]] const bool fused = FuseCallSlot(dst_tape[tape_len - 3u], last, wait);
#ifdef PCSX2_RECOMPILER_TESTS
					s_tape_fused_ops += fused;
#endif
				}
			}
			// An op whose next op makes a pair in kSuccPairs jumps to it. The next op is not paired again: the jump goes
			// to its plain handler, so only a slow path that goes on along the tape would use its pair.
			for (u32 i = 0; i + 1u < tape_len; ++i)
			{
				if (const EeTapeFn joined = JoinedFn(dst_tape[i].fn, dst_tape[i + 1u].fn))
				{
					dst_tape[i].fn = joined;
					++i;
				}
			}

			hdr.start_pc = pc;
			hdr.chain_pc = ChainPc(pc, flags, goes_on);
			hdr.phys_page = phys_page;
			hdr.pool_offset = pool_offset;
			hdr.taken_total = taken_total;
			hdr.not_taken_total = not_taken_total;
			hdr.instruction_count = static_cast<u8>(count);
			hdr.flags = flags;
			hdr.spin_misses = 0;
			hdr.goes_on = goes_on;
			// A link is never null: one not made yet leads back here, which is right for a block that loops on itself.
			hdr.taken_link = &hdr;
			hdr.fallthrough_link = &hdr;
			hdr.taken_pc = taken_pc;
			hdr.fallthrough_pc = fallthrough_pc;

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
#ifdef PCSX2_RECOMPILER_TESTS
			++s_block_builds;
#endif
			return true;
		}

		// A store to the block's page made it stale, but if its words are the ones it was built from it is still the
		// right block: take the page's generation and watch the page again. A branch whose delay slot was read but not
		// kept depended on a word the block lacks, so it is rebuilt.
		static bool RevalidateBlock(EEBlockHeader& hdr, u32 pc)
		{
			const u32 end_in_page = (pc & 0xFFFu) + (static_cast<u32>(hdr.instruction_count) << 2);
			if ((hdr.flags & (BLOCK_FLAG_ENDS_WITH_BRANCH | BLOCK_FLAG_HAS_CACHED_DELAY)) == BLOCK_FLAG_ENDS_WITH_BRANCH &&
				end_in_page < 0x1000u)
				return false;

			const auto vmv = vtlb_private::vtlbdata.vmap[pc >> vtlb_private::VTLB_PAGE_BITS];
			if (vmv.isHandler(pc))
				return false;
			const uptr host = vmv.assumePtr(pc);
			const uptr ram_offset = host - reinterpret_cast<uptr>(eeMem->Main);
			if (ram_offset >= kTrackedRamBytes || (ram_offset >> 12) != hdr.phys_page)
				return false;

			const u32 words = hdr.instruction_count + ((hdr.flags & BLOCK_FLAG_HAS_CACHED_DELAY) ? 1u : 0u);
			if (std::memcmp(reinterpret_cast<const void*>(host), &g_ee_pool_code[hdr.pool_offset], words * sizeof(u32)) != 0)
				return false;

			hdr.page_gen = s_page_gen[hdr.phys_page];
			g_ee_code_page_bits[hdr.phys_page >> 6] |= (1ULL << (hdr.phys_page & 63));
			return true;
		}

#ifdef PCSX2_RECOMPILER_TESTS
		static bool s_step_for_test = false;
#endif

		static bool IsCacheEnabled()
		{
#if defined(PCSX2_RECOMPILER_TESTS)
			if (s_step_for_test || ee_divtrace::g_enabled.load(std::memory_order_relaxed))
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

	namespace
	{
		static u16 HeaderId(const EEBlockHeader& hdr)
		{
			return static_cast<u16>(&hdr - s_ee_blocks.data());
		}

		// The issue state where the path through `last` leaves it: the path's blocks stepped from where it starts.
		static void PathStateAfter(const EEBlockHeader& last, R5900::Issue::State& state)
		{
			// A path stays in one page, so it has at most a page's words of capacity-long blocks.
			std::array<const EEBlockHeader*, 1024 / BLOCK_INSTRUCTION_CAPACITY + 1> blocks;
			u32 n = 0;
			for (const EEBlockHeader* b = &last;; b = &s_ee_blocks[s_path_prev[HeaderId(*b)]])
			{
				blocks[n++] = b;
				if (s_path_prev[HeaderId(*b)] == 0)
					break;
			}
			R5900::Issue::Reset(state);
			while (n != 0)
			{
				const EEBlockHeader* const b = blocks[--n];
				for (u32 w = 0; w < b->instruction_count; ++w)
					R5900::Issue::Step(state, b->start_pc + (w << 2), g_ee_pool_code[b->pool_offset + w]);
			}
		}

		// The block that carries on `prev`'s path at pc: the one built for it, or a new one. Null when there is none,
		// after the issue state is put where the path is, so the step loop carries the path on.
		static EEBlockHeader* ContinuePath(EEBlockHeader& prev, u32 pc)
		{
			EEBlockHeader* const link = prev.fallthrough_link;
			if (pc == prev.fallthrough_pc && link != &prev && s_path_prev[HeaderId(*link)] == HeaderId(prev) &&
				link->cache_gen == s_cache_gen &&
				(link->phys_page == kRomPageSentinel || link->page_gen == s_page_gen[link->phys_page] ||
					RevalidateBlock(*link, pc)))
				return link;

			R5900::Issue::State entry;
			PathStateAfter(prev, entry);
			if (pc == prev.fallthrough_pc && s_pool_cursor + kMaxBlockPoolSlots <= POOL_CAPACITY &&
				s_header_cursor != BLOCK_CACHE_SIZE &&
				std::find(s_chain_barriers.begin(), s_chain_barriers.end(), pc) == s_chain_barriers.end())
			{
				EEBlockHeader* const hdr = &s_ee_blocks[s_header_cursor];
				*hdr = {.start_pc = pc};
				s_path_prev[s_header_cursor++] = HeaderId(prev);
				if (BuildBlock(*hdr, pc, &entry) && ((hdr->flags & BLOCK_FLAG_ENDS_ISSUE_PATH) != 0 || hdr->goes_on))
				{
					prev.fallthrough_link = hdr;
					return hdr;
				}
				hdr->cache_gen = 0;
			}
			IntSetIssueState(entry);
			return nullptr;
		}
	}

	bool PathEntryState(const EEBlockHeader& block, R5900::Issue::State& state)
	{
		const u16 prev = s_path_prev[HeaderId(block)];
		if (prev == 0)
			return false;
		PathStateAfter(s_ee_blocks[prev], state);
		return true;
	}

	void SettlePathGoesOn()
	{
		if (EEBlockHeader* const prev = std::exchange(s_goes_on, nullptr)) [[unlikely]]
		{
			R5900::Issue::State state;
			PathStateAfter(*prev, state);
			IntSetIssueState(state);
		}
	}

	EEBlockHeader* LookupOrBuildEEBlock(u32 pc)
	{
		if (!IsCacheEnabled())
		{
			SettlePathGoesOn();
			return nullptr;
		}

		if (EEBlockHeader* const prev = s_goes_on) [[unlikely]]
		{
			s_goes_on = nullptr;
			if (EEBlockHeader* const next = ContinuePath(*prev, pc))
				return next;
		}

		if (CHECK_SKIPMPEGHACK != s_last_skip_mpeg) [[unlikely]]
			ResetEEBlockCache();

		EEBlockHeader* hdr = FindBlock(pc);
		if (hdr && hdr->cache_gen == s_cache_gen &&
			(hdr->phys_page == kRomPageSentinel || hdr->page_gen == s_page_gen[hdr->phys_page] || RevalidateBlock(*hdr, pc))) [[likely]]
		{
			return hdr;
		}

		if (s_pool_cursor + kMaxBlockPoolSlots > POOL_CAPACITY || s_header_cursor == BLOCK_CACHE_SIZE) [[unlikely]]
		{
			ResetEEBlockCache();
			hdr = nullptr;
		}
		if (!hdr)
		{
			u32& first = s_block_index[GetCacheIndex(pc)];
			hdr = &s_ee_blocks[s_header_cursor];
			*hdr = {.start_pc = pc, .hash_next = first};
			s_path_prev[s_header_cursor] = 0;
			first = s_header_cursor++;
		}

#ifdef PCSX2_RECOMPILER_TESTS
		const u64 classifies = R5900::Issue::ClassifyCountForTest();
#endif
		if (!BuildBlock(*hdr, pc))
			return nullptr;
#ifdef PCSX2_RECOMPILER_TESTS
		s_build_classifies += R5900::Issue::ClassifyCountForTest() - classifies;
		s_built_words += hdr->instruction_count + ((hdr->flags & BLOCK_FLAG_HAS_CACHED_DELAY) ? 1u : 0u);
#endif

		return hdr;
	}

	u32 ExecuteEEBlockTape(
		EEBlockHeader& block, u32* cpu_block_cycles, u32 eighths, u32* last_branch_to, bool chain
#ifdef PCSX2_RECOMPILER_TESTS
		, u32 park_pc, u32 chain_budget
#endif
	)
	{
		EeExecCtx ctx{};
		ctx.eeMemBase = reinterpret_cast<uptr>(eeMem);
		ctx.codePageBits = g_ee_code_page_bits;
		ctx.cpuBlockCycles = cpu_block_cycles;
		ctx.pageGen = s_page_gen.data();
		ctx.lastBranchToPtr = last_branch_to;
		// Built blocks have generation 1 or more and unbuilt ones never chain, so 0 turns chaining off.
		ctx.cacheGen = chain ? s_cache_gen : 0u;
		ctx.eighths = eighths;
		ctx.lastBranchTo = *last_branch_to;
		// An address error in a taken branch's delay slot leaves cpuRegs.branch set. Only the slow exit clears it.
		if (cpuRegs.branch == 0
#ifdef PCSX2_RECOMPILER_TESTS
			&& R5900::Issue::g_testExtraPer1024 == 0
#endif
		)
		{
			ctx.scaledRate = EECycleRate::GetEffective();
			ctx.exitEighths = ctx.scaledRate == 0 ? eighths : 0u;
		}
		ctx.waitLoopEnabled = (Cpu == &intCpu && EmuConfig.Speedhacks.WaitLoop) ? 1u : 0u;
#ifdef PCSX2_RECOMPILER_TESTS
		ctx.parkPc = park_pc;
		ctx.chainBudget = chain_budget;
		ctx.chainedBlocks = 0;
#endif

		const EeTapeOp* op = &g_ee_pool_tape[block.pool_offset];
		GPR_reg* const gpr = cpuRegs.GPR.r;
		const vtlb_private::VTLBVirtual* const vmap = vtlb_private::vtlbdata.vmap;
#if EE_TAPE_DIRECT_THREADED
		op->fn(op, gpr, vmap, &ctx, &block, 0, *cpu_block_cycles, cpuRegs.cycle);
#else
		EEBlockHeader* blk = &block;
		u64 br = 0;
		u32 rem = *cpu_block_cycles;
		u64 cycle = cpuRegs.cycle;
		while (op)
			op = op->fn(op, gpr, vmap, &ctx, blk, br, rem, cycle);
#endif
		*last_branch_to = ctx.lastBranchTo;
#ifdef PCSX2_RECOMPILER_TESTS
		return 1u + ctx.chainedBlocks;
#else
		return 1u;
#endif
	}

	void ResetEEBlockCache()
	{
		SettlePathGoesOn();
		s_last_skip_mpeg = CHECK_SKIPMPEGHACK;
		if (++s_cache_gen == 0)
		{
			std::memset(s_ee_blocks.data(), 0, sizeof(s_ee_blocks));
			s_cache_gen = 1;
		}
		s_pool_cursor = 0;
		s_header_cursor = 1;
		s_block_index.fill(0);
		std::memset(g_ee_code_page_bits, 0, sizeof(g_ee_code_page_bits));
		g_active_block_invalidated = true;
#ifdef PCSX2_RECOMPILER_TESTS
		s_tape_specialized_ops = 0;
		s_tape_chain_count = 0;
		s_tape_fused_ops = 0;
		s_tape_mmi_ops = 0;
		s_tape_cop2_ops = 0;
		s_tape_cop2_transfer_ops = 0;
		s_tape_run_ops = 0;
		s_tape_fpu_ops = 0;
#endif
	}

	void SetChainBarrierPcs(const std::array<u32, 4>& pcs)
	{
		for (const u32 pc : s_chain_barriers)
		{
			if (EEBlockHeader* const hdr = FindBlock(pc))
			{
				hdr->flags &= ~BLOCK_FLAG_NO_CHAIN_IN;
				hdr->chain_pc = ChainPc(pc, hdr->flags, hdr->goes_on);
			}
		}
		s_chain_barriers = pcs;
		for (const u32 pc : pcs)
		{
			if (EEBlockHeader* const hdr = FindBlock(pc))
			{
				hdr->flags |= BLOCK_FLAG_NO_CHAIN_IN;
				hdr->chain_pc = ChainPc(pc, hdr->flags, hdr->goes_on);
			}
		}
		// FindBlock does not see the blocks that carry a path on.
		for (u32 id = 1; id < s_header_cursor; ++id)
		{
			EEBlockHeader& hdr = s_ee_blocks[id];
			if (s_path_prev[id] != 0 && std::find(pcs.begin(), pcs.end(), hdr.start_pc) != pcs.end())
				hdr.cache_gen = 0;
		}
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

		// A block that carries a path on is reached from where the path starts, earlier in the same page.
		const u64 lookbehind = BLOCK_INSTRUCTION_CAPACITY * sizeof(u32);
		const u64 candidate_start = std::min((clear_start > lookbehind) ? (clear_start - lookbehind) : 0, clear_start & ~0xFFFull);
		for (u64 candidate_pc = candidate_start & ~static_cast<u64>(3);
			 candidate_pc < clear_end; candidate_pc += sizeof(u32))
		{
			EEBlockHeader* const found = FindBlock(static_cast<u32>(candidate_pc));
			if (!found || found->cache_gen != s_cache_gen)
				continue;

			EEBlockHeader& hdr = *found;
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
			for (EEBlockHeader* b = &hdr; b->goes_on;)
			{
				EEBlockHeader* const next = b->fallthrough_link;
				if (next == b || s_path_prev[HeaderId(*next)] != HeaderId(*b))
					break;
				const u64 next_end = static_cast<u64>(next->start_pc) +
									 ((next->instruction_count + ((next->flags & BLOCK_FLAG_HAS_CACHED_DELAY) ? 1u : 0u)) * sizeof(u32));
				if (clear_start < next_end && next->start_pc < clear_end)
				{
					next->cache_gen = 0;
					if (next->phys_page == g_active_block_phys_page && g_active_block_phys_page != kNoActiveBlock)
						g_active_block_invalidated = true;
				}
				b = next;
			}
		}
	}

#ifdef PCSX2_RECOMPILER_TESTS
	void SetStepForTest(bool step)
	{
		s_step_for_test = step;
	}

	bool IsCacheEnabledForTest()
	{
		return IsCacheEnabled();
	}

	u64 GetTapeSpecializedOpCountForTest()
	{
		return s_tape_specialized_ops;
	}

	u64 GetTapeChainCountForTest()
	{
		return s_tape_chain_count;
	}

	u64 GetTapeFusedOpCountForTest()
	{
		return s_tape_fused_ops;
	}

	u64 GetTapeMmiOpCountForTest()
	{
		return s_tape_mmi_ops;
	}

	u64 GetTapeCop2MacroOpCountForTest()
	{
		return s_tape_cop2_ops;
	}

	u64 GetTapeCop2TransferOpCountForTest()
	{
		return s_tape_cop2_transfer_ops;
	}

	u64 GetTapeRunOpCountForTest()
	{
		return s_tape_run_ops;
	}

	u64 GetTapeFpuOpCountForTest()
	{
		return s_tape_fpu_ops;
	}

	u64 GetBlockBuildCountForTest()
	{
		return s_block_builds;
	}

	u64 GetBuiltWordCountForTest()
	{
		return s_built_words;
	}

	u64 GetBuildClassifyCountForTest()
	{
		return s_build_classifies;
	}

	u64 GetSpinSkipCountForTest()
	{
		return s_spin_skips;
	}
#endif
}
