/* SPDX-License-Identifier: MIT
 *
 * hwmmu_abi.h — Shared freestanding C/C++ ABI between the KVM Ring-0 micro-monitor
 * (monitor_ring0.c / monitor_entry.S) and the host C++ xlt engine (kvm_vm / kvm_vcpu /
 * direct_jit / libxlt).
 *
 * 48-bit KVM Virtual Address Map (verified 0-conflict against iOS 27 in Phase 0 M5.0):
 *   PML4[0..255]   0x0000_0000_0000_0000 .. 0x0000_7fff_ffff_ffff  TTBR0 1:1 direct guest VA (U/S=1)
 *   PML4[256]      0xffff_8000_0000_0000 .. 0xffff_805f_ffff_ffff  JIT DualArena (U/S=1, RO+X!)
 *   PML4[257]      0xffff_8080_0000_0000 .. 0xffff_8080_001f_ffff  Per-vCPU KvmVcpuShared (U/S=1, RW+NX)
 *   PML4[258]      0xffff_8100_0000_0000 .. 0xffff_817f_ffff_ffff  Ring-0 Monitor/Global/ExTable/ShadowPT (U/S=0)
 *   PML4[259]      0xffff_8180_0000_0000 .. 0xffff_81ff_ffff_ffff  512 GiB Guest RAM 1:1 Identity (U/S=0, 1G pages)
 *   PML4[384..511] 0xffff_c000_0000_0000 .. 0xffff_ffff_ffff_ffff  TTBR1 1:1 direct guest VA (EL1 U/S=1, EL0 empty)
 */
#ifndef XLT_HWMMU_ABI_H
#define XLT_HWMMU_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 48-bit KVM Virtual Addresses ------------------------------------------------- */
#define HWMMU_JIT_VA_BASE        0xffff800000000000ULL /* PML4[256], 1.5 GiB DualArena */
#define HWMMU_VCPU_SHARED_VA     0xffff808000000000ULL /* PML4[257], 2 MiB per-vCPU */
#define HWMMU_MONITOR_VA_BASE    0xffff810000000000ULL /* PML4[258], 2 MiB Ring-0 code+data */
#define HWMMU_GLOBAL_VA_BASE     0xffff810000200000ULL /* PML4[258], 2 MiB KvmVmGlobal */
#define HWMMU_EXTABLE_VA_BASE    0xffff810200000000ULL /* PML4[258], 16 MiB HwMmuExTable */
#define HWMMU_SHADOW_PT_VA_BASE  0xffff811000000000ULL /* PML4[258], 256 MiB Shadow PT Pool */
#define HWMMU_PHYS_IDENT_VA_BASE 0xffff818000000000ULL /* PML4[259], 512 GiB GPA 1:1 map */

/* ---- 46-bit KVM Guest Physical Addresses (GPA) ------------------------------------ */
/* Guest RAM regions live at their real ARM64 Guest PA (all < 512 GiB = 0x80_0000_0000). */
#define HWMMU_PHYS_IDENT_LIMIT   0x0000008000000000ULL /* 512 GiB */
#define HWMMU_JIT_GPA_BASE       0x0000010000000000ULL /* 1 TiB */
#define HWMMU_MONITOR_GPA_BASE   0x0000018000000000ULL /* 2 MiB */
#define HWMMU_GLOBAL_GPA_BASE    0x0000018000200000ULL /* 2 MiB */
#define HWMMU_EXTABLE_GPA_BASE   0x0000018200000000ULL /* 16 MiB */
#define HWMMU_VCPU_SHARED_GPA    0x0000018400000000ULL /* 16 * 4 MiB = 64 MiB */
#define HWMMU_SHADOW_PT_GPA_BASE 0x0000019000000000ULL /* 256 MiB */

