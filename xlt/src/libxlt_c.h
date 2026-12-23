// SPDX-License-Identifier: MIT
/*
 * libxlt_c.h — C-compatible wrapper for the C++ libxlt engine.
 *
 * QEMU is a C code base, so the accelerator links against this small ABI instead of including
 * libxlt.h. The register layout is identical to xlt::CpuRegs; the C++ side asserts that.
 */
#ifndef XLT_LIBXLT_C_H
#define XLT_LIBXLT_C_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xlt_engine xlt_engine;

typedef struct xlt_cpu_regs {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint32_t nzcv;
    uint32_t halted;
    uint64_t exit_code;
    struct {
        uint64_t lo;
        uint64_t hi;
    } v[32];
} xlt_cpu_regs;

typedef struct xlt_mmio_region {
    uint64_t base;
    uint64_t size;
} xlt_mmio_region;

/* M1.4a guest RAM window: one contiguous guest physical range backed by host memory.
 * Regions may be sparse (firmware at 0x00100000, scratch, DRAM at 0x70000000); `exec`
 * marks the ranges instructions may be fetched from. */
typedef struct xlt_ram_region {
    uint64_t base;
    uint64_t size;
    uint8_t *host;
    int exec;
    /* M1.17: 1 = the window is read-only (ROM/pflash).  Guest stores do not touch `host`
     * bytes; they are forwarded to write_mem() so the host can model the device (pflash
     * command interface), and the JIT never emits a direct store into the window.
     * 0 keeps the old behaviour (host bytes are written in place). */
    int readonly;
} xlt_ram_region;

typedef struct xlt_host_ops {
    void *opaque;
    uint8_t *ram;
    uint64_t ram_base;
    uint64_t ram_size;
    uint64_t (*read_mem)(void *opaque, uint64_t addr, unsigned size);
    void (*write_mem)(void *opaque, uint64_t addr, uint64_t value, unsigned size);
    uint64_t (*read_sysreg)(void *opaque, uint32_t reg);
    void (*write_sysreg)(void *opaque, uint32_t reg, uint64_t value);
    void (*semihost)(void *opaque, xlt_cpu_regs *regs);
    void (*hvc)(void *opaque, xlt_cpu_regs *regs, uint32_t imm);
    uint64_t (*cntvct)(void *opaque);
    void (*fatal)(void *opaque, const char *message, int exit_code);
    /* Replaces the built-in -M xlt MMIO map when non-NULL (must outlive the engine). */
    const xlt_mmio_region *mmio_regions;
    unsigned mmio_region_count;
    /* Non-zero: the host owns the GIC; GIC MMIO/IRQ/ICC_* go through the callbacks above. */
    int external_gic;
    /* Optional sparse RAM table (M1.4a). When ram_region_count != 0 it replaces ram/ram_base/
     * ram_size: every guest physical access and instruction fetch is resolved against these
     * windows, so a guest may execute from non-contiguous RAM (e.g. firmware @0x00100000 and
     * DRAM @0x70000000). The table must outlive the engine. */
    const xlt_ram_region *ram_regions;
    unsigned ram_region_count;
    /* M1.5a: the host's generic-timer frequency (QEMU: gt_cntfrq_hz, 24 MHz). When set, the
     * engine reports exactly this CNTFRQ_EL0 and takes CNTPCT/CNTVCT from cntvct(), so every
     * path shares one timebase. NULL keeps the standalone 62.5 MHz model. */
    uint64_t (*cntfrq)(void *opaque);
    /* Opt-in: when non-zero the engine installs the CLI's SIGTERM/SIGINT handler. Zero (a
     * zeroed struct, i.e. every embedded host) installs nothing — QEMU's SIG_IPI is SIGUSR1
     * and it kicks every vCPU thread with it, so a handler here used to halt every engine in
     * the process. */
    int install_signal_handlers;
    /* M1.5c: PSCI CPU_ON/AFFINITY_INFO providers for a host that runs the other vCPUs
     * itself (the QEMU accelerator owns vCPU threads). psci_cpu_on returns a PSCI status
     * (0 = success, negative = PSCI error); psci_affinity_info returns 0 = ON, 1 = OFF,
     * 2 = ON_PENDING. NULL leaves the decision to the engine's cooperative vCPU table
     * (LibXlt::add_vcpu/reset_vcpu), which is how the standalone CLI and tests get SMP. */
    int (*psci_cpu_on)(void *opaque, unsigned cpu, uint64_t entry, uint64_t context);
    int (*psci_affinity_info)(void *opaque, unsigned cpu);
    /* PSCI SYSTEM_OFF (reset == 0) / SYSTEM_RESET (reset != 0) from the engine's own decode.
     * A QEMU accelerator must translate this into qemu_system_shutdown_request(), because
     * halting the vCPU alone leaves the process running. NULL = halt the vCPU. */
    void (*psci_shutdown)(void *opaque, int reset);
    /* M1.5f: GICv3 CPU-interface (ICC_*) delegation for a host that owns the controller.
     * Both return 1 when the host handled the access (icc_read stores the value); 0 lets the
     * engine's local GIC model answer, which is what standalone hosts and the unit tests do.
     * Appended after psci_shutdown so existing initialisers keep their layout. */
    int (*icc_read)(void *opaque, uint32_t reg, uint64_t *value);
    int (*icc_write)(void *opaque, uint32_t reg, uint64_t value);
    /* M1.5f: architected generic-timer delegation (QEMU ARM gt_timer). Return 1 when the
     * host consumed the access; 0 hands it back to the engine's local CNT* model. CNTFRQ /
     * CNTPCT / CNTVCT / CNTVOFF and CNTV_ and CNTP_ all go through here; CNTHP_* is not
     * modelled by the engine and is left to the host's generic sysreg fallback. As with
     * ICC, a delegated access is never mirrored locally, so the host is the single writer.
     * All counters the host answers must share one time base with its gt_timer. */
    int (*timer_read)(void *opaque, uint32_t reg, uint64_t *value);
    int (*timer_write)(void *opaque, uint32_t reg, uint64_t value);
    /* M1.22: cpreg access check, consulted for every guest MRS/MSR before the engine model
     * answers.  Non-zero = the access traps: EC=0x00 at `pc`, nothing is read or written.
     * `el` is the guest's current EL (0..3).  NULL = every register is accessible. */
    int (*sysreg_trap)(void *opaque, uint32_t reg, int is_write, uint64_t pc, int el);
} xlt_host_ops;

