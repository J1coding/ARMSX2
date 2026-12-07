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
#include "ee_divtrace.h"
#include "vtlb.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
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

		static std::array<EEBlockHeader, BLOCK_CACHE_SIZE> s_ee_blocks{};
		static std::array<u32, kTrackedPageCount> s_page_gen{};
		static u32 s_cache_gen = 1;
		static std::array<u32, 4> s_chain_barriers{~0u, ~0u, ~0u, ~0u};
		static u32 s_pool_cursor = 0;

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
		EE_TAPE_MUSTTAIL return nextOp->fn(nextOp, gpr, vmap, ctx); \
	} while (0)
#define EE_TAIL(...) \
	do \
	{ \
		EE_TAPE_MUSTTAIL return (__VA_ARGS__)(op, gpr, vmap, ctx); \
	} while (0)
#define EE_CHAIN_TO(next_blk) \
	do \
	{ \
		EEBlockHeader* const _next = (next_blk); \
		ctx->curBlock = _next; \
		g_active_block_phys_page = _next->phys_page; \
		g_active_block_invalidated = false; \
		g_deferred.block = _next; \
		g_deferred.count = 0; \
		g_deferred.delay_ran = false; \
		EE_TAPE_NOTE_CHAIN(); \
		const EeTapeOp* const _nextOp = &g_ee_pool_tape[_next->pool_offset]; \
		EE_TAPE_MUSTTAIL return _nextOp->fn(_nextOp, gpr, vmap, ctx); \
	} while (0)
#define EE_STOP() return
#else
#define EE_RET_TYPE const EeTapeOp*
#define EE_TAPE_COLD __noinline
#define EE_NEXT() return op + 1
#define EE_TAIL(...) return (__VA_ARGS__)(op, gpr, vmap, ctx)
#define EE_CHAIN_TO(next_blk) \
	do \
	{ \
		EEBlockHeader* const _next = (next_blk); \
		ctx->curBlock = _next; \
		g_active_block_phys_page = _next->phys_page; \
		g_active_block_invalidated = false; \
		g_deferred.block = _next; \
		g_deferred.count = 0; \
		g_deferred.delay_ran = false; \
		EE_TAPE_NOTE_CHAIN(); \
		return &g_ee_pool_tape[_next->pool_offset]; \
	} while (0)
#define EE_STOP() return nullptr
#endif