#define HWMMU_MAX_VCPUS          16u
#define HWMMU_MAX_RAM_REGIONS    128u
#define HWMMU_VCPU_SHARED_BYTES  (20ULL << 20)          /* 20 MiB per vCPU */
#define HWMMU_MONITOR_BYTES      (2ULL << 20)          /* 2 MiB */
#define HWMMU_GLOBAL_BYTES       (2ULL << 20)          /* 2 MiB */
#define HWMMU_EXTABLE_BYTES      (256ULL << 20)        /* 256 MiB -> 33.5M entries; demand-paged */
#define HWMMU_EXTABLE_MAX_ENTRIES (HWMMU_EXTABLE_BYTES / 8ULL)
#define HWMMU_SHADOW_PT_BYTES    (512ULL << 20)        /* 512 MiB total */
#define HWMMU_SHADOW_PT_PER_VCPU (32ULL << 20)         /* 32 MiB = 8192 x 4K pages per vCPU */
#define HWMMU_MAX_PCID_SLOTS     64u
#define HWMMU_MAX_TLBI_CMDS      128u
#define HWMMU_MAX_EXCL_WP_PAGES  64u

/* Offsets inside the 2 MiB KvmVcpuShared slab (mapped at HWMMU_VCPU_SHARED_VA). */
#define HWMMU_OFF_CPU_REGS       0x000000u /* CpuRegs (800 B) — R15 points here! */
#define HWMMU_OFF_CTRL           0x000400u /* KvmVcpuCtrl (<= 3 KiB) */
#define HWMMU_OFF_CHAIN_STATE    0x002000u /* JitChainState (~513 KiB, 64B aligned) */
#define HWMMU_OFF_R3_STACK_BASE  0x084000u /* Ring-3 stack bottom */
#define HWMMU_OFF_R3_STACK_TOP   0x0FFFF0u /* Ring-3 stack top (16B aligned) */
#define HWMMU_OFF_COMPACT_L1     0x100000u /* 2 MiB CompactL1 (8192 x 256B L1Set) */
#define HWMMU_OFF_PENDING_TLBI   0x300000u /* Ring-3 -> host TLBI batch queue (8192 x 16B) */
#define HWMMU_OFF_SHARED_CODE    0x400000u /* 16 MiB cross-ASID shared code cache (32768 x 16 x 32B) */
#define HWMMU_L1_SETS            8192u     /* hash buckets in CompactL1 */
#define HWMMU_L1_WAYS            8u        /* ways per CompactL1 bucket */
#define HWMMU_L1_STRIDE_SHIFT    8u        /* log2(HWMMU_L1_WAYS * sizeof(HwMmuL1Slot)) */
#define HWMMU_SHARED_WAYS        16u       /* ways per shared-code bucket */
#define HWMMU_SHARED_STRIDE_SHIFT 9u       /* log2(16 ways * 32B) = 9 */
#define HWMMU_SHARED_SETS        32768u    /* hash buckets in shared-code table */
#define HWMMU_SHARED_SET_MASK    (HWMMU_SHARED_SETS - 1u)
#define HWMMU_SHARED_PA_PAGE_MASK 0x000000ffffffffffULL /* bits 0..39: pa_page >> 12 */
#define HWMMU_SHARED_INSN_MASK    0x0000000000ffffffULL /* bits 40..63: instruction count */
#define HWMMU_OFF_VEC_SCRATCH    0x000320u /* 224B scratch between CpuRegs (792B) and CTRL */
/* Per-vCPU callable helper table (U/S=1, filled by monitor_main) + struct ld/st temp buffer. */
#define HWMMU_OFF_HCALL_TABLE    0x083000u /* uint64_t helper function pointers */
#define HWMMU_OFF_VEC_MEMBUF     0x083100u /* 64B structured vector ld/st scratch */

/* KVM_EXIT_IO port used by Ring-0 monitor to hand control back to host userspace. */
#define HWMMU_IO_EXIT_PORT       0xE0u

/* Ring-3 INT 0x80 syscall opcodes (passed in EAX). */
#define HWMMU_SYS_EXIT_HOST      0u /* RDI=exit_reason, RSI=exit_next_pc */
#define HWMMU_SYS_SWITCH_VIEW    1u /* reload shadow CR3/PCID from ctrl, IRETQ (0 VM-Exit) */
#define HWMMU_SYS_INVPCID        2u /* RDI=kind, RSI=va, RDX=asid, IRETQ (0 VM-Exit) */
#define HWMMU_SYS_VEC            3u /* RDI=family, scratch at CpuRegs+0x320, IRETQ */
#define HWMMU_SYS_AT             4u /* RSI=va, RDX=sel; Ring-0 AT translation -> PAR_EL1 */
#define HWMMU_SYS_VALIDATE_CODE  5u /* RDI=pc, RSI=expected PA page, RDX=fn, RCX=insns; validate+insert L1 */
#define HWMMU_SYS_TRANSLATE      6u /* RDI=va; Ring-0 stage-1 walk, returns RAX=PA page or ~0 */

