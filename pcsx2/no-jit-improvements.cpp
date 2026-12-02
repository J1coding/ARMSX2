// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "no-jit-improvements.h"

#include "Common.h"
#include "Config.h"
#include "DebugTools/Breakpoints.h"
#include "EECycleRate.h"
#include "R5900IssueModel.h"
#include "R5900OpcodeTables.h"
#include "ee_divtrace.h"
#include "vtlb.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <type_traits>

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
		static u32 s_pool_cursor = 0;

#ifdef PCSX2_RECOMPILER_TESTS
		static u64 s_tape_specialized_ops = 0;
		static u64 s_tape_chain_count = 0;
		static u64 s_tape_fused_ops = 0;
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
			if ((next->flags & BLOCK_FLAG_ENDS_ISSUE_PATH) == 0)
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

		EE_TAPE_COLD static EE_RET_TYPE Slow_PairFallback(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			const EEBlockHeader* const blk = ctx->curBlock;
			const u32 base_idx = op->meta;
			for (u32 step = 0; step < 2u; ++step)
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

		static EE_RET_TYPE Op_LikelyNotTaken(
			const EeTapeOp* op, GPR_reg* gpr, const vtlb_private::VTLBVirtual* vmap, EeExecCtx* ctx)
		{
			EEBlockHeader* const blk = ctx->curBlock;
			*ctx->cpuBlockCycles += static_cast<u32>(blk->not_taken_total) * ctx->eighths;
			if (static_cast<s64>(cpuRegs.cycle - cpuRegs.nextEventCycle) >= 0) [[unlikely]]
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
			EE_TAIL(Op_LikelyNotTaken);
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
			EE_TAIL(Op_LikelyNotTaken);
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
			EE_TAIL(Op_LikelyNotTaken);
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
			EE_TAIL(Op_LikelyNotTaken);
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
			EE_TAIL(Op_LikelyNotTaken);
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
			EE_TAIL(Op_LikelyNotTaken);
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

				if (blk->taken_pc == tar && IsChainable(blk->taken_link, tar, ctx)) [[likely]]
					EE_CHAIN_TO(blk->taken_link);

				EEBlockHeader* const cand = &ctx->blockTable[GetCacheIndex(tar)];
				if (IsChainable(cand, tar, ctx)) [[likely]]
				{
					blk->taken_link = cand;
					blk->taken_pc = tar;
					EE_CHAIN_TO(cand);
				}

				cpuRegs.pc = tar;
				g_deferred.block = nullptr;
				EE_STOP();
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
					break;
				}
				case 0x19: out.fn = rt ? Op_DADDIU : Op_NOP; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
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
				case 0x37: out.fn = rt ? Op_Load<u64, false, 7, true, false> : Op_Load<u64, false, 7, false, false>; out.rd = rt; out.rs = rs; out.imm = sext16; return true;
				case 0x39: out.fn = Op_SWC1; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				case 0x3F: out.fn = Op_Store<u64, 7>; out.rs = rs; out.rt = rt; out.imm = sext16; return true;
				default: break;
			}

			out.fn = Op_Generic;
			return false;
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

				last_is_branch = R5900::Issue::IsBranch(code);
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
						dst_tape[tape_len++] = EeTapeOp{Op_Term_BranchExit};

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
			hdr.taken_link = nullptr;
			hdr.fallthrough_link = nullptr;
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

	EEBlockHeader* LookupOrBuildEEBlock(u32 pc)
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

	u32 ExecuteEEBlockTape(
		EEBlockHeader& block, u32* cpu_block_cycles, u32 eighths, u32* last_branch_to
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
		ctx.cacheGen = s_cache_gen;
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
#endif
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
		return 0;
	}
#endif
}