#define EE_CHAIN_TAKEN(blk, tar) \
	do \
	{ \
		if ((blk)->taken_pc == (tar) && IsChainable((blk)->taken_link, (tar), ctx)) [[likely]] \
			EE_CHAIN_TO((blk)->taken_link); \
		EEBlockHeader* const _cand = &ctx->blockTable[GetCacheIndex(tar)]; \
		if (IsChainable(_cand, (tar), ctx)) [[likely]] \
		{ \
			(blk)->taken_link = _cand; \
			(blk)->taken_pc = (tar); \
			EE_CHAIN_TO(_cand); \
		} \
		cpuRegs.pc = (tar); \
		g_deferred.block = nullptr; \
		EE_STOP(); \
	} while (0)

		static __fi u32 GetCacheIndex(u32 pc)
		{
			return ((pc >> 2) ^ (pc >> 18)) & (BLOCK_CACHE_SIZE - 1);
		}

		static __fi bool IsChainable(const EEBlockHeader* next, u32 expected_pc, const EeExecCtx* ctx)
		{
			if (!next)
				return false;
			if (next->start_pc != expected_pc)
				return false;
			if (next->cache_gen != ctx->cacheGen)
				return false;
			if (next->phys_page != kRomPageSentinel && next->page_gen != ctx->pageGen[next->phys_page])
				return false;
			if ((next->flags & (BLOCK_FLAG_ENDS_ISSUE_PATH | BLOCK_FLAG_NO_CHAIN_IN)) != BLOCK_FLAG_ENDS_ISSUE_PATH)
				return false;
#ifdef PCSX2_RECOMPILER_TESTS
			if (expected_pc == ctx->parkPc || ctx->chainedBlocks >= ctx->chainBudget)
				return false;
#endif
			return true;
		}

		static __fi void SyncFaultState(const EeExecCtx* ctx, const EeTapeOp* op)
		{
			const EEBlockHeader* const blk = ctx->curBlock;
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
			}
			*ctx->lastBranchToPtr = ctx->lastBranchTo;
		}

		// Cold slowpaths (all EE_TAPE_CC + noinline so hot handlers stay frameless).
		template <bool IsStore>
		EE_TAPE_COLD static EE_RET_TYPE Slow_AddrErr(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			SyncFaultState(ctx, op);
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			Console.Error("Address Error, addr=0x%x [%s]", addr, IsStore ? "store" : "load");
			Cpu->CancelInstruction();
			EE_STOP();
		}

		template <bool IsStore>
		EE_TAPE_COLD static EE_RET_TYPE Slow_Lwc1Swc1Unaligned(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			Console.Error(IsStore ? "FPU (SWC1 Opcode): Invalid Unaligned Memory Address" :
									"FPU (LWC1 Opcode): Invalid Unaligned Memory Address");
			EE_NEXT();
		}

		template <typename T, bool Signed, bool WriteDest, bool TimerSync>
		EE_TAPE_COLD static EE_RET_TYPE Slow_Read(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			SyncFaultState(ctx, op);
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
			if (op->meta < ctx->curBlock->instruction_count)
			{
				if (!g_deferred.block) [[unlikely]]
					EE_STOP();
				if (ConsumeActiveBlockInvalidated()) [[unlikely]]
				{
					IntMaterializeIssue();
					EE_STOP();
				}
			}
			EE_NEXT();
		}

		template <bool WriteDest>
		EE_TAPE_COLD static EE_RET_TYPE Slow_LQ(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			SyncFaultState(ctx, op);
			const u32 addr = (gpr[op->rs].UL[0] + op->imm) & ~0xFu;
			const r128 val = vtlb_memRead128(addr);
			if constexpr (WriteDest)
				r128_store(&gpr[op->rd].UQ, val);
			if (op->meta < ctx->curBlock->instruction_count)
			{
				if (!g_deferred.block) [[unlikely]]
					EE_STOP();
				if (ConsumeActiveBlockInvalidated()) [[unlikely]]
				{
					IntMaterializeIssue();
					EE_STOP();
				}
			}
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_LWC1(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			SyncFaultState(ctx, op);
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			fpuRegs.fpr[op->rd].SetWord(vtlb_memRead<u32>(addr));
			if (op->meta < ctx->curBlock->instruction_count)
			{
				if (!g_deferred.block) [[unlikely]]
					EE_STOP();
				if (ConsumeActiveBlockInvalidated()) [[unlikely]]
				{
					IntMaterializeIssue();
					EE_STOP();
				}
			}
			EE_NEXT();
		}

		template <typename T>
		EE_TAPE_COLD static EE_RET_TYPE Slow_Write(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			SyncFaultState(ctx, op);
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if constexpr (sizeof(T) == 1)
				vtlb_memWrite<u8>(addr, gpr[op->rt].UC[0]);
			else if constexpr (sizeof(T) == 2)
				vtlb_memWrite<u16>(addr, gpr[op->rt].US[0]);
			else if constexpr (sizeof(T) == 4)
				vtlb_memWrite<u32>(addr, gpr[op->rt].UL[0]);
			else
				vtlb_memWrite<u64>(addr, gpr[op->rt].UD[0]);
			if (op->meta < ctx->curBlock->instruction_count)
			{
				if (!g_deferred.block) [[unlikely]]
					EE_STOP();
				if (ConsumeActiveBlockInvalidated()) [[unlikely]]
				{
					IntMaterializeIssue();
					EE_STOP();
				}
			}
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_SQ(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			SyncFaultState(ctx, op);
			const u32 addr = (gpr[op->rs].UL[0] + op->imm) & ~0xFu;
			vtlb_memWrite128(addr, r128_load(&gpr[op->rt].UQ));
			if (op->meta < ctx->curBlock->instruction_count)
			{
				if (!g_deferred.block) [[unlikely]]
					EE_STOP();
				if (ConsumeActiveBlockInvalidated()) [[unlikely]]
				{
					IntMaterializeIssue();
					EE_STOP();
				}
			}
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_SWC1(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			SyncFaultState(ctx, op);
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			vtlb_memWrite<u32>(addr, fpuRegs.fpr[op->rt].Word());
			if (op->meta < ctx->curBlock->instruction_count)
			{
				if (!g_deferred.block) [[unlikely]]
					EE_STOP();
				if (ConsumeActiveBlockInvalidated()) [[unlikely]]
				{
					IntMaterializeIssue();
					EE_STOP();
				}
			}
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_SmcWrite(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			const uptr p = vmap[addr >> 12].assumePtr(addr);
			const u32 page = static_cast<u32>((p - ctx->eeMemBase) >> 12);
			OnCodePageWritten(page);
			if (op->meta < ctx->curBlock->instruction_count && ConsumeActiveBlockInvalidated()) [[unlikely]]
			{
				SyncFaultState(ctx, op);
				IntMaterializeIssue();
				EE_STOP();
			}
			EE_NEXT();
		}

		// Steps a pair's two instructions, or a run's op->rd, through the pool.
		template <bool Run = false>
		EE_TAPE_COLD static EE_RET_TYPE Slow_PairFallback(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const EEBlockHeader* const blk = ctx->curBlock;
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

				if (!g_deferred.block) [[unlikely]]
					EE_STOP();
				if (ConsumeActiveBlockInvalidated()) [[unlikely]]
				{
					IntMaterializeIssue();
					EE_STOP();
				}
				if (cpuRegs.pc != next_pc) [[unlikely]]
				{
					IntMaterializeIssue();
					EE_STOP();
				}
			}
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_BeqBneNotTaken(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			SyncFaultState(ctx, op);
			intEventTest();
			if (!g_deferred.block) [[unlikely]]
				EE_STOP();
			if (ConsumeActiveBlockInvalidated()) [[unlikely]]
			{
				IntMaterializeIssue();
				EE_STOP();
			}
			ctx->branchTaken = 0;
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_LikelyNotTakenEvent(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			cpuRegs.pc = ctx->curBlock->fallthrough_pc;
			g_deferred.block = nullptr;
			*ctx->lastBranchToPtr = ctx->lastBranchTo;
			intEventTest();
			EE_STOP();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_TakenBranchExit(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const EEBlockHeader* const blk = ctx->curBlock;
			const u32 tar = ctx->branchTarget;
			if (g_deferred.block) [[likely]]
			{
				*ctx->cpuBlockCycles += static_cast<u32>(blk->taken_total) * ctx->eighths;
				g_deferred.block = nullptr;
			}
			else
			{
				IntIssueEndPathForTarget(tar);
			}
			cpuRegs.pc = blk->fallthrough_pc;
			*ctx->lastBranchToPtr = ctx->lastBranchTo;
			IntFinishTakenBranch(tar);
			ctx->lastBranchTo = tar;
			EE_STOP();
		}

		EE_TAPE_COLD static EE_RET_TYPE Slow_TakenEventExit(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			cpuRegs.pc = ctx->branchTarget;
			g_deferred.block = nullptr;
			*ctx->lastBranchToPtr = ctx->lastBranchTo;
			intEventTest();
			EE_STOP();
		}

		template <bool TestEvents = true>
		static EE_RET_TYPE Op_LikelyNotTaken(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			EEBlockHeader* const blk = ctx->curBlock;
			*ctx->cpuBlockCycles += static_cast<u32>(blk->not_taken_total) * ctx->eighths;
			if (TestEvents && static_cast<s64>(cpuRegs.cycle - cpuRegs.nextEventCycle) >= 0) [[unlikely]]
				EE_TAIL(Slow_LikelyNotTakenEvent);
			const u32 ft_pc = blk->fallthrough_pc;
			if (IsChainable(blk->fallthrough_link, ft_pc, ctx)) [[likely]]
				EE_CHAIN_TO(blk->fallthrough_link);
			EEBlockHeader* const cand = &ctx->blockTable[GetCacheIndex(ft_pc)];
			if (IsChainable(cand, ft_pc, ctx)) [[likely]]
			{
				blk->fallthrough_link = cand;
				EE_CHAIN_TO(cand);
			}
			cpuRegs.pc = ft_pc;
			g_deferred.block = nullptr;
			EE_STOP();
		}

		// Hot ALU / immediate handlers.
		static EE_RET_TYPE Op_NOP(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			EE_NEXT();
		}

		static EE_RET_TYPE Op_ADDIU(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].UL[0] + op->imm);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DADDIU(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] + static_cast<u64>(static_cast<s64>(static_cast<s32>(op->imm)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_ANDI(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] & static_cast<u64>(op->imm);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_ORI(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] | static_cast<u64>(op->imm);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_XORI(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] ^ static_cast<u64>(op->imm);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_LUI(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(op->imm);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SLTI(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = (gpr[op->rs].SD[0] < static_cast<s64>(static_cast<s32>(op->imm))) ? 1u : 0u;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SLTIU(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] =
				(gpr[op->rs].UD[0] < static_cast<u64>(static_cast<s64>(static_cast<s32>(op->imm)))) ? 1u : 0u;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_ADDU(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].UL[0] + gpr[op->rt].UL[0]);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SUBU(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].UL[0] - gpr[op->rt].UL[0]);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DADDU(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] + gpr[op->rt].UD[0];
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DSUBU(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] - gpr[op->rt].UD[0];
			EE_NEXT();
		}

		static EE_RET_TYPE Op_AND(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] & gpr[op->rt].UD[0];
			EE_NEXT();
		}

		static EE_RET_TYPE Op_OR(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] | gpr[op->rt].UD[0];
			EE_NEXT();
		}

		static EE_RET_TYPE Op_XOR(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] ^ gpr[op->rt].UD[0];
			EE_NEXT();
		}

		static EE_RET_TYPE Op_NOR(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = ~(gpr[op->rs].UD[0] | gpr[op->rt].UD[0]);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SLT(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = (gpr[op->rs].SD[0] < gpr[op->rt].SD[0]) ? 1u : 0u;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SLTU(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = (gpr[op->rs].UD[0] < gpr[op->rt].UD[0]) ? 1u : 0u;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_MOVZ(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rt].UD[0] == 0)
				gpr[op->rd].UD[0] = gpr[op->rs].UD[0];
			EE_NEXT();
		}

		static EE_RET_TYPE Op_MOVN(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rt].UD[0] != 0)
				gpr[op->rd].UD[0] = gpr[op->rs].UD[0];
			EE_NEXT();
		}

		// Hot COP0 / COP1 register transfers.
		static EE_RET_TYPE Op_MTC1(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			fpuRegs.fpr[op->rd].SetWord(gpr[op->rt].UL[0]);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_MFC1(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(fpuRegs.fpr[op->rs].Word());
			EE_NEXT();
		}

		/*	COP1 .S ops: fd in rd, fs in rs, ft in rt. The adder and multiplier
			run EeFpuModel::Chop under a chop FPCR; anything it declines goes to
			the interpreter's own op, which runs the full model. */
		static constexpr u32 kFcrOU = 0x00008000u | 0x00004000u;
		static constexpr u32 kFcrC = 0x00800000u;

		EE_TAPE_COLD static EE_RET_TYPE Slow_Cop1(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const u32 slot = ctx->curBlock->pool_offset + op->meta;
			cpuRegs.code = g_ee_pool_code[slot];
			g_ee_pool_fn[slot]();
			EE_NEXT();
		}

		template <bool IsSub, bool ToAcc>
		static EE_RET_TYPE Op_AddSubS(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const u32 fs = fpuRegs.fpr[op->rs].Word();
			const u32 ft = fpuRegs.fpr[op->rt].Word();
			if (!EeFpuModel::IsHostChopZero() || !EeFpuModel::Chop::AddSubOperand(fs) ||
				!EeFpuModel::Chop::AddSubOperand(ft)) [[unlikely]]
				EE_TAIL(Slow_Cop1);
			const u32 r = EeFpuModel::Chop::AddSub(fs, ft, IsSub);
			if constexpr (ToAcc)
				fpuRegs.ACC.SetWord(r);
			else
				fpuRegs.fpr[op->rd].SetWord(r);
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT();
		}

		template <bool ToAcc>
		static EE_RET_TYPE Op_MulS(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			u32 r;
			if (!EeFpuModel::IsHostChopZero() ||
				!EeFpuModel::Chop::Mul(fpuRegs.fpr[op->rs].Word(), fpuRegs.fpr[op->rt].Word(), r)) [[unlikely]]
				EE_TAIL(Slow_Cop1);
			if constexpr (ToAcc)
				fpuRegs.ACC.SetWord(r);
			else
				fpuRegs.fpr[op->rd].SetWord(r);
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT();
		}

		template <bool IsSub, bool ToAcc>
		static EE_RET_TYPE Op_MaddSubS(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			u32 r;
			if (!EeFpuModel::IsHostChopZero() ||
				!EeFpuModel::Chop::MulAdd(fpuRegs.ACC.Word(), fpuRegs.fpr[op->rs].Word(),
					fpuRegs.fpr[op->rt].Word(), IsSub, r)) [[unlikely]]
				EE_TAIL(Slow_Cop1);
			if constexpr (ToAcc)
				fpuRegs.ACC.SetWord(r);
			else
				fpuRegs.fpr[op->rd].SetWord(r);
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_ABS_S(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			fpuRegs.fpr[op->rd].SetWord(fpuRegs.fpr[op->rs].Word() & 0x7FFFFFFFu);
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_NEG_S(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			fpuRegs.fpr[op->rd].SetWord(fpuRegs.fpr[op->rs].Word() ^ 0x80000000u);
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_MOV_S(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			fpuRegs.fpr[op->rd].SetWord(fpuRegs.fpr[op->rs].Word());
			EE_NEXT();
		}

		template <bool IsMax>
		static EE_RET_TYPE Op_MaxMinS(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const s32 a = static_cast<s32>(fpuRegs.fpr[op->rs].Word());
			const s32 b = static_cast<s32>(fpuRegs.fpr[op->rt].Word());
			// fp_max/fp_min: two negatives order backwards as integers.
			const bool pick_max = IsMax != (a < 0 && b < 0);
			fpuRegs.fpr[op->rd].SetWord(static_cast<u32>(pick_max ? std::max(a, b) : std::min(a, b)));
			fpuRegs.fprc[31] &= ~kFcrOU;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_CVT_W_S(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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

		static EE_RET_TYPE Op_CVT_S_W(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const s32 w = static_cast<s32>(fpuRegs.fpr[op->rs].Word());
			fpuRegs.fpr[op->rd].SetWord(std::bit_cast<u32>(static_cast<float>(w)));
			EE_NEXT();
		}

		// C_cond_S on eeToDouble's values: a zero exponent field is zero, and the
		// rest order as sign-magnitude integers.
		static __fi s32 Cop1CompareKey(u32 w)
		{
			const s32 mag = static_cast<s32>(w & 0x7FFFFFFFu);
			return (w & 0x7F800000u) == 0 ? 0 : (w & 0x80000000u) ? -mag : mag;
		}

		template <u32 Cond> // 0 F, 1 EQ, 2 LT, 3 LE
		static EE_RET_TYPE Op_CmpS(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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

		static EE_RET_TYPE Op_MFC0_Status(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(cpuRegs.CP0.r[12] & 0xF0C79C1Fu);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_MFC0_Simple(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(cpuRegs.CP0.r[op->rs]);
			EE_NEXT();
		}

		// Hot shift handlers (const shifts hold value reg in op->rs, amount in op->rt).
		static EE_RET_TYPE Op_SLL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].UL[0] << op->rt);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SRL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].UL[0] >> op->rt);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SRA(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rs].SL[0] >> op->rt);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DSLL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] << op->rt;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DSRL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rs].UD[0] >> op->rt;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DSRA(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = gpr[op->rs].SD[0] >> op->rt;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SLLV(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rt].UL[0] << (gpr[op->rs].UL[0] & 0x1Fu));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SRLV(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rt].UL[0] >> (gpr[op->rs].UL[0] & 0x1Fu));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SRAV(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s32>(gpr[op->rt].SL[0] >> (gpr[op->rs].UL[0] & 0x1Fu));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DSLLV(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rt].UD[0] << (gpr[op->rs].UL[0] & 0x3Fu);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DSRLV(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].UD[0] = gpr[op->rt].UD[0] >> (gpr[op->rs].UL[0] & 0x3Fu);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_DSRAV(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = gpr[op->rt].SD[0] >> (gpr[op->rs].UL[0] & 0x3Fu);
			EE_NEXT();
		}

		// Hot load / store handlers (inline VTLB direct-RAM fastpath).
		template <typename T, bool Signed, u32 AlignMask, bool WriteDest, bool TimerSync>
		static EE_RET_TYPE Op_Load(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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
			EE_NEXT();
		}

		template <bool WriteDest>
		static EE_RET_TYPE Op_LQ(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const u32 addr = (gpr[op->rs].UL[0] + op->imm) & ~0xFu;
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_LQ<WriteDest>);
			if constexpr (WriteDest)
				r128_store(&gpr[op->rd].UQ, r128_load(reinterpret_cast<const void*>(p)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_LWC1(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if (addr & 3u) [[unlikely]]
				EE_TAIL(Slow_Lwc1Swc1Unaligned<false>);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_LWC1);
			fpuRegs.fpr[op->rd].SetWord(*reinterpret_cast<const u32*>(p));
			EE_NEXT();
		}

		template <typename T, u32 AlignMask>
		static EE_RET_TYPE Op_Store(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SQ(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SWC1(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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
			EE_NEXT();
		}

		// Fused contiguous load/store pair handlers (1 VTLB lookup, pre-store SMC guard).
		static EE_RET_TYPE Op_SQ2(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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
			EE_NEXT();
		}

		static EE_RET_TYPE Op_LQ2(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const u32 addr = (gpr[op->rs].UL[0] + op->imm) & ~0xFu;
			if ((addr & 0xFFFu) > 0xFE0u) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			r128_store(&gpr[op->rd].UQ, r128_load(reinterpret_cast<const void*>(p)));
			r128_store(&gpr[op->rt].UQ, r128_load(reinterpret_cast<const void*>(p + 16)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SD2(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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
			EE_NEXT();
		}

		static EE_RET_TYPE Op_LD2(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if ((addr & 7u) != 0 || (addr & 0xFFFu) > 0xFF0u) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			gpr[op->rd].UD[0] = *reinterpret_cast<const u64*>(p);
			gpr[op->rt].UD[0] = *reinterpret_cast<const u64*>(p + 8);
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SWC1_2(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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
			EE_NEXT();
		}

		static EE_RET_TYPE Op_LWC1_2(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			if ((addr & 3u) != 0 || (addr & 0xFFFu) > 0xFF8u) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			const uptr p = vmap[addr >> 12].raw() + addr;
			if (static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Slow_PairFallback);
			fpuRegs.fpr[op->rd].SetWord(*reinterpret_cast<const u32*>(p));
			fpuRegs.fpr[op->rt].SetWord(*reinterpret_cast<const u32*>(p + 4));
			EE_NEXT();
		}

		// A run of one load or store op on one base with consecutive offsets: one lookup
		// and one code page check for the whole run, each register read from its code word.
		template <u32 Size, bool Store>
		static EE_RET_TYPE Op_TransferRun(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			u32 addr = gpr[op->rs].UL[0] + op->imm;
			if constexpr (Size == 16)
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
			const u32* const code = &g_ee_pool_code[ctx->curBlock->pool_offset + op->meta];
			const u32 n = op->rd;
			for (u32 i = 0; i < n; ++i)
			{
				GPR_reg& r = gpr[(code[i] >> 16) & 0x1Fu];
				const uptr m = p + i * Size;
				if constexpr (Size == 16 && Store)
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
#define EE_MMI_BIN(Name, LoadFn, Field, StoreFn, Expr) \
		static EE_RET_TYPE Op_##Name( \
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx) \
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

		static EE_RET_TYPE Op_PABSW(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_s32(gpr[op->rd].SL, vqabsq_s32(vld1q_s32(gpr[op->rt].SL)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PABSH(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_s16(gpr[op->rd].SS, vqabsq_s16(vld1q_s16(gpr[op->rt].SS)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PREVH(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_u16(gpr[op->rd].US, vrev64q_u16(vld1q_u16(gpr[op->rt].US)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PCPYH(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			static constexpr u8 kIdx[16] = {0, 1, 0, 1, 0, 1, 0, 1, 8, 9, 8, 9, 8, 9, 8, 9};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PEXCH(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			static constexpr u8 kIdx[16] = {0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PEXEH(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			static constexpr u8 kIdx[16] = {4, 5, 2, 3, 0, 1, 6, 7, 12, 13, 10, 11, 8, 9, 14, 15};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PEXCW(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			static constexpr u8 kIdx[16] = {0, 1, 2, 3, 8, 9, 10, 11, 4, 5, 6, 7, 12, 13, 14, 15};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PEXEW(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			static constexpr u8 kIdx[16] = {8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3, 12, 13, 14, 15};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PROT3W(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			static constexpr u8 kIdx[16] = {4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2, 3, 12, 13, 14, 15};
			vst1q_u8(gpr[op->rd].UC, vqtbl1q_u8(vld1q_u8(gpr[op->rt].UC), vld1q_u8(kIdx)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PEXT5(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const uint32x4_t v = vld1q_u32(gpr[op->rt].UL);
			const uint32x4_t r = vshlq_n_u32(vandq_u32(v, vdupq_n_u32(0x0000001Fu)), 3);
			const uint32x4_t g = vshlq_n_u32(vandq_u32(v, vdupq_n_u32(0x000003E0u)), 6);
			const uint32x4_t b = vshlq_n_u32(vandq_u32(v, vdupq_n_u32(0x00007C00u)), 9);
			const uint32x4_t a = vshlq_n_u32(vandq_u32(v, vdupq_n_u32(0x00008000u)), 16);
			vst1q_u32(gpr[op->rd].UL, vorrq_u32(vorrq_u32(r, g), vorrq_u32(b, a)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PPAC5(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const uint32x4_t v = vld1q_u32(gpr[op->rt].UL);
			const uint32x4_t r = vandq_u32(vshrq_n_u32(v, 3), vdupq_n_u32(0x0000001Fu));
			const uint32x4_t g = vandq_u32(vshrq_n_u32(v, 6), vdupq_n_u32(0x000003E0u));
			const uint32x4_t b = vandq_u32(vshrq_n_u32(v, 9), vdupq_n_u32(0x00007C00u));
			const uint32x4_t a = vandq_u32(vshrq_n_u32(v, 16), vdupq_n_u32(0x00008000u));
			vst1q_u32(gpr[op->rd].UL, vorrq_u32(vorrq_u32(r, g), vorrq_u32(b, a)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSLLH(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_u16(gpr[op->rd].US, vshlq_u16(vld1q_u16(gpr[op->rs].US), vdupq_n_s16(static_cast<s16>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRLH(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_u16(gpr[op->rd].US, vshlq_u16(vld1q_u16(gpr[op->rs].US), vdupq_n_s16(-static_cast<s16>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRAH(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_s16(gpr[op->rd].SS, vshlq_s16(vld1q_s16(gpr[op->rs].SS), vdupq_n_s16(-static_cast<s16>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSLLW(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_u32(gpr[op->rd].UL, vshlq_u32(vld1q_u32(gpr[op->rs].UL), vdupq_n_s32(static_cast<s32>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRLW(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_u32(gpr[op->rd].UL, vshlq_u32(vld1q_u32(gpr[op->rs].UL), vdupq_n_s32(-static_cast<s32>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRAW(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_s32(gpr[op->rd].SL, vshlq_s32(vld1q_s32(gpr[op->rs].SL), vdupq_n_s32(-static_cast<s32>(op->rt))));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSLLVW(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s64>(static_cast<s32>(gpr[op->rt].UL[0] << (gpr[op->rs].UL[0] & 0x1Fu)));
			gpr[op->rd].SD[1] = static_cast<s64>(static_cast<s32>(gpr[op->rt].UL[2] << (gpr[op->rs].UL[2] & 0x1Fu)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRLVW(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s64>(static_cast<s32>(gpr[op->rt].UL[0] >> (gpr[op->rs].UL[0] & 0x1Fu)));
			gpr[op->rd].SD[1] = static_cast<s64>(static_cast<s32>(gpr[op->rt].UL[2] >> (gpr[op->rs].UL[2] & 0x1Fu)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PSRAVW(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[op->rd].SD[0] = static_cast<s64>(gpr[op->rt].SL[0] >> (gpr[op->rs].UL[0] & 0x1Fu));
			gpr[op->rd].SD[1] = static_cast<s64>(gpr[op->rt].SL[2] >> (gpr[op->rs].UL[2] & 0x1Fu));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PMFHI(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_u64(gpr[op->rd].UD, vld1q_u64(cpuRegs.HI.UD));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PMFLO(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_u64(gpr[op->rd].UD, vld1q_u64(cpuRegs.LO.UD));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PMTHI(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_u64(cpuRegs.HI.UD, vld1q_u64(gpr[op->rs].UD));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_PMTLO(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			vst1q_u64(cpuRegs.LO.UD, vld1q_u64(gpr[op->rs].UD));
			EE_NEXT();
		}

		template <bool WriteRd>
		static EE_RET_TYPE Op_PMULTH(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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
		static EE_RET_TYPE Op_PMADDH_Sub(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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
		static EE_RET_TYPE Op_PHMADH_Sub(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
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

		// Hot branch / jump handlers (used when BLOCK_FLAG_HAS_CACHED_DELAY is set).
		static EE_RET_TYPE Op_BEQ(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] == gpr[op->rt].SD[0])
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
				EE_NEXT();
			}
			if (static_cast<s64>(cpuRegs.cycle - cpuRegs.nextEventCycle) >= 0) [[unlikely]]
				EE_TAIL(Slow_BeqBneNotTaken);
			ctx->branchTaken = 0;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_BNE(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] != gpr[op->rt].SD[0])
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
				EE_NEXT();
			}
			if (static_cast<s64>(cpuRegs.cycle - cpuRegs.nextEventCycle) >= 0) [[unlikely]]
				EE_TAIL(Slow_BeqBneNotTaken);
			ctx->branchTaken = 0;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_BLEZ(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] <= 0)
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
			}
			else
			{
				ctx->branchTaken = 0;
			}
			EE_NEXT();
		}

		static EE_RET_TYPE Op_BGTZ(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] > 0)
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
			}
			else
			{
				ctx->branchTaken = 0;
			}
			EE_NEXT();
		}

		static EE_RET_TYPE Op_BLTZ(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] < 0)
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
			}
			else
			{
				ctx->branchTaken = 0;
			}
			EE_NEXT();
		}

		static EE_RET_TYPE Op_BGEZ(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] >= 0)
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
			}
			else
			{
				ctx->branchTaken = 0;
			}
			EE_NEXT();
		}

		static EE_RET_TYPE Op_BLTZAL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[31].UD[0] = static_cast<u64>(static_cast<u32>(ctx->curBlock->start_pc + ((op->meta + 2u) << 2)));
			if (gpr[op->rs].SD[0] < 0)
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
			}
			else
			{
				ctx->branchTaken = 0;
			}
			EE_NEXT();
		}

		static EE_RET_TYPE Op_BGEZAL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[31].UD[0] = static_cast<u64>(static_cast<u32>(ctx->curBlock->start_pc + ((op->meta + 2u) << 2)));
			if (gpr[op->rs].SD[0] >= 0)
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
			}
			else
			{
				ctx->branchTaken = 0;
			}
			EE_NEXT();
		}

		static EE_RET_TYPE Op_BEQL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] == gpr[op->rt].SD[0])
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
				EE_NEXT();
			}
			EE_TAIL(Op_LikelyNotTaken<>);
		}

		static EE_RET_TYPE Op_BNEL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] != gpr[op->rt].SD[0])
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
				EE_NEXT();
			}
			EE_TAIL(Op_LikelyNotTaken<>);
		}

		static EE_RET_TYPE Op_BLEZL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] <= 0)
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
				EE_NEXT();
			}
			EE_TAIL(Op_LikelyNotTaken<>);
		}

		static EE_RET_TYPE Op_BGTZL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] > 0)
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
				EE_NEXT();
			}
			EE_TAIL(Op_LikelyNotTaken<>);
		}

		static EE_RET_TYPE Op_BLTZL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] < 0)
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
				EE_NEXT();
			}
			EE_TAIL(Op_LikelyNotTaken<>);
		}

		static EE_RET_TYPE Op_BGEZL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (gpr[op->rs].SD[0] >= 0)
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
				EE_NEXT();
			}
			EE_TAIL(Op_LikelyNotTaken<>);
		}

		// BC1F, BC1T, BC1FL and BC1TL. Unlike BEQ, BNE and the likely branches above, they test for events only when taken.
		template <bool IfSet, bool Likely>
		static EE_RET_TYPE Op_BC1(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (((fpuRegs.fprc[31] & kFcrC) != 0) == IfSet)
			{
				cpuRegs.branch = 1;
				ctx->branchTaken = 1;
				ctx->branchTarget = op->imm;
				EE_NEXT();
			}
			if constexpr (Likely)
				EE_TAIL(Op_LikelyNotTaken<false>);
			ctx->branchTaken = 0;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_J(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			cpuRegs.branch = 1;
			ctx->branchTaken = 1;
			ctx->branchTarget = op->imm;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_JAL(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			gpr[31].UD[0] = static_cast<u64>(static_cast<u32>(ctx->curBlock->start_pc + ((op->meta + 2u) << 2)));
			cpuRegs.branch = 1;
			ctx->branchTaken = 1;
			ctx->branchTarget = op->imm;
			EE_NEXT();
		}

		static EE_RET_TYPE Op_JR(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			cpuRegs.branch = 1;
			ctx->branchTaken = 1;
			ctx->branchTarget = gpr[op->rs].UL[0];
			EE_NEXT();
		}

		template <bool WriteLink>
		static EE_RET_TYPE Op_JALR(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const u32 tar = gpr[op->rs].UL[0];
			if constexpr (WriteLink)
				gpr[op->rd].UD[0] =
					static_cast<u64>(static_cast<u32>(ctx->curBlock->start_pc + ((op->meta + 2u) << 2)));
			cpuRegs.branch = 1;
			ctx->branchTaken = 1;
			ctx->branchTarget = tar;
			EE_NEXT();
		}

		// Cold fallbacks and hot chaining block terminators.
		EE_TAPE_COLD static EE_RET_TYPE Op_Generic(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const EEBlockHeader* const blk = ctx->curBlock;
			const u32 idx = op->meta;
			const u32 next_pc = blk->start_pc + ((idx + 1u) << 2);
			cpuRegs.pc = next_pc;
			cpuRegs.code = g_ee_pool_code[blk->pool_offset + idx];
			const bool is_delay = (idx == blk->instruction_count);
			if (!is_delay)
			{
				g_deferred.count = idx + 1u;
				g_deferred.delay_ran = false;
			}
			else
			{
				g_deferred.count = blk->instruction_count;
				g_deferred.delay_ran = true;
			}

			g_ee_pool_fn[blk->pool_offset + idx]();

			if (!is_delay)
			{
				if (!g_deferred.block) [[unlikely]]
					EE_STOP();
				if (ConsumeActiveBlockInvalidated()) [[unlikely]]
				{
					IntMaterializeIssue();
					EE_STOP();
				}
				if (cpuRegs.pc != next_pc) [[unlikely]]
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
						*ctx->cpuBlockCycles += static_cast<u32>(blk->end_none_total) * ctx->eighths;
						g_deferred.block = nullptr;
					}
					EE_STOP();
				}
			}
			EE_NEXT();
		}

		// With VU0 idle, COP2_SPECIAL's _vu0FinishMicro returns at once, so the
		// op is its table entry alone. rs picks SPECIAL2 over SPECIAL1, rd the slot.
		static EE_RET_TYPE Op_Cop2Macro(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (VU0.VI[REG_VPU_STAT].UL & 1) [[unlikely]]
				EE_TAIL(Op_Generic);
			cpuRegs.code = op->imm;
			(op->rs ? Int_COP2SPECIAL2PrintTable : Int_COP2SPECIAL1PrintTable)[op->rd]();
			EE_NEXT();
		}

		// The COP2 transfers below: with VU0 idle, vu0Sync returns at once, so each is its move alone. A read
		// with the harness's read hook set goes to the interpreter, which calls it.
		static __fi bool Cop2ReadNeedsInterpreter()
		{
#ifdef PCSX2_RECOMPILER_TESTS
			if (g_cop2ReadHook) [[unlikely]]
				return true;
#endif
			return (VU0.VI[REG_VPU_STAT].UL & 1) != 0;
		}

		static EE_RET_TYPE Op_QMFC2(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (Cop2ReadNeedsInterpreter()) [[unlikely]]
				EE_TAIL(Op_Generic);
			if (op->rt)
				r128_store(&gpr[op->rt].UQ, r128_load(&VU0.VF[op->rd].UQ));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_CFC2(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (Cop2ReadNeedsInterpreter()) [[unlikely]]
				EE_TAIL(Op_Generic);
			if (op->rt)
			{
				if (op->rd == REG_R)
					gpr[op->rt].UL[0] = VU0.VI[REG_R].UL & 0x7FFFFFu;
				else
					gpr[op->rt].SD[0] = static_cast<s32>(VU0.VI[op->rd].UL);
			}
			EE_NEXT();
		}

		static EE_RET_TYPE Op_QMTC2(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (VU0.VI[REG_VPU_STAT].UL & 1) [[unlikely]]
				EE_TAIL(Op_Generic);
			if (op->rd)
				r128_store(&VU0.VF[op->rd].UQ, r128_load(&gpr[op->rt].UQ));
			EE_NEXT();
		}

		// VI0 to VI15 only: the control registers have side effects.
		static EE_RET_TYPE Op_CTC2Vi(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			if (VU0.VI[REG_VPU_STAT].UL & 1) [[unlikely]]
				EE_TAIL(Op_Generic);
			if (op->rd)
				VU0.VI[op->rd].US[0] = gpr[op->rt].US[0];
			EE_NEXT();
		}

		// Like the interpreter, LQC2 and SQC2 keep the address's low four bits.
		static EE_RET_TYPE Op_LQC2(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			const uptr p = vmap[addr >> 12].raw() + addr;
			if ((VU0.VI[REG_VPU_STAT].UL & 1) || static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Op_Generic);
			if (op->rt)
				r128_store(&VU0.VF[op->rt].UQ, r128_load(reinterpret_cast<const void*>(p)));
			EE_NEXT();
		}

		static EE_RET_TYPE Op_SQC2(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const u32 addr = gpr[op->rs].UL[0] + op->imm;
			const uptr p = vmap[addr >> 12].raw() + addr;
			if ((VU0.VI[REG_VPU_STAT].UL & 1) || static_cast<sptr>(p) < 0) [[unlikely]]
				EE_TAIL(Op_Generic);
			r128_store_unaligned(reinterpret_cast<void*>(p), r128_load(&VU0.VF[op->rt].UQ));
			const uptr off = p - ctx->eeMemBase;
			if (off < kTrackedRamBytes) [[likely]]
			{
				const u32 page = static_cast<u32>(off >> 12);
				if ((ctx->codePageBits[page >> 6] & (1ULL << (page & 63))) != 0) [[unlikely]]
					EE_TAIL(Slow_SmcWrite);
			}
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Op_BranchGeneric(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			SyncFaultState(ctx, op);
			*ctx->lastBranchToPtr = ctx->lastBranchTo;
			g_branch_handled = false;
			g_ee_pool_fn[ctx->curBlock->pool_offset + op->meta]();
			ctx->lastBranchTo = *ctx->lastBranchToPtr;
			if (g_branch_handled || !g_deferred.block)
				EE_STOP();
			ctx->branchTaken = 0;
			EE_NEXT();
		}

		EE_TAPE_COLD static EE_RET_TYPE Op_BranchUncached(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			SyncFaultState(ctx, op);
			*ctx->lastBranchToPtr = ctx->lastBranchTo;
			g_branch_handled = false;
			g_ee_pool_fn[ctx->curBlock->pool_offset + op->meta]();
			ctx->lastBranchTo = *ctx->lastBranchToPtr;
			if (g_branch_handled || !g_deferred.block)
				EE_STOP();
			IntMaterializeIssue();
			EE_STOP();
		}

		static EE_RET_TYPE Op_Term_EndNone(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			EEBlockHeader* const blk = ctx->curBlock;
			*ctx->cpuBlockCycles += static_cast<u32>(blk->end_none_total) * ctx->eighths;
			const u32 ft_pc = blk->fallthrough_pc;
			if (IsChainable(blk->fallthrough_link, ft_pc, ctx)) [[likely]]
				EE_CHAIN_TO(blk->fallthrough_link);
			EEBlockHeader* const cand = &ctx->blockTable[GetCacheIndex(ft_pc)];
			if (IsChainable(cand, ft_pc, ctx)) [[likely]]
			{
				blk->fallthrough_link = cand;
				EE_CHAIN_TO(cand);
			}
			cpuRegs.pc = ft_pc;
			g_deferred.block = nullptr;
			EE_STOP();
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

		// Jumps and branches that link or jump to a register leave no lap the tape chains around, so they are not pure.
		static bool IsSpinPureOp(u32 code, u32& writes)
		{
			const u32 rt = (code >> 16) & 0x1Fu;
			const u32 rd = (code >> 11) & 0x1Fu;
			switch (code >> 26)
			{
				case 0x00:
					switch (code & 0x3Fu)
					{
						case 0x00: case 0x02: case 0x03: case 0x04: case 0x06: case 0x07: case 0x0A: case 0x0B:
						case 0x14: case 0x16: case 0x17: case 0x21: case 0x23: case 0x24: case 0x25: case 0x26:
						case 0x27: case 0x2A: case 0x2B: case 0x2D: case 0x2F: case 0x38: case 0x3A: case 0x3B:
						case 0x3C: case 0x3E: case 0x3F:
							writes |= 1u << rd;
							return true;
						default:
							return false;
					}
				case 0x01:
					return rt <= 0x03u;
				case 0x02: case 0x04: case 0x05: case 0x06: case 0x07: case 0x14: case 0x15: case 0x16: case 0x17:
					return true;
				case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: case 0x0F: case 0x19:
					writes |= 1u << rt;
					return true;
				default:
					if (!IsSpinLoad(code))
						return false;
					writes |= 1u << rt;
					return true;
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
			const EeExecCtx* ctx, u32& load_bases)
		{
			const u32 code = g_ee_pool_code[b->pool_offset + w];
			if (IsSpinLoad(code))
			{
				load_bases |= 1u << ((code >> 21) & 0x1Fu);
				return SpinLoad(code, gpr, vmap, ctx);
			}
			cpuRegs.code = code;
			g_ee_pool_fn[b->pool_offset + w]();
			return true;
		}

		static EEBlockHeader* SpinNextBlock(EEBlockHeader* link, u32 pc, const EeExecCtx* ctx)
		{
			if (IsChainable(link, pc, ctx))
				return link;
			EEBlockHeader* const cand = &ctx->blockTable[GetCacheIndex(pc)];
			return IsChainable(cand, pc, ctx) ? cand : nullptr;
		}

		constexpr u32 kSpinMaxBlocks = 4;
		constexpr u8 kSpinMissLimit = 4;

		template <bool kSpin>
		static EE_RET_TYPE Op_Term_BranchExit(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx);

		// After kSpinMissLimit failed checks in a row the block gets the plain exit back until it is rebuilt.
		static void MissSpin(EEBlockHeader* blk)
		{
			if (++blk->spin_misses < kSpinMissLimit)
				return;
			EeTapeOp* op = &g_ee_pool_tape[blk->pool_offset];
			while (op->fn != Op_Term_BranchExit<true>)
				++op;
			op->fn = Op_Term_BranchExit<false>;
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
			u32 writes = 0;
			u32 load_bases = 0;
			bool closed = false;
			u32 pc = tar;
			EEBlockHeader* link = blk->taken_link;
			for (u32 n = 0; n < kSpinMaxBlocks && !closed; ++n)
			{
				EEBlockHeader* const b = SpinNextBlock(link, pc, ctx);
				if (!b || (b->flags & BLOCK_FLAG_PURE) == 0)
					break;
				writes |= b->gpr_writes;
				const bool ends_branch = (b->flags & BLOCK_FLAG_ENDS_WITH_BRANCH) != 0;
				const u32 body = b->instruction_count - (ends_branch ? 1u : 0u);
				bool ran = true;
				for (u32 w = 0; ran && w < body; ++w)
					ran = SpinRunWord(b, w, gpr, vmap, ctx, load_bases);
				if (!ran)
					break;
				bool taken = false;
				if (ends_branch)
				{
					taken = SpinBranchTaken(g_ee_pool_code[b->pool_offset + body], gpr);
					const bool likely = (b->flags & BLOCK_FLAG_IS_LIKELY_BRANCH) != 0;
					if ((taken || !likely) && !SpinRunWord(b, b->instruction_count, gpr, vmap, ctx, load_bases))
						break;
				}
				if (taken)
				{
					const u32 bc = lap_rem + static_cast<u32>(b->taken_total) * ctx->eighths;
					lap_cycles += std::max(1u, bc >> 3);
					lap_rem = bc & 7u;
					pc = b->taken_pc;
					link = b->taken_link;
				}
				else
				{
					lap_rem += static_cast<u32>(ends_branch ? b->not_taken_total : b->end_none_total) * ctx->eighths;
					pc = b->fallthrough_pc;
					link = b->fallthrough_link;
				}
				closed = (pc == tar);
			}
			const bool fixed = closed && lap_cycles != 0 && lap_rem == rem && (load_bases & writes) == 0 &&
							   std::memcmp(start, gpr, sizeof(start)) == 0;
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

		EE_TAPE_COLD static EE_RET_TYPE Slow_SpinBackEdge(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			EEBlockHeader* const blk = ctx->curBlock;
			const u32 tar = ctx->branchTarget;
			SkipSpinLaps(ctx, blk, gpr, vmap, tar);
			EE_CHAIN_TAKEN(blk, tar);
		}

		// A pure block whose taken target is at or before its start gets the instance that offers each back edge to
		// SkipSpinLaps.
		template <bool kSpin>
		static EE_RET_TYPE Op_Term_BranchExit(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			EEBlockHeader* const blk = ctx->curBlock;
			if (ctx->branchTaken)
			{
				if (cpuRegs.branch == 0) [[unlikely]]
					EE_STOP();
				const u32 tar = ctx->branchTarget;
				if (!g_deferred.block || !ctx->fastCycleScale) [[unlikely]]
					EE_TAIL(Slow_TakenBranchExit);
				if ((blk->flags & BLOCK_FLAG_MAY_WAITLOOP) != 0 && ctx->waitLoopEnabled &&
					tar == ctx->lastBranchTo) [[unlikely]]
					EE_TAIL(Slow_TakenBranchExit);

				ctx->lastBranchTo = tar;
				cpuRegs.branch = 0;
				const u32 bc = *ctx->cpuBlockCycles + static_cast<u32>(blk->taken_total) * ctx->eighths;
				const u32 sc = bc >> 3;
				cpuRegs.cycle += (sc < 1u) ? 1u : sc;
				*ctx->cpuBlockCycles = bc & 7u;

				if (static_cast<s64>(cpuRegs.cycle - cpuRegs.nextEventCycle) >= 0) [[unlikely]]
					EE_TAIL(Slow_TakenEventExit);

				if constexpr (kSpin)
					EE_TAIL(Slow_SpinBackEdge);

				EE_CHAIN_TAKEN(blk, tar);
			}

			if (!g_deferred.block) [[unlikely]]
				EE_STOP();
			*ctx->cpuBlockCycles += static_cast<u32>(blk->not_taken_total) * ctx->eighths;
			const u32 ft_pc = blk->fallthrough_pc;
			if (IsChainable(blk->fallthrough_link, ft_pc, ctx)) [[likely]]
				EE_CHAIN_TO(blk->fallthrough_link);
			EEBlockHeader* const cand = &ctx->blockTable[GetCacheIndex(ft_pc)];
			if (IsChainable(cand, ft_pc, ctx)) [[likely]]
			{
				blk->fallthrough_link = cand;
				EE_CHAIN_TO(cand);
			}
			cpuRegs.pc = ft_pc;
			g_deferred.block = nullptr;
			EE_STOP();
		}

		// Pre-decode one non-branch body or cached delay-slot instruction.
		static bool DecodeBodyOp(EeTapeOp& out, u32 code, u8 meta)
		{
			out = {};
			out.meta = meta;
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
						case 0x00: out.fn = rd ? Op_SLL : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x02: out.fn = rd ? Op_SRL : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x03: out.fn = rd ? Op_SRA : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x04: out.fn = rd ? Op_SLLV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x06: out.fn = rd ? Op_SRLV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x07: out.fn = rd ? Op_SRAV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x0A: out.fn = rd ? Op_MOVZ : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x0B: out.fn = rd ? Op_MOVN : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x0F: out.fn = Op_NOP; return true; // SYNC
						case 0x14: out.fn = rd ? Op_DSLLV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x16: out.fn = rd ? Op_DSRLV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x17: out.fn = rd ? Op_DSRAV : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x21: out.fn = rd ? Op_ADDU : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x23: out.fn = rd ? Op_SUBU : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x24: out.fn = rd ? Op_AND : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x25: out.fn = rd ? Op_OR : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x26: out.fn = rd ? Op_XOR : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x27: out.fn = rd ? Op_NOR : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x2A: out.fn = rd ? Op_SLT : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x2B: out.fn = rd ? Op_SLTU : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x2D: out.fn = rd ? Op_DADDU : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x2F: out.fn = rd ? Op_DSUBU : Op_NOP; out.rd = rd; out.rs = rs; out.rt = rt; return true;
						case 0x38: out.fn = rd ? Op_DSLL : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x3A: out.fn = rd ? Op_DSRL : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x3B: out.fn = rd ? Op_DSRA : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa; return true;
						case 0x3C: out.fn = rd ? Op_DSLL : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa + 32; return true;
						case 0x3E: out.fn = rd ? Op_DSRL : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa + 32; return true;
						case 0x3F: out.fn = rd ? Op_DSRA : Op_NOP; out.rd = rd; out.rs = rt; out.rt = sa + 32; return true;
						default: break;
					}
					break;
				}
				case 0x09: out.fn = rt ? Op_ADDIU : Op_NOP; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x0A: out.fn = rt ? Op_SLTI : Op_NOP; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x0B: out.fn = rt ? Op_SLTIU : Op_NOP; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x0C: out.fn = rt ? Op_ANDI : Op_NOP; out.rd = rt; out.rs = rs; out.imm = code & 0xFFFFu; return true;
				case 0x0D: out.fn = rt ? Op_ORI : Op_NOP; out.rd = rt; out.rs = rs; out.imm = code & 0xFFFFu; return true;
				case 0x0E: out.fn = rt ? Op_XORI : Op_NOP; out.rd = rt; out.rs = rs; out.imm = code & 0xFFFFu; return true;
				case 0x0F: out.fn = rt ? Op_LUI : Op_NOP; out.rd = rt; out.imm = code << 16; return true;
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
						out.fn = rt ? Op_MFC1 : Op_NOP;
						out.rd = rt;
						out.rs = rd;
						return true;
					}
					if (rs == 4)
					{
						out.fn = Op_MTC1;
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
							case 0x06: fn = Op_MOV_S; break;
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
						fn = Op_CVT_S_W;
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
							out.fn = Op_QMFC2;
						else if (rs == 0x02u)
							out.fn = Op_CFC2;
						else if (rs == 0x05u)
							out.fn = Op_QMTC2;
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
					const bool special2 = funct >= 0x3Cu;
					out.fn = Op_Cop2Macro;
					out.rs = special2;
					out.rd = static_cast<u8>(special2 ? ((code & 3u) | ((code >> 4) & 0x7Cu)) : funct);
					out.imm = code;
#ifdef PCSX2_RECOMPILER_TESTS
					++s_tape_cop2_ops;
#endif
					return true;
				}
				case 0x19: out.fn = rt ? Op_DADDIU : Op_NOP; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
#if defined(__aarch64__) || defined(_M_ARM64)
				case 0x1C: // MMI
				{
					const u32 funct = code & 0x3Fu;
					EeTapeFn fn = nullptr;
					u8 m_rd = rd;
					u8 m_rs = rs;
					u8 m_rt = rt;
					bool elide_zero = true;
					switch (funct)
					{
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
						default: break;
					}
					if (fn)
					{
						out.fn = (elide_zero && rd == 0) ? Op_NOP : fn;
						out.rd = m_rd;
						out.rs = m_rs;
						out.rt = m_rt;
#ifdef PCSX2_RECOMPILER_TESTS
						++s_tape_mmi_ops;
#endif
						return true;
					}
					break;
				}
#endif
				case 0x1E: out.fn = rt ? Op_LQ<true> : Op_LQ<false>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x1F: out.fn = Op_SQ; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				case 0x20: out.fn = rt ? Op_Load<u8, true, 0, true, true> : Op_Load<u8, true, 0, false, true>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x21: out.fn = rt ? Op_Load<u16, true, 1, true, true> : Op_Load<u16, true, 1, false, true>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x23: out.fn = rt ? Op_Load<u32, true, 3, true, true> : Op_Load<u32, true, 3, false, true>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x24: out.fn = rt ? Op_Load<u8, false, 0, true, true> : Op_Load<u8, false, 0, false, true>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x25: out.fn = rt ? Op_Load<u16, false, 1, true, true> : Op_Load<u16, false, 1, false, true>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x27: out.fn = rt ? Op_Load<u32, false, 3, true, false> : Op_Load<u32, false, 3, false, false>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x28: out.fn = Op_Store<u8, 0>; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				case 0x29: out.fn = Op_Store<u16, 1>; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				case 0x2B: out.fn = Op_Store<u32, 3>; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				case 0x31: out.fn = Op_LWC1; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x33: out.fn = Op_NOP; return true; // PREF
				case 0x36:
				case 0x3E:
					out.fn = opcode == 0x36 ? Op_LQC2 : Op_SQC2;
					out.rt = rt;
					out.rs = rs;
					out.imm = sext16;
#ifdef PCSX2_RECOMPILER_TESTS
					++s_tape_cop2_transfer_ops;
#endif
					return true;
				case 0x37: out.fn = rt ? Op_Load<u64, false, 7, true, false> : Op_Load<u64, false, 7, false, false>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x39: out.fn = Op_SWC1; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				case 0x3F: out.fn = Op_Store<u64, 7>; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				default: break;
			}

			out.fn = Op_Generic;
			return false;
		}

		// LW/SW runs of two or more, LD/SD/LQ/SQ runs of three or more (pairs cover two).
		// A load into the base ends the run; a load into $zero is left out of it.
		static u32 TryTransferRun(EeTapeOp& out, const u32* code, u32 i, u32 end)
		{
			const u32 first = code[i];
			EeTapeFn fn;
			u32 size;
			bool load;
			switch (first >> 26)
			{
				case 0x23u: fn = Op_TransferRun<4, false>; size = 4; load = true; break;
				case 0x2Bu: fn = Op_TransferRun<4, true>; size = 4; load = false; break;
				case 0x37u: fn = Op_TransferRun<8, false>; size = 8; load = true; break;
				case 0x3Fu: fn = Op_TransferRun<8, true>; size = 8; load = false; break;
				case 0x1Eu: fn = Op_TransferRun<16, false>; size = 16; load = true; break;
				case 0x1Fu: fn = Op_TransferRun<16, true>; size = 16; load = false; break;
				default: return 0;
			}
			const u32 base = (first >> 21) & 0x1Fu;
			const s32 imm = static_cast<s16>(first);
			u32 len = 0;
			while (i + len < end && len < 0xFFu)
			{
				const u32 w = code[i + len];
				const u32 rt = (w >> 16) & 0x1Fu;
				if ((w >> 21) != (first >> 21) || static_cast<s16>(w) != imm + static_cast<s32>(len * size) || (load && rt == 0))
					break;
				++len;
				if (load && rt == base)
					break;
			}
			if (len < (size == 4 ? 2u : 3u))
				return 0;
			out = EeTapeOp{fn, static_cast<u8>(len), static_cast<u8>(base), 0, static_cast<u8>(i), static_cast<u32>(imm)};
			return len;
		}

		static bool TryFusePair(EeTapeOp& out, u32 code1, u32 code2, u8 meta)
		{
			const u32 op1 = code1 >> 26;
			const u32 op2 = code2 >> 26;
			const u8 rs1 = static_cast<u8>((code1 >> 21) & 0x1Fu);
			const u8 rs2 = static_cast<u8>((code2 >> 21) & 0x1Fu);
			const u8 rt1 = static_cast<u8>((code1 >> 16) & 0x1Fu);
			const u8 rt2 = static_cast<u8>((code2 >> 16) & 0x1Fu);

			// LUI rt, hi + ORI/ADDIU rt, rt, lo -> single Op_LUI with combined imm32.
			if (op1 == 0x0Fu && rt1 != 0 && rs2 == rt1 && rt2 == rt1)
			{
				if (op2 == 0x0Du)
				{
					out = EeTapeOp{Op_LUI, rt1, 0, 0, meta, (code1 << 16) | (code2 & 0xFFFFu)};
					return true;
				}
				if (op2 == 0x09u)
				{
					const u32 imm32 = (code1 << 16) + static_cast<u32>(static_cast<s32>(static_cast<s16>(code2)));
					out = EeTapeOp{Op_LUI, rt1, 0, 0, meta, imm32};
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
						out = EeTapeOp{Op_SQ2, rt2, rs1, rt1, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				case 0x1Eu: // LQ + LQ (+16)
					if (imm2 == imm1 + 16 && rt1 != 0 && rt2 != 0 && rt1 != rs1)
					{
						out = EeTapeOp{Op_LQ2, rt1, rs1, rt2, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				case 0x3Fu: // SD + SD (+8)
					if (imm2 == imm1 + 8)
					{
						out = EeTapeOp{Op_SD2, rt2, rs1, rt1, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				case 0x37u: // LD + LD (+8)
					if (imm2 == imm1 + 8 && rt1 != 0 && rt2 != 0 && rt1 != rs1)
					{
						out = EeTapeOp{Op_LD2, rt1, rs1, rt2, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				case 0x39u: // SWC1 + SWC1 (+4)
					if (imm2 == imm1 + 4)
					{
						out = EeTapeOp{Op_SWC1_2, rt2, rs1, rt1, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				case 0x31u: // LWC1 + LWC1 (+4)
					if (imm2 == imm1 + 4)
					{
						out = EeTapeOp{Op_LWC1_2, rt1, rs1, rt2, meta, static_cast<u32>(imm1)};
						return true;
					}
					break;
				default:
					break;
			}
			return false;
		}

		// Pre-decode a branch with a cached delay slot; returns true if specialized.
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
						out.fn = Op_JR;
						out.rs = rs;
						return true;
					}
					if (funct == 0x09)
					{
						out.fn = rd ? Op_JALR<true> : Op_JALR<false>;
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
						case 0x00: out.fn = Op_BLTZ; out_static_target = rel_target; return true;
						case 0x01: out.fn = Op_BGEZ; out_static_target = rel_target; return true;
						case 0x02: out.fn = Op_BLTZL; out_static_target = rel_target; return true;
						case 0x03: out.fn = Op_BGEZL; out_static_target = rel_target; return true;
						case 0x10: out.fn = Op_BLTZAL; out_static_target = rel_target; return true;
						case 0x11: out.fn = Op_BGEZAL; out_static_target = rel_target; return true;
						default: break;
					}
					break;
				}
				case 0x02: out.fn = Op_J; out.imm = jump_target; out_static_target = jump_target; return true;
				case 0x03:
					if (!EmuConfig.Gamefixes.GoemonTlbHack || jump_target != 0x3563b8u)
					{
						out.fn = Op_JAL;
						out.imm = jump_target;
						out_static_target = jump_target;
						return true;
					}
					break;
				case 0x04: out.fn = Op_BEQ; out.rs = rs; out.rt = rt; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x05: out.fn = Op_BNE; out.rs = rs; out.rt = rt; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x06: out.fn = Op_BLEZ; out.rs = rs; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x07: out.fn = Op_BGTZ; out.rs = rs; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x11:
				{
					static constexpr EeTapeFn fns[4] = {
						Op_BC1<false, false>, Op_BC1<true, false>, Op_BC1<false, true>, Op_BC1<true, true>};
					if (rs != 0x08 || rt > 0x03)
						break;
					out.fn = fns[rt];
					out.imm = rel_target;
					out_static_target = rel_target;
					return true;
				}
				case 0x14: out.fn = Op_BEQL; out.rs = rs; out.rt = rt; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x15: out.fn = Op_BNEL; out.rs = rs; out.rt = rt; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x16: out.fn = Op_BLEZL; out.rs = rs; out.imm = rel_target; out_static_target = rel_target; return true;
				case 0x17: out.fn = Op_BGTZL; out.rs = rs; out.imm = rel_target; out_static_target = rel_target; return true;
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
			EeTapeOp* const dst_tape = &g_ee_pool_tape[pool_offset];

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
				const bool specialized = DecodeBodyOp(op, dst_code[i], static_cast<u8>(i));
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

						const bool br_spec = DecodeBranchOp(
							dst_tape[tape_len++], dst_code[count - 1u], branch_pc,
							static_cast<u8>(count - 1u), taken_pc);
						EeTapeOp delay_op{};
						const bool ds_spec = DecodeBodyOp(delay_op, delay_code, static_cast<u8>(count));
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
						dst_tape[tape_len++] = EeTapeOp{Op_Term_BranchExit<false>};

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
				dst_tape[tape_len++] = EeTapeOp{Op_Term_EndNone};
				if (last_ends_path || (hit_page_edge && !last_is_mtc0_config))
					flags |= BLOCK_FLAG_ENDS_ISSUE_PATH;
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
			u32 gpr_writes = 0;
			bool pure = (flags & BLOCK_FLAG_MAY_WAITLOOP) == 0 &&
						(flags & (BLOCK_FLAG_ENDS_WITH_BRANCH | BLOCK_FLAG_HAS_CACHED_DELAY)) != BLOCK_FLAG_ENDS_WITH_BRANCH;
			for (u32 w = 0; pure && w < count + has_cached_delay; ++w)
				pure = IsSpinPureOp(dst_code[w], gpr_writes);
			if (pure)
				flags |= BLOCK_FLAG_PURE;
			if (pure && has_cached_delay != 0 && taken_pc == pc && IsCountdown(dst_code, count - 1u))
				flags |= BLOCK_FLAG_COUNTDOWN;
			for (u32 t = 0; pure && taken_pc <= pc && t < tape_len; ++t)
			{
				if (dst_tape[t].fn == Op_Term_BranchExit<false>)
					dst_tape[t].fn = Op_Term_BranchExit<true>;
			}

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
			hdr.spin_misses = 0;
			hdr.taken_link = nullptr;
			hdr.fallthrough_link = nullptr;
			hdr.taken_pc = taken_pc;
			hdr.fallthrough_pc = fallthrough_pc;
			hdr.gpr_writes = gpr_writes & ~1u;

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

	EEBlockHeader* LookupOrBuildEEBlock(u32 pc)
	{
		if (!IsCacheEnabled())
			return nullptr;

		EEBlockHeader& hdr = s_ee_blocks[GetCacheIndex(pc)];
		if (hdr.cache_gen == s_cache_gen && hdr.start_pc == pc &&
			(hdr.phys_page == kRomPageSentinel || hdr.page_gen == s_page_gen[hdr.phys_page] || RevalidateBlock(hdr, pc))) [[likely]]
		{
			return &hdr;
		}

#ifdef PCSX2_RECOMPILER_TESTS
		const u64 classifies = R5900::Issue::ClassifyCountForTest();
#endif
		if (!BuildBlock(hdr, pc))
			return nullptr;
#ifdef PCSX2_RECOMPILER_TESTS
		s_build_classifies += R5900::Issue::ClassifyCountForTest() - classifies;
		s_built_words += hdr.instruction_count + ((hdr.flags & BLOCK_FLAG_HAS_CACHED_DELAY) ? 1u : 0u);
#endif

		return &hdr;
	}

	u32 ExecuteEEBlockTape(
		EEBlockHeader& block, u32* cpu_block_cycles, u32 eighths, u32* last_branch_to, bool chain
#ifdef PCSX2_RECOMPILER_TESTS
		, u32 park_pc, u32 chain_budget
#endif
	)
	{
		EeExecCtx ctx{};
		ctx.curBlock = &block;
		ctx.eeMemBase = reinterpret_cast<uptr>(eeMem);
		ctx.codePageBits = g_ee_code_page_bits;
		ctx.cpuBlockCycles = cpu_block_cycles;
		ctx.blockTable = s_ee_blocks.data();
		ctx.pageGen = s_page_gen.data();
		ctx.lastBranchToPtr = last_branch_to;
		// Built blocks have generation 1 or more and unbuilt ones never chain, so 0 turns chaining off.
		ctx.cacheGen = chain ? s_cache_gen : 0u;
		ctx.eighths = eighths;
		ctx.lastBranchTo = *last_branch_to;
		ctx.fastCycleScale =
			(EECycleRate::GetEffective() == 0
#ifdef PCSX2_RECOMPILER_TESTS
			 && R5900::Issue::g_testExtraPer1024 == 0
#endif
			 ) ? 1u : 0u;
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
		op->fn(op, gpr, vmap, &ctx);
#else
		while (op)
			op = op->fn(op, gpr, vmap, &ctx);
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
		if (++s_cache_gen == 0)
		{
			std::memset(s_ee_blocks.data(), 0, sizeof(s_ee_blocks));
			s_cache_gen = 1;
		}
		s_pool_cursor = 0;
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
			EEBlockHeader& hdr = s_ee_blocks[GetCacheIndex(pc)];
			if (hdr.start_pc == pc)
				hdr.flags &= ~BLOCK_FLAG_NO_CHAIN_IN;
		}
		s_chain_barriers = pcs;
		for (const u32 pc : pcs)
		{
			EEBlockHeader& hdr = s_ee_blocks[GetCacheIndex(pc)];
			if (hdr.start_pc == pc)
				hdr.flags |= BLOCK_FLAG_NO_CHAIN_IN;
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