typedef uint64_t (*xlt_block_fn)(xlt_cpu_regs *regs, uint64_t sp, uint64_t x0, uint64_t x1,
                                 uint64_t x2, uint64_t x3);

/* creates an engine but does not initialise the JIT; call xlt_engine_init next. */
xlt_engine *xlt_engine_create(const xlt_host_ops *ops);
void xlt_engine_destroy(xlt_engine *engine);
int xlt_engine_init(xlt_engine *engine, char *error, size_t error_size);

xlt_block_fn xlt_engine_get(xlt_engine *engine, uint64_t pc, char *error, size_t error_size);
int xlt_engine_run(xlt_engine *engine, xlt_cpu_regs *regs, uint64_t max_instructions, char *error,
                   size_t error_size);

/* Cooperative SMP: register an additional vCPU (index 1, 2, ...) and run it for a slice.
 * reason: 0 = halted, 1 = slice budget expired, 2 = WFI/WFE stall. */
int xlt_engine_add_vcpu(xlt_engine *engine, xlt_cpu_regs *regs);
/* M1.32al: logical vCPU identity for a host that runs one engine per guest vCPU (the
 * accelerator).  Every such engine has one local vCPU (index 0 for the calls above), but
 * MPIDR_EL1, exception-trace cpu= attribution, TLB epoch tags and GIC routing must use the
 * real guest CPU number: `index` is this engine's guest CPU number and `count` the total
 * number of guest CPUs in the VM (0 is treated as 1).  Applies immediately to already
 * registered vCPUs and to vCPUs created later. */
void xlt_engine_set_vcpu_index(xlt_engine *engine, unsigned index, unsigned count);
/* M1.32be: MPIDR_EL1 mp-affinity override.  The QEMU machine may give a core an mp-affinity
 * that differs from its vCPU index (the SEP runs at cpu_index 2 with mp-affinity 0) and
 * guest code derives per-CPU addresses from MPIDR_EL1.  With an override the engine reports
 * MPIDR_EL1 = 0x80000000 | (affinity & 0xffffff); without one it keeps reporting
 * 0x80000000 | (index & 0xff).  The vCPU index/count stay the routing identity (GIC,
 * exception trace, TLB epoch, GXF).  Applies immediately to already registered vCPUs and to
 * vCPUs created later; clear restores the historical value. */
void xlt_engine_set_mpidr_affinity(xlt_engine *engine, uint64_t affinity);
void xlt_engine_clear_mpidr_affinity(xlt_engine *engine);
int xlt_engine_run_vcpu(xlt_engine *engine, unsigned index, uint64_t max_instructions, int *reason,
                        char *error, size_t error_size);
/* PSCI CPU_ON: reset an AP to a pristine architectural state before its first slice. */
int xlt_engine_reset_vcpu(xlt_engine *engine, unsigned index);
/* PSCI CPU_OFF: stop the calling vCPU at the next block boundary. */
int xlt_engine_stop_vcpu(xlt_engine *engine, unsigned index);

/* M1.27: identification registers supplied by the host's CPU model.  The guest selects its
 * crypto/feature code paths from these, so the accelerator must pass the same values its
 * TCG model exposes.  `regs` holds XLT_ID_REG_COUNT entries in the order of xlt_id_reg. */