/* Ring-3 -> Ring-0 vector helper scratch layout (qwords at HWMMU_OFF_VEC_SCRATCH). */
enum HwMmuVecField {
    HWMMU_VF_FAMILY = 0,
    HWMMU_VF_OP,
    HWMMU_VF_EB,
    HWMMU_VF_LANES,
    HWMMU_VF_ELEM,
    HWMMU_VF_FLAGS,
    HWMMU_VF_ALO,
    HWMMU_VF_AHI,
    HWMMU_VF_BLO,
    HWMMU_VF_BHI,
    HWMMU_VF_CLO,
    HWMMU_VF_CHI,
    HWMMU_VF_DLO,
    HWMMU_VF_DHI,
    HWMMU_VF_OLDLO,
    HWMMU_VF_OLDHI,
    HWMMU_VF_X0,
    HWMMU_VF_X1,
    HWMMU_VF_X2,
    HWMMU_VF_X3,
    HWMMU_VF_X4,
    HWMMU_VF_X5,
    HWMMU_VF_X6,
    HWMMU_VF_X7,
    HWMMU_VF_OUTLO,
    HWMMU_VF_OUTHI,
    HWMMU_VF_OUT2LO,
    HWMMU_VF_OUT2HI,
    HWMMU_VF_COUNT
};

enum HwMmuVecFamily {
    HWMMU_VEC_REDUCE = 0,
    HWMMU_VEC_CMP = 1,
    HWMMU_VEC_ARITH = 2,
    HWMMU_VEC_UNARY = 3,
    HWMMU_VEC_MINMAX = 4,
    HWMMU_VEC_BSL = 5,
    HWMMU_VEC_EXT = 6,
    HWMMU_VEC_SHIFT_IMM = 7,
    HWMMU_VEC_SHIFT_REG = 8,
    HWMMU_VEC_SAT = 9,
    HWMMU_VEC_MUL = 10,
    HWMMU_VEC_MUL_WIDE = 11,
    HWMMU_VEC_WIDE_ADDSUB = 12,
    HWMMU_VEC_WIDEN_SHIFT = 13,
    HWMMU_VEC_NARROW = 14,
    HWMMU_VEC_ADDHN = 15,
    HWMMU_VEC_TBL = 16,
    HWMMU_VEC_ZIP = 17,
    HWMMU_VEC_REV = 18,
    HWMMU_VEC_CNT_RBIT = 19,
    HWMMU_VEC_ADALP = 20,
    HWMMU_VEC_ABD = 21,
    HWMMU_VEC_ADDP = 22,
    HWMMU_VEC_CRYPTO = 23,
    HWMMU_VEC_CRYPTO4 = 24,
    HWMMU_VEC_PMULL = 25,
    HWMMU_VEC_ORR_IMM = 26,
    HWMMU_VEC_BIC_IMM = 27,
    HWMMU_VEC_DUP_ELEM = 28,
    HWMMU_VEC_SQ_UNARY = 29,
    HWMMU_VEC_LDSTRUCT = 30,
    HWMMU_VEC_STSTRUCT = 31,
    HWMMU_VEC_MAX = 32
};

/* Exit reasons reported in KvmVcpuCtrl::exit_reason and IO port byte. */
#define HWMMU_EXIT_READY         0u /* Initial monitor_init_cpu() handshake done */
#define HWMMU_EXIT_NORMAL        1u /* Block/chain finished cleanly (budget=0 or L1 miss) */
#define HWMMU_EXIT_COLD_ABORT    2u /* Cold abort stub: MMIO / Data Abort / TBI #GP / Excl WP */
#define HWMMU_EXIT_HELPER        3u /* Cold helper call (sysreg / HVC / vec / fp / etc.) */
#define HWMMU_EXIT_FATAL         4u /* Unhandled Ring-0/Ring-3 exception (debug dump in ctrl) */
#define HWMMU_EXIT_CHAIN_MISS    5u /* Chain/L1 target miss in ring-3 (host compiles target) */

