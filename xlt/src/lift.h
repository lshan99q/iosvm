// SPDX-License-Identifier: MIT
/*
 * lift.h — translate AArch64 guest regions into LLVM IR.
 *
 * A region is a straight-line run of at most 256 instructions with internal basic blocks for
 * direct branches. It ends at the first instruction that cannot fall through (BL/BLR/BR/RET/
 * HLT) or after the region-size cap. The generated function returns the next guest PC; the
 * dispatcher in engine.cpp decides whether to call it again.
 */
#ifndef XLT_LIFT_H
#define XLT_LIFT_H

#include "xlt.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace llvm
{
class LLVMContext;
class Module;
} // namespace llvm

namespace xlt
{

/* Flat guest address space shared by the loader, the lifter and the generated code. */
constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 256ULL * 1024 * 1024;

struct TranslateOptions {
    bool jit_mmu = false;              /* XLT_JIT_MMU=1 safety net enabled */
    bool mmu_on = false;               /* SCTLR_EL1.M == 1 for this block */
    bool soft_tlb = false;             /* P3.3 inline SoftTLB fast path enabled */
    uint8_t opt_tier = 2;              /* 0=cold fast-mem2reg, 1=O1, 2=O2 (or XLT_OPT override) */
    uint8_t mmu_mode = 0;              /* 1=EL1/PAN0, 2=EL1/PAN1, 3=EL0 (selects SoftTLB table) */
    uint64_t pa_page = 0;              /* translated physical page of entry_pc when mmu_on */
    uint64_t code_epoch = 0;           /* current code_epoch for ORC ResourceTracker binding */
    /* M1.22b: fingerprint of the first bytes of the guest code page (computed by the MMU
     * dispatcher from the translated PA).  Self-modifying code changes it, which both
     * re-keys the dispatcher's block cache and the persistent (disk) cache, so a block
     * translated from stale page contents can never be executed again. */
    uint64_t code_fp = 0;
    void *tlb_state = nullptr;         /* &JitTlbState (symbolized as xlt_sym_tlb_state) */
    void *tlb_table = nullptr;         /* &JitTlbState::tables[mmu_mode - 1][0] */
    uint64_t *tlb_epoch_ptr = nullptr; /* &JitTlbState::tlb_epoch */
    uint64_t *tlb_hits_ptr = nullptr;  /* optional &JitTlbState::tlb_hits (XLT_CACHE_STATS=1) */
    uint64_t *page_splits = nullptr;   /* optional counter of 4 KiB boundary splits in this region */
    void *chain_state = nullptr;       /* optional JitChainState* (symbolized as xlt_sym_chain_state) */
    std::string sym_name;              /* optional deterministic symbol name for persistent cache */
    uint8_t *out_tier = nullptr;       /* optional actual tier loaded (e.g. 2 on hot disk-cache hit) */
    uint8_t *out_backend = nullptr;    /* optional: 0=direct, 1=vecld_mini, 2=vecld_llvm, 3=other_mini, 4=other_llvm */
    void **out_fast_code = nullptr;    /* optional direct-to-direct fast chain entry point */
    void **out_pic_code = nullptr;     /* optional B1 DirectPicFn entry point (regs, tlb_table) */
    bool hw_mmu = false;               /* M9.2: emit KVM Ring-3 native hardware-MMU block */
    void *hwmmu_vm = nullptr;          /* M9.2: hwmmu::KvmVm* for HwMmuExTable registration */
    uint64_t *out_hwmmu_fast_kvm_va = nullptr; /* M9.2: KVM VA in PML4[256] when hw_mmu ok */
    uint64_t *out_extra_pages = nullptr;     /* optional caller array[4] of extra 4 KiB PA pages */
    uint8_t *out_extra_page_count = nullptr; /* optional count (0..4, or 0xff if >4 extra pages) */
    std::vector<uint64_t> *touched_pages = nullptr; /* optional extra 4 KiB VA pages read (!mmu_on) */
    /* M1.4a: non-null when `ram` is one entry of the host's RAM region table. The host pointer
     * is then baked into the block as an immediate (a JIT can bind xlt_sym_ram only once), so
     * blocks compiled against different regions never alias each other's memory. */
    uint8_t *ram_host_const = nullptr;
    /* Multi-region host RAM (QEMU accel): index into the host region table symbol and the
     * region's guest base.  Generated code loads the current host pointer from the table, so
     * the object stays relocatable across processes (and therefore cacheable). */
    int ram_region_index = -1;
    uint64_t ram_region_base = 0;
    /* Debug: end the region *at* this guest PC (before executing it) so the dispatcher
     * sees the PC.  XLT_STOP_PC / XLT_P2_AFTER_PC otherwise only match block starts, and
     * the JIT's straight-line runs (up to 96/256 instructions) would skip a PC inside a
     * block.  Default: no split (~0ULL). */
    uint64_t stop_split_pc = ~0ULL;
    /* XLT_DUMP_AT_PC as a runtime VA: same split, so a mid-block dump pc becomes a block
     * boundary the JIT dispatch hook (note_dispatch -> maybe_dump) can see. */
    uint64_t dump_split_pc = ~0ULL;
    /* XLT_REGS_TRACE window as runtime VAs: end the region at both bounds so the window
     * boundaries become block boundaries the dispatcher can see even when the window lies
     * in the middle of a straight-line run. */
    uint64_t regs_split_lo = ~0ULL;
    uint64_t regs_split_hi = ~0ULL;
};

/* Translate the region starting at entry_pc. On success returns a module containing the
 * function "g<entry_pc>" and writes the number of guest instructions that were translated to
 * *instruction_count. On failure returns nullptr and fills *error. */
std::unique_ptr<llvm::Module> translate_region(llvm::LLVMContext &context, uint64_t entry_pc,
                                               uint8_t *ram, uint64_t ram_base, uint64_t ram_size,
                                               uint64_t *instruction_count, std::string *error,
                                               const TranslateOptions &opts = TranslateOptions{});

/* Host helpers called from generated code. The JIT registers these addresses as absolute
 * symbols; they are declared here so lift.cpp can emit calls with the right prototypes. */
extern "C" {
void xlt_bad_mem(uint64_t addr, uint64_t size);
/* M1.22: block-entry trace hook (only emitted when XLT_BLOCK_TRACE is set). */
void xlt_block_trace(uint64_t pc, uint64_t sp, uint64_t x0, uint64_t x1, uint64_t x2,
                     uint64_t x3, uint32_t nzcv);
void xlt_unsupported(uint64_t pc, uint64_t insn);
void xlt_lse_unsupported(uint64_t pc, uint64_t insn);
void xlt_semihost(CpuRegs *regs);
uint64_t xlt_cntvct();
void xlt_sp_write(uint64_t value);
void *xlt_current_tlb_table(uint32_t mmu_mode);
uint64_t xlt_host_read(uint64_t addr, uint64_t size, uint64_t pc);
uint64_t xlt_host_write(uint64_t addr, uint64_t value, uint64_t size, uint64_t pc);
/* Compile-time instruction-word probe: device windows only, never raises a guest fault. */
uint64_t xlt_host_probe_read(uint64_t addr, uint64_t size);
uint64_t xlt_sysreg_read(uint32_t reg, uint64_t pc);
void xlt_sysreg_write(uint32_t reg, uint64_t value, uint64_t pc);
uint32_t xlt_sysreg_trapped();
/* Returns the guest PC to resume at: pc+4 for a consumed trap, or the GENTER/GEXIT
 * target for Apple hypercalls. */
uint64_t xlt_hvc(CpuRegs *regs, uint64_t imm, uint64_t pc);
uint32_t xlt_mmu_slow_ld(uint64_t addr, uint32_t size, uint64_t pc, uint64_t *out_val);
uint32_t xlt_mmu_slow_st(uint64_t addr, uint64_t val, uint32_t size, uint64_t pc);
void xlt_record_sync_fault(uint32_t ec, uint32_t iss, uint64_t elr, uint64_t far, uint32_t set_far);
void xlt_record_align_fault(uint64_t pc, uint64_t addr, uint32_t is_write);
void xlt_request_p2_step();
void xlt_tlbi();
void xlt_tlbi_op(uint32_t raw);
void xlt_ic_invalidate();
uint32_t xlt_ic_ivau(uint64_t va);
void xlt_mmu_excl_reserve(uint64_t va, uint32_t size);
void xlt_mmu_excl_reserve_val(uint64_t va, uint32_t size, uint64_t val_lo, uint64_t val_hi);
uint32_t xlt_mmu_excl_claim(uint64_t va, uint32_t size);
uint32_t xlt_mmu_excl_claim_pair(uint64_t va, uint32_t size);
uint32_t xlt_mmu_ldxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t *v0_out, uint64_t *v1_out);
uint32_t xlt_mmu_stxr(uint64_t pc, uint64_t va, uint32_t size, uint64_t val);
uint32_t xlt_mmu_stxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t v0, uint64_t v1);
}

} // namespace xlt

#endif /* XLT_LIFT_H */
