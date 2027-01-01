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
#define HWMMU_VCPU_SHARED_GPA    0x0000018400000000ULL /* 16 * 2 MiB = 32 MiB */
#define HWMMU_SHADOW_PT_GPA_BASE 0x0000019000000000ULL /* 256 MiB */

#define HWMMU_MAX_VCPUS          16u
#define HWMMU_MAX_RAM_REGIONS    128u
#define HWMMU_VCPU_SHARED_BYTES  (2ULL << 20)          /* 2 MiB per vCPU */
#define HWMMU_MONITOR_BYTES      (2ULL << 20)          /* 2 MiB */
#define HWMMU_GLOBAL_BYTES       (2ULL << 20)          /* 2 MiB */
#define HWMMU_EXTABLE_BYTES      (16ULL << 20)         /* 16 MiB -> 2M entries */
#define HWMMU_EXTABLE_MAX_ENTRIES (HWMMU_EXTABLE_BYTES / 8ULL)
#define HWMMU_SHADOW_PT_BYTES    (512ULL << 20)        /* 512 MiB total */
#define HWMMU_SHADOW_PT_PER_VCPU (32ULL << 20)         /* 32 MiB = 8192 x 4K pages per vCPU */
#define HWMMU_MAX_PCID_SLOTS     64u
#define HWMMU_MAX_TLBI_CMDS      128u
#define HWMMU_MAX_EXCL_WP_PAGES  64u

/* Offsets inside the 2 MiB KvmVcpuShared slab (mapped at HWMMU_VCPU_SHARED_VA). */
#define HWMMU_OFF_CPU_REGS       0x000000u /* CpuRegs (800 B) — R15 points here! */
#define HWMMU_OFF_CTRL           0x000400u /* KvmVcpuCtrl (<= 3 KiB) */
#define HWMMU_OFF_CHAIN_STATE    0x001000u /* JitChainState (~513 KiB, 64B aligned) */
#define HWMMU_OFF_R3_STACK_BASE  0x084000u /* Ring-3 stack bottom */
#define HWMMU_OFF_R3_STACK_TOP   0x0FFFF0u /* Ring-3 stack top (16B aligned) */
#define HWMMU_OFF_COMPACT_L1     0x100000u /* 1 MiB CompactL1 (8192 x 128B L1Set) */

/* KVM_EXIT_IO port used by Ring-0 monitor to hand control back to host userspace. */
#define HWMMU_IO_EXIT_PORT       0xE0u

/* Ring-3 INT 0x80 syscall opcodes (passed in EAX). */
#define HWMMU_SYS_EXIT_HOST      0u /* RDI=exit_reason, RSI=exit_next_pc */
#define HWMMU_SYS_SWITCH_VIEW    1u /* reload shadow CR3/PCID from ctrl, IRETQ (0 VM-Exit) */
#define HWMMU_SYS_INVPCID        2u /* RDI=kind, RSI=va, RDX=asid, IRETQ (0 VM-Exit) */

/* Exit reasons reported in KvmVcpuCtrl::exit_reason and IO port byte. */
#define HWMMU_EXIT_READY         0u /* Initial monitor_init_cpu() handshake done */
#define HWMMU_EXIT_NORMAL        1u /* Block/chain finished cleanly (budget=0 or L1 miss) */
#define HWMMU_EXIT_COLD_ABORT    2u /* Cold abort stub: MMIO / Data Abort / TBI #GP / Excl WP */
#define HWMMU_EXIT_HELPER        3u /* Cold helper call (sysreg / HVC / vec / fp / etc.) */
#define HWMMU_EXIT_FATAL         4u /* Unhandled Ring-0/Ring-3 exception (debug dump in ctrl) */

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

/* 32-byte 4-way Ring-3 inline block lookup slot (8192 sets x 4 ways x 32B = 1 MiB at HWMMU_OFF_COMPACT_L1). */
typedef struct HwMmuL1Slot {
    uint64_t key_va;       /* exact guest next_pc */
    uint64_t key_epoch;    /* active_epoch_mode (ASID + mmu_mode + code_epoch + SPRR) */
    uint64_t kvm_fast_va;  /* target HWMMU fast_code VA in PML4[256] */
    uint64_t insns;        /* guest instruction count */
} HwMmuL1Slot;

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
    uint64_t jit_seg_size;
    uint32_t excl_wp_active;
    uint32_t excl_wp_count;
    uint64_t excl_wp_pa_pages[HWMMU_MAX_EXCL_WP_PAGES];
    HwMmuRamRegion ram_regions[HWMMU_MAX_RAM_REGIONS];
} KvmVmGlobal;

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
} KvmVcpuCtrl;

#ifdef __cplusplus
}
#endif

#endif /* XLT_HWMMU_ABI_H */
