// SPDX-License-Identifier: MIT
/*
 * libxlt.h — host-neutral xlt engine interface.
 *
 * The engine core never performs I/O. Guest memory outside the flat RAM window, system
 * registers, semihosting, and PSCI/HVC traps are routed through HostOps callbacks. The CLI
 * installs a process-oriented implementation; the QEMU accelerator installs a Machine/AddressSpace
 * implementation. No QEMU or stdio headers are included here.
 */
#ifndef XLT_LIBXLT_H
#define XLT_LIBXLT_H

#include "xlt.h"

#include <cstdint>
#include <memory>
#include <string>

namespace xlt
{

/* Callbacks used by generated code. All callbacks run on the thread executing the engine. */
struct HostOps {
    void *opaque = nullptr;
    uint8_t *ram = nullptr;
    uint64_t ram_base = 0x40000000ULL;
    uint64_t ram_size = 256ULL * 1024 * 1024;

    /* Optional host-owned MMIO window table. When non-null it replaces the built-in -M xlt
     * device map, so a host (e.g. a QEMU machine) can describe any layout. The table must
     * outlive the engine and every call into translated code. */
    struct MmioRegion {
        uint64_t base;
        uint64_t size;
    };
    const MmioRegion *mmio_regions = nullptr;
    unsigned mmio_region_count = 0;

    /* Optional RAM region table (M1.4a). When non-null it replaces ram/ram_base/ram_size as
     * the engine's view of guest RAM: each entry maps a contiguous guest physical range to a
     * host buffer, so firmware, scratch and DRAM can be sparse and non-contiguous. `exec`
     * marks the regions instructions may be fetched from (data-only windows cannot become
     * a PC). The table must outlive the engine; the legacy single window stays valid when
     * ram_region_count == 0. */
    struct RamRegion {
        uint64_t base = 0;
        uint64_t size = 0;
        uint8_t *host = nullptr;
        /* M1.21: the C ABI view (xlt_ram_region) uses `int` for these two flags, so this
         * struct must too: a `bool` here left `readonly` at offset 25 while the C caller
         * stored it at offset 28 (beside `int`), so every read-only window was silently
         * treated as read/write.  ABI-compatible layout is asserted in libxlt_c.cpp. */
        int exec = 1;
        /* M1.17: read-only window (ROM).  Guest stores go to write_mem() instead of the
         * host bytes, and the inline SoftTLB never publishes a writable entry for it. */
        int readonly = 0;
    };
    const RamRegion *ram_regions = nullptr;
    unsigned ram_region_count = 0;

    /* Host owns the GICv3 (QEMU's GIC). The engine then forwards GICD/GICR MMIO, IRQ lines
     * and ICC_* system registers to the host callbacks instead of modeling them locally.
     * Used by the QEMU accelerator; the CLI/fixture hosts leave it false. */
    bool external_gic = false;

    /* Guest physical access outside the RAM window (MMIO and bus errors). */
    uint64_t (*read_mem)(void *opaque, uint64_t addr, unsigned size) = nullptr;
    void (*write_mem)(void *opaque, uint64_t addr, uint64_t value, unsigned size) = nullptr;

    /* AArch64 system register access, keyed by the raw capstone sysreg encoding. */
    uint64_t (*read_sysreg)(void *opaque, uint32_t reg) = nullptr;
    void (*write_sysreg)(void *opaque, uint32_t reg, uint64_t value) = nullptr;

    /* HLT #0xf000 semihosting. A no-op keeps guest execution going (QEMU P1). */
    void (*semihost)(void *opaque, CpuRegs *regs) = nullptr;

    /* HVC/SMC. QEMU P1 handles PSCI SYSTEM_OFF here and exits the process. */
    void (*hvc)(void *opaque, CpuRegs *regs, uint32_t imm) = nullptr;

    uint64_t (*cntvct)(void *opaque) = nullptr;

    /* M1.5a: the host's generic-timer frequency (QEMU publishes gt_cntfrq_hz, 24 MHz). When
     * set, CNTFRQ_EL0 and the whole CNTPCT/CNTVCT model derive from cntvct() so the guest sees
     * exactly one timebase no matter which path reads the counter (interpreted MRS, JIT
     * trampoline, timer deadline). Standalone hosts leave it null and keep the 62.5 MHz
     * CLOCK_MONOTONIC/16 model unchanged. */
    uint64_t (*cntfrq)(void *opaque) = nullptr;