/* Fault kinds recorded in KvmVcpuCtrl::fault_kind before redirecting to cold_abort_stub. */
#define HWMMU_FAULT_NONE         0u
#define HWMMU_FAULT_PF_MMIO      1u /* Guest VA resolved to non-RAM PA (MMIO / unmapped) */
#define HWMMU_FAULT_PF_ABORT     2u /* Guest Stage-1 translation/AF/perm/SPRR fault */
#define HWMMU_FAULT_PF_RO_RAM    3u /* Write to readonly RAM region (ROM/pflash) */
#define HWMMU_FAULT_PF_EXCL_WP   4u /* Write hit exclusive-monitor write-protected page */
#define HWMMU_FAULT_GP_TBI       5u /* Non-canonical VA (TBI tagged pointer) -> #GP(0) */
#define HWMMU_FAULT_PF_RESERVED  6u /* Guest accessed reserved PML4[256..259] */
#define HWMMU_FAULT_UNHANDLED    7u /* Unexpected exception with no ExTable entry */

/* TLBI command kinds in KvmVcpuCtrl::tlbi_cmds[]. */
#define HWMMU_TLBI_FULL          0u /* Flush all PCIDs + reset shadow PT pool */
#define HWMMU_TLBI_VA            1u /* Selective VA page(s): va, page_shift, asid (0xffff=all) */
#define HWMMU_TLBI_ASID          2u /* Selective ASID flush: asid */
#define HWMMU_TLBI_RANGE         3u /* Range flush: va, page_shift, count, asid */
#define HWMMU_TLBI_WP_PA_ADD     4u /* Write-protect physical 4K page `va` (PA) for LDXR */
#define HWMMU_TLBI_WP_PA_CLR     5u /* Clear write-protect on physical 4K page `va` (PA) */
#define HWMMU_TLBI_RANGE_SPAN    6u /* Ring-3 INVPCID span: va=base, asid_field=end, ps=asid */

/* 32-byte Ring-3 inline block lookup slot (8192 sets x HWMMU_L1_WAYS x 32B at HWMMU_OFF_COMPACT_L1). */
typedef struct HwMmuL1Slot {
    uint64_t key_va;       /* exact guest next_pc */
    uint64_t key_epoch;    /* active_epoch_mode (ASID + mmu_mode + code_epoch + SPRR) */
    uint64_t kvm_fast_va;  /* target HWMMU fast_code VA in PML4[256] */
    uint64_t insns;        /* guest instruction count */
} HwMmuL1Slot;

/* 32-byte Ring-3 cross-ASID shared code slot (8192 sets x 8 ways x 32B at
 * HWMMU_OFF_SHARED_CODE).  The host inserts blocks compiled for KVM; Ring-3
 * validates the current guest stage-1 mapping of key_va via Ring-0 before
 * reusing the native fast_code pointer under the current ASID/epoch. */
typedef struct HwMmuSharedSlot {
    uint64_t key_va;       /* exact guest next_pc */
    uint64_t key_epoch;    /* shared epoch (code gen + mmu_mode, no ASID) */
    uint64_t packed;       /* bits 0..39 = expected PA page >> 12; bits 40..63 = insns */
    uint64_t kvm_fast_va;  /* target HWMMU fast_code VA (untagged) */
} HwMmuSharedSlot;

/* Sorted exception table entry: 8 bytes (0 bytes in hot JIT code!).
 * Both offsets are relative to HWMMU_JIT_VA_BASE. */
typedef struct HwMmuExEntry {
    uint32_t hot_rip_off;
    uint32_t cold_stub_off;
} HwMmuExEntry;

typedef struct HwMmuRamRegion {
    uint64_t base;
    uint64_t size;
    uint32_t readonly;
    uint32_t exec;
} HwMmuRamRegion;

typedef struct HwMmuTlbiCmd {
    uint8_t  kind;
    uint8_t  page_shift;
    uint16_t asid;       /* 0xffff = all ASIDs */
    uint32_t count;      /* page count for RANGE */
    uint64_t va;         /* guest VA (or PA for WP_PA_*) */
} HwMmuTlbiCmd;