enum {
    XLT_ID_AA64ISAR0_EL1 = 0,
    XLT_ID_AA64ISAR1_EL1 = 1,
    XLT_ID_AA64PFR0_EL1 = 2,
    XLT_ID_MIDR_EL1 = 3,
    XLT_ID_REVIDR_EL1 = 4,
    XLT_ID_CTR_EL0 = 5,
    XLT_ID_DCZID_EL0 = 6,
    XLT_ID_AA64PFR1_EL1 = 7,
    XLT_ID_AA64PFR2_EL1 = 8,
    XLT_ID_AA64ISAR2_EL1 = 9,
    XLT_ID_AA64MMFR0_EL1 = 10,
    XLT_ID_AA64MMFR1_EL1 = 11,
    XLT_ID_AA64MMFR2_EL1 = 12,
    XLT_ID_AA64MMFR3_EL1 = 13,
    XLT_ID_AA64ZFR0_EL1 = 14,
    XLT_ID_AA64SMFR0_EL1 = 15,
    XLT_ID_REG_COUNT = 16,
};
/* Copies XLT_ID_REG_COUNT values; n != XLT_ID_REG_COUNT is rejected.  Call before the first
 * run; a later call replaces the values. */
void xlt_engine_set_id_regs(xlt_engine *engine, const uint64_t *regs, unsigned n);
/* M1.28: the kernel's runtime entry pc (KASLR-applied), used as the kernel-text anchor for
 * the *_LINK/*_OFF trace knobs.  0 restores the heuristic anchor. */
void xlt_engine_set_kernel_entry(xlt_engine *engine, uint64_t entry_pc);

/**
 * The kernel anchor (runtime VA of the image entry) the engine settled on, or 0 before it
 * has executed a kernel pc.  Diagnostics/stats only; it lets the host verify the inferred
 * KASLR slide without parsing the image.
 */
uint64_t xlt_engine_kernel_anchor(xlt_engine *engine);

/* M1.32aa: host diagnostics.  xlt_engine_read_sysreg() returns the engine's architectural
 * value for a CP-register key (e.g. 0xc201 ELR_EL1, 0xc200 SPSR_EL1, 0xc290 ESR_EL1,
 * 0xc300 FAR_EL1) and 1 on success.  xlt_engine_read_guest() reads guest memory at a VA
 * through the engine's own page-table walk (current context of the engine's vCPU); returns
 * 1 when all `len` bytes were read.  Both take the engine's current state; the caller must
 * keep the vCPU from running while it uses them (the accelerator holds engine_lock). */
int xlt_engine_read_sysreg(xlt_engine *engine, uint32_t reg, uint64_t *value);
int xlt_engine_read_guest(xlt_engine *engine, uint64_t va, uint8_t *buf, uint32_t len);

void xlt_engine_set_irq(xlt_engine *engine, unsigned intid, int level);
/* M1.2 external GIC: drive one CPU's level-sensitive IRQ (fiq = 0) or FIQ (fiq = 1) line.
 * QEMU owns the controller (xlt_host_ops.external_gic), so the engine only latches the
 * level and takes the exception at the next block boundary, subject to PSTATE.DAIF.  No
 * internal GIC or timer state is touched; in internal-GIC mode the call is a no-op.
 * Cooperative SMP: the line belongs to the vCPU whose slice is current, so raise/lower it
 * for the CPU that QEMU's arm_cpu_set_irq() targeted. */
void xlt_engine_set_irq_level(xlt_engine *engine, int fiq, int level);
/* M1.5a: halt this engine only (AP and SEP share a process) and query its halt state. */
void xlt_engine_request_halt(xlt_engine *engine);
int xlt_engine_halt_requested(const xlt_engine *engine);
/* M1.5a: wake a vCPU whose slice ended on WFI/WFE. A kick never halts the guest. */
void xlt_engine_kick(xlt_engine *engine, unsigned index);
/* M1.6: isolate this process's engines from each other (no shared registry, SEV/TLBI-IS/
 * IC IALLU stay local).  Process-wide and only consulted when an engine is created, so it
 * must be called before the first xlt_engine_create(); a later call is ignored.  This is
 * what lets a host run one engine per vCPU thread under per-vCPU locks. */
void xlt_engine_set_isolated_engines(int isolated);
/* Legacy process-wide halt (CLI SIGTERM/SIGINT and tests); the accelerator never calls it. */
void xlt_request_halt(void);
uint64_t xlt_engine_dispatches(const xlt_engine *engine);
uint64_t xlt_engine_translate_ns(const xlt_engine *engine);
uint64_t xlt_engine_opt_jit_ns(const xlt_engine *engine);
uint64_t xlt_engine_wall_ns(const xlt_engine *engine);

/* M1.32bs: default-off host crash self-diagnosis (XLT_CRASH_DIAG=1).  A host may also label
 * its threads (e.g. "qemu-vcpu" / "qemu-main") so a crash report attributes the right role;
 * the engine itself labels a thread "xlt-vcpu" when it first runs a slice. */
void xlt_crash_diag_install(void);
void xlt_crash_diag_set_thread_role(const char *role);

#ifdef __cplusplus
}
#endif

#endif /* XLT_LIBXLT_C_H */