    /* The host owns process signals. Safe default: QEMU's SIG_IPI is SIGUSR1 and it kicks
     * every vCPU thread with it, so an embedded engine must install nothing. The standalone
     * xlt CLI opts out (sets this false) to turn SIGTERM/SIGINT into a clean guest halt. */
    bool host_owns_signals = true;

    /* Last-resort failure hook. Must not return. */
    void (*fatal)(void *opaque, const char *message, int exit_code) = nullptr;

    /* PSCI 0.2/1.0 (SMC/HVC conduit, M1.5c). The engine decodes the function ID itself and
     * asks the host only for the cross-CPU actions it cannot perform alone:
     *   psci_cpu_on      -> PSCI status (0 = success, else a negative PSCI error code);
     *   psci_affinity_info -> 0 = ON, 1 = OFF, 2 = ON_PENDING.
     * When both are NULL the engine falls back to the LibXlt cooperative vCPU table (standalone
     * hosts and tests); a host that returns NULL for cpu_on still gets a proper NOT_SUPPORTED
     * answer for CPUs the engine cannot start itself. */
    int (*psci_cpu_on)(void *opaque, unsigned cpu, uint64_t entry, uint64_t context) = nullptr;
    int (*psci_affinity_info)(void *opaque, unsigned cpu) = nullptr;
    /* PSCI SYSTEM_OFF (reset == 0) / SYSTEM_RESET (reset != 0) answered by the engine's own
     * decoder.  The engine cannot power a machine down by halting the vCPU: a host that owns
     * the process (the QEMU accelerator) must request the shutdown from inside this callback.
     * NULL keeps the historical behaviour of halting the vCPU. */
    void (*psci_shutdown)(void *opaque, int reset) = nullptr;

    /* M1.5f: GICv3 CPU-interface delegation. A host that owns the controller (QEMU's gicv3)
     * must own the ICC_* state too: its cpreg write handlers are what let gicv3 assert the
     * parent IRQ line. `icc_read` writes the value and returns true when it handled the
     * access; `icc_write` returns true when it consumed it. A false return keeps the
     * engine's local model, so a partial delegation still works and standalone hosts (the
     * CLI, the P1 fixture, the unit tests) keep the bit-identical internal GIC. */
    bool (*icc_read)(void *opaque, uint32_t reg, uint64_t *value) = nullptr;
    bool (*icc_write)(void *opaque, uint32_t reg, uint64_t value) = nullptr;

    /* M1.5f: architected generic-timer delegation. A host that owns QEMU's ARM gt_timer must
     * own the timer registers too, or its cpreg write handlers never see the guest deadline
     * and PPI27 is never raised. Both callbacks receive the engine's sysreg key and the raw
     * register value (TVAL stays a signed tick delta for the host to convert), and return
     * true when they consumed the access; false keeps the engine's local CNT* model, so
     * standalone hosts (CLI, P1 fixture, unit tests) stay bit-identical.
     *
     * Time base contract: CNTFRQ_EL0 / CNTPCT_EL0 / CNTVCT_EL0 / CNTVOFF_EL2 must all be
     * answered from the same counter the host's gt_timer compares deadlines against. The
     * engine then never applies its zero-based clock to a delegated read, so a CVAL the
     * guest writes means the same instant to both sides (no constant offset). */
    bool (*timer_read)(void *opaque, uint32_t reg, uint64_t *value) = nullptr;
    bool (*timer_write)(void *opaque, uint32_t reg, uint64_t value) = nullptr;

    /* M1.22: the host's cpreg access check, consulted for *every* guest MRS/MSR before the
     * engine's model answers (the engine's own sysreg table has no access rules).  A non-zero
     * return means the access must trap: the engine raises EC=0x00 at `pc` with ELR=pc, IL=1,
     * does not perform the access and does not write the destination register.  `el` is the
     * guest's current EL (0..3); a host that owns the cpreg table (the QEMU accelerator)
     * evaluates cp_access_ok()/accessfn with it, so an EL0 read of SCTLR_EL1 or an EL1 read
     * of HCR_EL2 traps like TCG instead of being answered with a value.  NULL keeps the
     * historical "every register is readable" behaviour. */
    int (*sysreg_trap)(void *opaque, uint32_t reg, int is_write, uint64_t pc, int el) = nullptr;