/* Global VM descriptor mapped at HWMMU_GLOBAL_VA_BASE (U/S=0). */
typedef struct KvmVmGlobal {
    uint32_t num_ram_regions;
    uint32_t ex_table_count;
    uint32_t ex_table_seq;
    uint32_t _pad_ex_seq;
    uint64_t jit_seg_size;
    uint32_t excl_wp_active;
    uint32_t excl_wp_count;
    uint64_t excl_wp_pa_pages[HWMMU_MAX_EXCL_WP_PAGES];
    HwMmuRamRegion ram_regions[HWMMU_MAX_RAM_REGIONS];
} KvmVmGlobal;

/* Max Ring-3 TLBI commands batched per KVM exit before overflow reports a full IS. */
#define HWMMU_MAX_PENDING_TLBI 8192u
#define HWMMU_MAX_PENDING_IC   64u

/* Per-vCPU control block at HWMMU_VCPU_SHARED_VA + HWMMU_OFF_CTRL (0x400). */
typedef struct KvmVcpuCtrl {
    /* Entry parameters (Host -> Ring-0 -> Ring-3) */
    uint64_t entry_rip;
    uint64_t entry_rsp;
    uint64_t entry_r15;
    uint64_t entry_arg0;

    /* Exit results (Ring-3 / Ring-0 -> Host) */
    uint64_t exit_reason;
    uint64_t exit_next_pc;
    uint64_t fault_va;
    uint64_t fault_rip;
    uint64_t fault_err;
    uint32_t fault_kind;
    uint32_t vcpu_id;

    /* Cold helper call mailbox (Ring-3 cold stub -> Host C++ -> Ring-3 resume) */
    uint64_t helper_id;
    uint64_t helper_args[6];
    uint64_t helper_ret[2];

    /* Architectural AArch64 MMU state synced from P2Engine */
    uint64_t sctlr_el1;
    uint64_t ttbr0_el1;
    uint64_t ttbr1_el1;
    uint64_t tcr_el1;
    uint64_t mair_el1;
    uint64_t sprr_config_el1;
    uint64_t sprr_uperm_el0;
    uint64_t sprr_uperm_el1;
    uint32_t pstate;
    uint8_t  guarded_el1;
    uint8_t  guarded_el0;
    uint8_t  mmu_mode;     /* 0=flat, 1=El1Pan0, 2=El1Pan1, 3=El0 */
    uint8_t  gl0_permissive;
    uint64_t active_sp_mirror;
    uint64_t tpidr_el0;
    uint64_t tpidrro_el0;
    uint64_t tpidr_el1;
    uint64_t elr_el1;
    uint64_t spsr_el1;
    uint64_t esr_el1;
    uint64_t far_el1;
    uint64_t par_el1;
    uint64_t mpidr_el1;
    uint64_t vbar_el1;
    uint64_t cntfrq_el0;
    uint64_t ctr_el0;
    uint64_t dczid_el0;
    uint64_t sp_el0;
    uint64_t gxf_status_el1;
    uint32_t cached_fpsr;
    uint32_t dirty_sysreg_mask; /* bit0=tpidr_el0, bit1=tpidrro_el0, bit2=tpidr_el1 */
    uint32_t cached_fpcr;
    uint32_t active_l1_sets_mask; /* e.g. 8191 for 8192 sets */
    uint32_t _pad_l1;
    uint64_t active_l1_epoch;

    /* Host -> Ring-0 pending TLBI / shadow invalidation commands */
    uint32_t tlbi_full_pending;
    uint32_t tlbi_cmd_count;
    HwMmuTlbiCmd tlbi_cmds[HWMMU_MAX_TLBI_CMDS];

    /* Telemetry counters updated by Ring-0 Monitor */
    uint64_t stat_pf_total;
    uint64_t stat_pf_filled_4k;
    uint64_t stat_pf_filled_2m;
    uint64_t stat_pf_redirect;
    uint64_t stat_gp_redirect;
    uint64_t stat_pcid_switches;
    uint64_t stat_pcid_evictions;
    uint64_t stat_invpcid_ops;
    uint64_t stat_vm_exits;
    uint64_t stat_pool_resets;
    uint64_t stat_last_vec;
    uint64_t stat_last_cr2;
    uint64_t stat_last_rip;
    uint64_t stat_last_err;
    uint64_t stat_last_rsp;
    /* Fatal diagnostics (host prints on HWMMU_EXIT_FATAL) */
    uint64_t stat_fatal_dbg0;
    uint64_t stat_fatal_dbg1;
    uint64_t stat_fatal_dbg2;
    uint64_t stat_fatal_dbg3;
    uint64_t stat_fatal_dbg4;
    /* KVM_EXIT breakdown for route A/B decisions (exit_reason x mmu_mode) */
    uint64_t stat_exit_normal_mode[4];
    uint64_t stat_exit_cold_mode[4];
    uint64_t stat_exit_other;
    uint64_t stat_vec_calls;
    uint64_t stat_vec_family[32];
    /* Route-B (full EL1+EL0 in KVM) mirror state for guarded/SPRR world + virtual counter. */
    uint64_t sp_el1;
    uint64_t gxf_regs[32];
    uint32_t cur_guarded;
    uint32_t _pad_guarded;
    uint64_t cntvct_base_ticks;
    uint64_t tsc_base;
    uint64_t tsc_per_sec;
    uint64_t cntvct_hz;
    uint64_t cntvct_last_ticks;
    /* Per-vCPU exclusive monitor reservation for inline LDXR/STXR in Ring-3. */
    uint64_t excl_addr;
    uint64_t excl_val;
    uint32_t excl_size;
    uint32_t excl_valid;
    /* Virtual timer control mirror for inline MRS CNTV_CTL_EL0 (df19) helper. */
    uint64_t cntv_ctl_el0;
    uint64_t cntv_cval_el0;
    /* Host<->guest TSC domain calibration for inline CNTVCT/CNTV_CTL helpers.
     * KVM's guest rdtsc is offset (and possibly scaled) from host rdtsc; the
     * host samples KVM_GET_MSRS(MSR_IA32_TSC) once and caches the offset. */
    uint64_t tsc_guest_offset;
    uint64_t tsc_cal_host;
    uint64_t tsc_cal_guest;
    uint64_t tsc_cal_host2;
    uint64_t tsc_cal_guest2;
    uint32_t tsc_cal_state;
    uint32_t _pad_tsc_cal;
    uint64_t isr_el1;
    /* Host-pending interrupt summary for the Ring-3 chain trampoline.
     * bit0 = FIQ pending, bit1 = IRQ pending.  The trampoline exits to the
     * host whenever (hw_irq_pending & ~pstate>>6) has a deliverable line, so
     * guest DAIF updates inside KVM cannot hide an interrupt during an
     * unmasked window. */
    uint32_t hw_irq_pending;
    uint32_t _pad_irq_pending;
    /* Host-visible architectural mirrors and dirty bits appended for KVM-native
     * sysreg writes.  dirty_sysreg_mask bits: 128=CONTEXTIDR_EL1 (c681),
     * 256=TTBR1_EL1 (c101), 512=SPRR_EL0 table (f78d, gxf_regs[0]),
     * 1024=SPRR_EL1 table (f78e, gxf_regs[6]), 2048=SPRR_CONFIG_EL1 (f788, gxf_regs[7]). */
    uint64_t contextidr_el1;
    /* KVM-native IC IVAU/IALLU -> host pending instruction-cache invalidation queue. */
    uint32_t pending_ic_count;
    uint32_t pending_ic_overflow;
    uint64_t pending_ic_vas[HWMMU_MAX_PENDING_IC];
    uint64_t pending_ic_pas[HWMMU_MAX_PENDING_IC];
    /* Deferred IC IVAU poison: Ring-3 sets the page bit and keeps running;
     * the next chain dispatch that touches a poisoned page exits to the host,
     * which replays pending_ic_vas and clears this bitmap. */
    uint64_t ic_poison_bloom[128];
    /* Precomputed KVM chain epochs for zero-exit SVC/ERET mode switches:
     * [0]=EL1 low, [1]=EL1 high, [2]=EL0 low, [3]=EL0 high.  The host fills
     * these after sync_hwmmu_state() on every KVM entry; the ring-3 SVC/ERET
     * helpers publish the target epoch into chain_state->active_epoch_mode. */
    uint64_t chain_epochs[4];
    /* Last ring-3 exception op in this KVM run: 0 none, 1 SVC taken, 2 ERET done.
     * Host import mirrors it into P2 in_exception/nested_exceptions/excl. */
    uint32_t hw_exc_state;
    uint32_t _pad_hw_exc_state;
    /* Ring-3 GENTER/GEXIT/SVC/ERET bookkeeping mirrored from the host. */
    uint32_t in_exception;
    uint32_t gxf_saved_in_exception;
    /* P2 event register mirror for Ring-3 WFE/SEVL/SEV zero-exit handling. */
    uint32_t event_flag;
    uint32_t _pad_event_flag;
    /* Ring-3 TLBI -> host P2 pending queue (drained on the next KVM exit). */
    uint32_t pending_tlbi_count;
    uint32_t pending_tlbi_overflow;
    /* Monotonic 8192-bit bloom of 4K code pages present in KVM chain/CompactL1.
     * Set by the host whenever it populates a KVM chain/L1 entry; never cleared.
     * Ring-3 IC/TLBI helpers consult it to skip eager code-slot scans for pages
     * that were never compiled into KVM. */
    uint64_t code_page_bloom[128];
    /* Debug: last Ring-3 normal exit cause (1=budget0,2=irq,3=loop,4=nonchain). */
    uint32_t dbg_exit_cause;
    uint32_t _pad_dbg_exit_cause;
    uint64_t stat_vec_tsc;
    /* Debug: guest Ring-0 cost counters (rdtsc) for LPROF. */
    uint64_t dbg_int80_cnt;
    uint64_t dbg_int80_tsc;
    uint64_t dbg_pf_cnt;
    uint64_t dbg_pf_tsc;
    uint64_t dbg_loop_tsc;
    uint64_t dbg_exit_int80_cnt;
    uint64_t dbg_rst_src[6];
    /* Debug TLBI classification: [0]=vmalle1 [1]=vmalle1is [2]=other full [3]=last full op
     * [4]=host queue_tlbi_full [5]=ic_iallu [6]=va ops [7]=asid ops */
    uint64_t dbg_tlbi_ops[8];
    /* Peer remote TLBI/IC kick generation.  Producers increment remote_kick_gen
     * atomically after enqueueing into this vCPU's P2 remote queue; the owning
     * host thread drains the queue into tlbi_cmds and stores remote_kick_ack.
     * The ring-3 chain trampoline exits NORMAL while gen != ack so the shadow
     * MMU applies remote invalidations before the guest continues. */
    uint32_t remote_kick_gen;
    uint32_t remote_kick_ack;
    /* Synchronous broadcast invalidation handshake.  Ring-3 TLBI/IC helpers set
     * sync_tlbi_pending when the op must broadcast to peers; the JIT exits NORMAL
     * right after the helper so the host replays the queued op and waits for every
     * active peer to drain the kick and queue the shadow invalidation. */
    uint32_t sync_tlbi_pending;
    uint32_t remote_active;
    uint64_t stat_kvm_runs;
    uint64_t stat_kvm_eintr;
    uint64_t stat_kvm_intr;
    uint64_t stat_mon_ring3_tsc;
    /* dirty_sysreg_mask bit 32768 = PAR_EL1 written by Ring-3 AT helper. */
    /* Cross-ASID shared code cache epoch state (per mmu_mode index). */
    uint64_t active_shared_epoch;
    uint64_t shared_epochs[4];
    /* Deferred (non-broadcast) TLBI tokenization sequence; host clears at entry. */
    uint64_t deferred_tlbi_seq;
    /* Shared code cache diagnostics. */
    uint64_t dbg_sh_l1miss;
    uint64_t dbg_sh_taghit;
    uint64_t dbg_sh_attempts;
    uint64_t dbg_sh_ok;
    uint64_t dbg_sh_fail_fn;
    uint64_t dbg_sh_fail_walk;
    uint64_t dbg_sh_fail_exec;
    uint64_t dbg_sh_fail_pa;
    uint64_t dbg_sh_fail_epoch;
    uint64_t dbg_sh_fail_l1;
    uint32_t ic_sync_immediate; /* 1 when XLT_HWMMU_IC_SYNC=1 escape hatch is set */
    uint32_t mon_fp_flags;      /* per-vCPU FP exception flags for Ring-3 fp_monitor.o */
} KvmVcpuCtrl;

#ifdef __cplusplus
}
#endif

#endif /* XLT_HWMMU_ABI_H */