    /* The kernel's runtime entry pc (the boot loader's kernel entry after the KASLR slide).
     * The engine uses it as the kernel-text anchor for the XLT_INSN_TRACE_LINK window and the
     * XLT_LAST_PCS_AFTER_OFF knob: the slide is then entry_pc - 0xfffffe000951c000 (the
     * kernelcache LC_UNIXTHREAD entry in link space), so a trace window can be expressed as a
     * stable kernelcache link address.  0 keeps the heuristic anchor (first pc in the kernel
     * half), which the SEP's own high mapping can corrupt. */
    uint64_t kernel_entry_pc = 0;
};

/* Install the process-wide callback table used by JIT-generated code. The table must outlive
 * every LibXlt instance and every call into a translated block. */
void set_host_ops(const HostOps *ops);
const HostOps *host_ops();

/* Signal-safe halt request for the standalone CLI (SIGTERM/SIGINT) and for tests. The
 * accelerator never calls it, and engines in embedded mode never install a handler. */
constexpr uint64_t kDiagHaltExitCode = 70;
void request_halt();
bool halt_requested();

/* Generated-code entry points; these dispatch through the installed HostOps. */
extern "C" {
uint64_t xlt_host_read(uint64_t addr, uint64_t size, uint64_t pc);
uint64_t xlt_host_write(uint64_t addr, uint64_t value, uint64_t size, uint64_t pc);
/* Compile-time instruction-word probe: device windows only, never raises a guest fault. */
uint64_t xlt_host_probe_read(uint64_t addr, uint64_t size);
/* M1.4a: region-aware guest RAM resolution (any region of the host's RAM table). */
bool p2_ram_read(uint64_t addr, unsigned size, uint64_t *value);
bool p2_ram_write(uint64_t addr, unsigned size, uint64_t value);
bool p2_ram_window(uint64_t addr, unsigned size, const uint8_t **host_out);
/* Non-zero when a flat-block host access recorded a guest data abort; the block must exit. */
uint32_t xlt_flat_faulted(void);
uint64_t xlt_sysreg_read(uint32_t reg, uint64_t pc);
void xlt_sysreg_write(uint32_t reg, uint64_t value, uint64_t pc);
/* Non-zero when the last trampoline access trapped (the block must exit without storing). */
uint32_t xlt_sysreg_trapped();
void xlt_fpsr_or(uint32_t value);
void xlt_pstate_write(uint32_t pstate, uint64_t immediate);
/* Returns the guest PC to resume at: pc+4 for a consumed trap, or the GENTER/GEXIT
 * target for Apple hypercalls. */
uint64_t xlt_hvc(CpuRegs *regs, uint64_t imm, uint64_t pc);
void xlt_semihost(CpuRegs *regs);
uint64_t xlt_cntvct();
void xlt_bad_mem(uint64_t addr, uint64_t size);
void xlt_unsupported(uint64_t pc, uint64_t insn);
/* AT address translation needs the guest walker/PAR_EL1, which only the P2 engine owns. */
void xlt_at_unsupported(uint64_t pc, uint64_t at_op);
void xlt_lse_unsupported(uint64_t pc, uint64_t insn);
void xlt_lse_align_fault(uint64_t pc, uint64_t addr, uint32_t size);
uint32_t xlt_mmu_slow_ld(uint64_t addr, uint32_t size, uint64_t pc, uint64_t *out_val);
void xlt_vecld_shadow_check(CpuRegs *regs, uint64_t pc, uint64_t addr, uint64_t meta,
                            uint64_t r12, uint64_t r13);
uint32_t xlt_mmu_slow_st(uint64_t addr, uint64_t val, uint32_t size, uint64_t pc);
/* M1.32cg (t171): host-atomic guest LSE read-modify-write; returns 1 on a guest fault. */
uint32_t xlt_lse_atomic_rmw(uint64_t addr, uint32_t size, uint32_t op, uint32_t order,
                            uint64_t src, uint64_t pc, uint64_t *out_old);
uint32_t xlt_lse_atomic_cas(uint64_t addr, uint32_t size, uint32_t order, uint64_t cmp,
                            uint64_t newv, uint64_t pc, uint64_t *out_old);
uint32_t xlt_lse_atomic_casp(uint64_t addr, uint32_t size, uint32_t order, uint64_t cmp_lo,
                             uint64_t cmp_hi, uint64_t new_lo, uint64_t new_hi, uint64_t pc,
                             uint64_t *out_lo, uint64_t *out_hi);
void xlt_record_sync_fault(uint32_t ec, uint32_t iss, uint64_t elr, uint64_t far, uint32_t set_far);
void xlt_record_align_fault(uint64_t pc, uint64_t addr, uint32_t is_write);
void xlt_request_p2_step();
void xlt_tlbi();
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

/* P3.2/P3.3 keyed code-cache, Inline SoftTLB & ORC ResourceTracker telemetry. */
struct CodeCacheStats {
    uint64_t lookups = 0;
    uint64_t l1_hits = 0;
    uint64_t l2_hits = 0;
    uint64_t misses = 0;
    uint64_t recompiles = 0;
    uint64_t tier_promotions = 0;
    uint64_t page_splits = 0;
    uint64_t epoch_flushes = 0;
    uint64_t modules_reclaimed = 0;
    uint64_t live_modules = 0;
    uint64_t p2_steps = 0;
    uint64_t sync_faults = 0;
    uint64_t softtlb_hits = 0;
    uint64_t softtlb_misses = 0;
    uint64_t softtlb_fills = 0;
    uint64_t softtlb_flushes = 0;
    uint64_t ptw_walks = 0;
    uint64_t chained_hops = 0;
    uint64_t chain_misses = 0;
    uint64_t chain_flushes = 0;
    uint64_t tier0_blocks = 0;
    uint64_t disk_cache_hits = 0;
    uint64_t disk_cache_writes = 0;
    /* WP0 P3 diagnostics (populated only when XLT_CACHE_STATS=1). */
    uint64_t ic_iallu_bumps = 0;
    uint64_t verify_calls = 0;
    uint64_t verify_fails = 0;
    uint64_t full_page_hashes = 0;
    uint64_t code_fp_calls = 0;
    uint64_t compiled_direct = 0;
    uint64_t compiled_vecld_mini = 0;
    uint64_t compiled_vecld_llvm = 0;
    uint64_t compiled_other_mini = 0;
    uint64_t compiled_other_llvm = 0;
    uint64_t exec_direct = 0;
    uint64_t exec_vecld_fb = 0;
    uint64_t exec_other_fb = 0;
    /* B2 shared direct_jit code pool hits (cross-vCPU reuse, zero recompile). */
    uint64_t shared_direct_hits = 0;
};

/* Cooperative SMP scheduling: one host thread round-robins N guest CPUs. */
enum SliceReason : int {
    kSliceHalted = 0, /* the vCPU halted (or PSCI CPU_OFF parked it) */
    kSliceBudget = 1, /* the instruction budget for this slice expired */
    kSliceWfi = 2,    /* WFI with no pending IRQ: the vCPU is idle (PC is re-executed) */
    kSliceOff = 3,    /* PSCI CPU_OFF: the vCPU is powered down */
    kSliceWfe = 4,    /* WFE yield (TCG EXCP_YIELD): PC already advanced, just hand back */
};

/* A host-neutral translation engine over one flat guest RAM window. */
/* M1.27: last-PC ring (XLT_LAST_PCS): the interpreter and the JIT block prologue record
 * (pc, instruction word, vCPU); a fatal dump or the host calls xlt_last_pcs_dump(). */
extern "C" void xlt_last_pcs_record(uint64_t pc, uint32_t word);
extern "C" void xlt_last_pcs_set_vcpu(unsigned vcpu);
extern "C" void xlt_last_pcs_dump();
/* M1.32aa: dump only the newest `last_n` entries of one vCPU's ring (0 = all). */
extern "C" void xlt_last_pcs_dump_vcpu(unsigned vcpu, unsigned last_n);
extern "C" void xlt_last_pcs_flush();
extern "C" void xlt_last_pcs_install_signal_flush();

class LibXlt
{
  public:
    explicit LibXlt(const HostOps &ops);
    ~LibXlt();
    LibXlt(const LibXlt &) = delete;
    LibXlt &operator=(const LibXlt &) = delete;

    /* Initialise the JIT and publish the host callback table. */
    bool init(std::string *error);

    /* Translate the region at pc and return its entry point. */
    BlockFn get(uint64_t pc, uint64_t *instruction_count, std::string *error);

    /* Execute blocks from regs->pc until halted or the instruction budget is reached.
     * Returns 0 on success, -1 on an engine error (error is set). */
    int run(CpuRegs *regs, uint64_t max_instructions, bool trace, Stats *stats, std::string *error);

    /* Cooperative SMP: register a guest CPU; returns its index or -1. The regs pointer must
     * stay valid for the lifetime of the engine. */
    int add_vcpu(CpuRegs *regs);

    /* M1.32al: logical vCPU identity for a host that runs one LibXlt per guest vCPU (the
     * QEMU accelerator).  Every such engine has a single local vCPU (local index 0) but
     * must report the real guest CPU number: MPIDR_EL1, exception-trace attribution, the
     * TLB epoch tag and GIC routing all read the logical identity.  `index` is the guest
     * CPU number of this engine's first local vCPU, `count` the number of guest CPUs in
     * the VM (0 is treated as 1).  Applies to existing and later-created vCPU engines;
     * without this call the local vCPU table index/count is used, as before. */
    void set_vcpu_index(unsigned index, unsigned count);

    /* M1.32be: MPIDR_EL1 mp-affinity override.  The QEMU machine may give a core an
     * mp-affinity that differs from its vCPU index (the SEP runs at cpu_index 2 with
     * mp-affinity 0), and guest code derives per-CPU addresses from MPIDR_EL1.  With an
     * override the engine reports MPIDR_EL1 = 0x80000000 | (affinity & 0xffffff) on every
     * vCPU engine (existing and later-created); without one it keeps the historical
     * 0x80000000 | (cpu_index & 0xff).  The logical vCPU index/count stay the routing
     * identity (GIC, exception trace, TLB epoch, GXF), so the override does not move
     * which redistributor or interrupt the core owns.  clear_mpidr_affinity() restores
     * the historical behaviour. */
    void set_mpidr_affinity(uint64_t affinity);
    void clear_mpidr_affinity();

    /* Run one vCPU for at most `budget` instructions. Returns 0 and sets *reason on a normal
     * slice end (halt/budget/wfi), -1 on an engine error with error set. */
    int run_vcpu(std::size_t index, uint64_t budget, int *reason, std::string *error);

    /* Drive this engine's external IRQ/FIQ line (fiq=0/1).  The engine latches the level and
     * takes the exception at the next block boundary subject to PSTATE.DAIF (external-GIC mode). */
    void set_irq_level(bool fiq, bool level);

    /* M1.27: identification registers supplied by the host's CPU model (XLT_ID_* order:
     * ISAR0, ISAR1, PFR0, MIDR, REVIDR, CTR_EL0, DCZID_EL0).  Applied to every vCPU engine
     * that exists now or is created later; a later call replaces the values. */
    void set_id_regs(const uint64_t *regs, unsigned n);
    void set_kernel_entry(uint64_t pc);
    /* M1.22: the kernel anchor (runtime VA of the image entry) the engine settled on, or 0
     * before it has seen a kernel pc.  Diagnostics only. */
    uint64_t kernel_anchor() const;
    /* M1.32aa: host diagnostics on one vCPU engine.  sysreg_read returns the engine's
     * architectural value for a CP-register key (e.g. 0xc201 ELR_EL1, 0xc200 SPSR_EL1,
     * 0xc290 ESR_EL1, 0xc300 FAR_EL1); read_guest_bytes walks the guest page tables under
     * that vCPU's current context; read_guest_cstring stops at NUL or max-1 bytes. */
    bool sysreg_read(std::size_t vcpu, uint32_t reg, uint64_t *value) const;
    bool read_guest_bytes(std::size_t vcpu, uint64_t va, uint8_t *buf, unsigned n) const;
    bool read_guest_cstring(std::size_t vcpu, uint64_t va, std::string *out,
                            unsigned max = 256) const;
    /* M1.27: dump the XLT_LAST_PCS ring (also done automatically on a fatal exception). */
    void last_pcs_dump();

    /* Deliver a level-sensitive INTID to every vCPU (each one's GIC filters by routing). */
    void set_irq_all(unsigned intid, bool level);
    void inject_sgi(std::size_t index, unsigned intid);
    int reset_vcpu(std::size_t index);
    int stop_vcpu(std::size_t index);
    std::size_t vcpu_count() const;

    /* M1.5a: per-engine halt. Stops this engine's vCPUs at their next block boundary without
     * touching any other engine in the process (AP and SEP run in one QEMU process) and
     * without setting the process-wide diagnostic flag the CLI uses. */
    void request_halt();
    bool halt_requested() const;

    /* Wake a vCPU that ended its slice on WFI/WFE so the host can re-run it. A kick is not a
     * halt: the guest stays runnable and its halted flag is left alone. */
    void kick(std::size_t index);

    const Stats &stats() const;
    const CodeCacheStats &cache_stats() const;
    uint64_t wall_ns() const;
    uint64_t translate_ns() const;
    uint64_t opt_jit_ns() const;
    uint64_t dispatches() const;

  private:
    int run_impl(std::size_t vcpu_index, CpuRegs *regs, uint64_t max_instructions, bool trace,
                 Stats *stats, std::string *error, int *slice_reason);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace xlt

#endif /* XLT_LIBXLT_H */
