// SPDX-License-Identifier: MIT
/*
 * p2.h — stage-1 MMU and synchronous exception support for the P2 engine.
 *
 * This is deliberately a separate execution path from the flat JIT used by M1: when
 * SCTLR_EL1.M is set the engine interprets guest instructions using the same neutral decoder and
 * routes every fetch and data access through the page-table walker. Flat-RAM blocks keep using the
 * JIT and are entered again as soon as M is cleared.
 */
#ifndef XLT_P2_H
#define XLT_P2_H

#include "exclusive.h"
#include "libxlt.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace xlt
{

enum class JitExitReason : uint8_t {
    kNormal = 0,
    kSyncFault = 1,
    kStepInP2 = 2,
};

/* P3.3 3-table Inline SoftTLB (indexed by mmu_mode - 1: 0=El1Pan0, 1=El1Pan1, 2=El0).
 * Every entry is 32 bytes (2 entries per 64B cache line) and carries the tlb_epoch at fill time
 * so TLBI / SCTLR / TTBR / TCR / MAIR invalidation is O(1) (tlb_epoch++ with zero memset). */
constexpr uint32_t kSoftTlbBits = 13;
constexpr uint32_t kSoftTlbEntries = 1u << kSoftTlbBits;
constexpr uint64_t kSoftTlbMask = kSoftTlbEntries - 1;
constexpr uint64_t kSoftTlbInvalid = 1ULL; /* low bit 1 never matches a 4 KiB aligned va_page */
/* Tag layout: bits 47:0 hold the page-aligned VA (the 48-bit VA space the guests use),
 * bits 63:48 the ASID of the TTBR half that owns the translation.  Kernel VAs are
 * sign-extended to 64 bits, so the bits above 47 are implied by the VA's own sign bit
 * and must be masked off before they reach the tag.  A 52-bit-VA (LVA) guest has no room
 * for the ASID above the page number and keeps using the slow path. */
constexpr unsigned kSoftTlbVaBits = 48;
constexpr uint64_t kSoftTlbVaMask = (1ULL << kSoftTlbVaBits) - 1ULL;
constexpr unsigned kSoftTlbAsidShift = 48;

struct alignas(32) JitTlbEntry {
    uint64_t tag_r = kSoftTlbInvalid;
    uint64_t tag_w = kSoftTlbInvalid;
    int64_t addend = 0;
    uint64_t gen = 0;
};
static_assert(sizeof(JitTlbEntry) == 32, "JitTlbEntry must be 32 bytes for shift-indexed GEP");
static_assert(std::is_standard_layout<JitTlbEntry>::value, "JIT computes offsets on JitTlbEntry");

namespace hwmmu
{
class KvmVcpu;
}

struct JitChainState;

struct JitTlbState {
    JitTlbEntry tables[3][kSoftTlbEntries];
    uint64_t tlb_epoch = 1;
    uint64_t tlb_hits = 0;    /* populated when XLT_CACHE_STATS=1 */
    uint64_t tlb_misses = 0;  /* slow-path data accesses */
    uint64_t tlb_fills = 0;   /* RAM entries inserted into Inline SoftTLB */
    uint64_t tlb_flushes = 0; /* O(1) tlb_epoch increments */
    uint64_t tlb_selective = 0; /* per-VA/ASID slot drops (TLBI VAE1/ASIDE1) */
    uint64_t asid_shift = 0;    /* low-half (TTBR0) ASID << 52, for the JIT tag probe */
    uint64_t asid_shift_hi = 0; /* high-half (TTBR1) ASID << 52 */
    uint64_t ptw_walks = 0;   /* multi-level stage-1 page-table walks in P2Engine::translate() */
    /* M1.22b: bumped by every TLBI (full or selective) that may have observed changed guest
     * code bytes.  The JIT dispatcher compares it against its last-seen value and then flushes
     * the direct-chain table and the persistent-cache page digests, so a stale block can never
     * be reached through the chain fast path.  (The block cache itself is keyed by the
     * dispatcher's code fingerprint, which detects the content change directly.) */
    uint64_t code_gen = 0;
    /* Split epoch for TTBR1 (high-half kernel VA) so TTBR0 ASID base collisions and
     * TLBI ASIDE1 on user ASIDs only retire TTBR0 entries while keeping kernel SoftTLB hot. */
    uint64_t tlb_epoch_hi = 1;
    /* Separate EL0 SoftTLB epochs (tables[2], mmu_mode==3) so EL1 SPRR_PERM toggles
     * never invalidate EL0 SoftTLB entries and vice versa. Low 4 bits of each epoch
     * carry the active per-EL SPRR permission slot (0..14; 15 reserved for remote bump). */
    uint64_t tlb_epoch_el0 = 1;
    uint64_t tlb_epoch_el0_hi = 1;
    /* Pointer to the active banked SP mirror (sp_el0 / sp_el1 / gxf SP_GL11) in P2Engine::Impl
     * so direct_jit can mirror SP writes inline in 4 instructions instead of calling p2_sp_write(). */
    uint64_t *active_sp_slot = nullptr;
    /* B1: per-vCPU chain state pointer accessed via [RBX + disp32] in PIC direct_jit code. */
    JitChainState *chain_state = nullptr;
    /* A1: pointer to global xlt_excl_line_mask accessed via [RBX + disp32] to save 10B movabs/store. */
    const uint64_t *excl_line_mask_ptr = nullptr;
    /* WP-C3 (C1a): cached FPCR mirror updated on MSR FPCR / reset so direct_jit loads
     * SLOT_FPCR in 1 instruction via [RBX + disp32] instead of calling xlt_sysreg_read(0xda20). */
    uint32_t cached_fpcr = 0;
    uint32_t cached_fpcr_pad = 0;
};
static_assert(std::is_standard_layout<JitTlbState>::value, "JIT computes offsets on JitTlbState");
static_assert(offsetof(JitTlbState, tables) == 0, "JitTlbState::tables must be at offset 0 for RBX PIC addressing");

/* P3.4 direct block-chaining tail-call table (2-way set associative, same 512 KiB total).
 * Hot translated blocks probe bucket slots[2*(((next_pc >> 2) ^ (next_pc >> 16)) &
 * kChainBucketMask)] and match (key_va == next_pc && key_epoch == active_epoch_mode) in either
 * way before executing a `musttail` indirect jump directly into the target block without
 * returning to the C++ dispatcher.  Two ways keep both the kernel and user mappings of a hot
 * PC in the same bucket instead of evicting each other on every mode switch.
 * Any epoch, TLB, IC, or privilege/mode change increments active_epoch_mode for O(1) flush. */
constexpr uint32_t kChainBucketBits = 13;
constexpr uint32_t kChainBuckets = 1u << kChainBucketBits;
constexpr uint64_t kChainBucketMask = kChainBuckets - 1;
constexpr uint32_t kChainEntries = kChainBuckets * 2u;
constexpr uint64_t kChainInvalidVa = 1ULL; /* odd sentinel never matches a 4-byte aligned PC */
/* Non-zero sentinel stored into active_epoch_mode to force a chain miss on a remote vCPU.
 * Must never equal 0 (the key_epoch of an unpatched direct edge / invalidated entry) nor
 * any value produced by encode_chain_epoch(). */
constexpr uint64_t kChainForceInvalidEpoch = 0x9E3779B97F4A7C15ULL;

struct alignas(32) JitChainEntry {
    uint64_t key_va = kChainInvalidVa;
    uint64_t key_epoch = 0;
    BlockFn fn = nullptr;
    uint64_t insns = 0;
};
static_assert(sizeof(JitChainEntry) == 32, "JitChainEntry must be 32 bytes for shift-indexed GEP");
static_assert(std::is_standard_layout<JitChainEntry>::value, "JIT computes offsets on JitChainEntry");

/* WP-C2a: tag direct_jit fast_code entries with bit 0 = 1 inside JitChainEntry::fn so direct
 * chain hops touch a single 32B cache line instead of probing a separate 128 KiB fast_slots[]. */
inline BlockFn encode_chain_fast_fn(void *fast_fn)
{
    return reinterpret_cast<BlockFn>(reinterpret_cast<uintptr_t>(fast_fn) | 1ULL);
}

/* P3.5/t249 self-contained direct patchable jump slot embedded in each compiled object's
 * own .data section (RIP-relative, position-independent, zero pool limit across restarts). */
struct alignas(32) JitDirectEdge {
    uint64_t key_epoch = 0;
    uint64_t expected_va = kChainInvalidVa;
    BlockFn fn = nullptr;
    uint64_t insns = 0;
};
static_assert(sizeof(JitDirectEdge) == 32, "JitDirectEdge must be 32 bytes");
static_assert(std::is_standard_layout<JitDirectEdge>::value, "JIT computes offsets on JitDirectEdge");

/* Registry of patched JitDirectEdge slots (one per engine, owned by LibXlt::Impl) so a
 * selective TLBI can retire only the direct edges of the affected VA page instead of
 * bumping the global chain epoch.  Key_epoch is the only field the chain probe reads
 * before the hit path, so clearing it makes the edge miss and re-patch through the
 * dispatcher; expected_va is immutable once the edge has been added. */
struct JitDirectEdgeRegistry {
    /* Sharded by page (page & (kShards - 1)): the dispatcher adds an edge on every
     * direct-edge miss while peer vCPUs selectively retire ranges; a single global lock
     * plus a global unordered_set made repeated add() calls the hottest registry cost.
     * Duplicates are detected by a short linear scan of the page's own edge vector. */
    static constexpr size_t kShards = 64;
    struct Shard {
        std::mutex mu;
        std::unordered_map<uint64_t, std::vector<JitDirectEdge *>> by_page;
    };
    std::unique_ptr<Shard[]> shards{new Shard[kShards]};
    void add(JitDirectEdge *edge);
    void invalidate_range(uint64_t base, uint64_t end);
    void clear();
};

struct alignas(64) JitChainState {
    uint64_t active_epoch_mode = 0;
    uint64_t budget = 0;
    uint64_t chained_hops = 0;
    uint64_t chained_insns = 0;
    uint64_t chain_misses = 0;
    JitDirectEdge *pending_patch_edge = nullptr;
    JitDirectEdgeRegistry *direct_edges = nullptr;
    uint64_t active_epoch_mode_high = 0;
    JitChainEntry slots[kChainEntries];
    /* WP0 diagnostic counters (populated only when XLT_CHAIN_MISS_STATS=1):
     * 0=direct_RET, 1=direct_BR, 2=direct_BLR, 3=direct_static_xpage,
     * 4=direct_static_same, 5=lift_direct_edge, 6=lift_indirect. */
    uint64_t chain_miss_kind[7] = {};
};
static_assert(std::is_standard_layout<JitChainState>::value, "JIT computes offsets on JitChainState");

class P2Engine
{
  public:
    P2Engine(const HostOps *host, CpuRegs *regs, JitTlbState *soft_tlb = nullptr);
    ~P2Engine();
    P2Engine(const P2Engine &) = delete;
    P2Engine &operator=(const P2Engine &) = delete;

    bool enabled() const;
    bool p2_forced() const;
    void activate();
    /* M1.17 diagnostics (off by default): XLT_P2_AFTER_PC_OFF switches execution to the
     * interpreter at VBAR + offset; XLT_WATCH_REG=<n> traces every write to x[n] while the
     * interpreter runs (ring-free: the first writes are the interesting ones). */
    void set_p2_forced(bool forced);
    void set_watch_reg(int reg);
    int watch_reg() const;
    /* Guest PSTATE (M1.22): EL/DAIF as the engine models them; useful to assert world switches. */
    uint32_t pstate() const;
    uint32_t hwmmu_dbg_ext() const;
    uint64_t hwmmu_dbg_irq_seq() const;
    bool mmu_on() const;
    bool jit_mmu_enabled() const;
    uint8_t mmu_mode() const;
    uint64_t code_epoch() const;
    uint64_t ic_verify_gen() const;
    void bump_code_epoch();
    void register_compiled_page(uint64_t va_page, uint64_t pa_page);
    bool ic_ivau(uint64_t va);
    bool ic_ivau_at(uint64_t va, uint64_t pa_page);
    bool ic_iallu();
    bool has_pending_invalid_pages() const;
    void take_pending_invalid_pages(std::vector<std::pair<uint64_t, uint64_t>> *out);
    bool has_pending_chain_inval_ranges() const;
    void take_pending_chain_inval_ranges(std::vector<std::pair<uint64_t, uint64_t>> *out);
    void invalidate_chain_va_range(uint64_t base, uint64_t end);
    /* Notify the host-JIT chain table's page bloom when a chain slot is filled, so
     * selective TLBI of data pages with no compiled host chain entries can skip the
     * 2048-PC bucket probe. */
    void note_host_chain_va(uint64_t va);
    void tlbi();
    /* Stage 2A-1 selective invalidation (TLBI VAE1/VALE1/ASIDE1). */
    uint64_t tlb_flushes() const;
    uint64_t tlb_selective() const;
    void tlbi_va(uint64_t va, uint64_t asid, bool all_asids);
    void tlbi_asid(uint64_t asid);
    void tlbi_range(uint64_t range_descriptor, uint64_t asid, bool all_asids);
    void tlbi_op(uint32_t raw);
    void tlbi_op_operand(uint32_t raw, uint64_t operand);
    void set_chain_state(JitChainState *chain_state);
    JitTlbState *soft_tlb() const;
    /* M9.1: bind KVM hardware MMU vCPU for shadow TLBI forwarding & sysreg sync. */
    void set_hwmmu_vcpu(hwmmu::KvmVcpu *vcpu);
    hwmmu::KvmVcpu *hwmmu_vcpu() const;
    void sync_hwmmu_state() const;
    void apply_hwmmu_timer_cval(uint64_t cval);
    void sync_hwmmu_active_sp();
    void set_hwmmu_pstate(uint32_t pstate);
    void import_hwmmu_state(const void *ctrl_raw);
    void import_hwmmu_excl(uint64_t va, uint32_t size, uint64_t val);
    void set_hwmmu_event_flag(bool v);
    void set_hwmmu_par_el1(uint64_t v);
    void sync_remote_invalidations();
    void wait_remote_shadow_acks();
    bool take_remote_bcast_pending();
    void ic_iallu_broadcast();
    void request_remote_tlbi();
    void request_remote_tlbi_va(uint64_t va, uint64_t asid, bool all_asids, unsigned page_shift);
    void request_remote_tlbi_asid(uint64_t asid);
    void request_remote_tlbi_range(uint64_t range_descriptor, uint64_t asid, bool all_asids);
    void request_remote_ic();
    void request_remote_ic_va(uint64_t va_page, uint64_t pa_page);
    bool remote_bloom_test(uint64_t page) const;
    bool remote_pa_bloom_test(uint64_t page) const;

    /* MMU-aware helpers used by the JIT path while SCTLR_EL1.M=1. */
    bool mmu_read(uint64_t address, unsigned size, uint64_t pc, uint64_t *value);
    bool mmu_write(uint64_t address, unsigned size, uint64_t pc, uint64_t value);
    bool mmu_fetch(uint64_t pc, uint32_t *word);
    uint64_t epoch() const;
    uint64_t chain_epoch() const;
    /* Address-space generation token (TTBR0/TTBR1 ASID + per-space invalidation gen). */
    uint64_t chain_space_token(uint64_t va, uint8_t mode = 3) const;
    void chain_space_debug(uint64_t va, uint64_t *base, uint64_t *asid, uint32_t *gen,
                           uint16_t *asid_gen, uint64_t *bumps) const;

    /* P3.1 JIT-MMU safety net: slow-path translation that records a pending fault instead of
     * mutating architectural exception state mid-block, plus exact fault/step handoff. */
    bool mmu_slow_read(uint64_t address, unsigned size, uint64_t pc, uint64_t *value);
    bool mmu_slow_write(uint64_t address, unsigned size, uint64_t pc, uint64_t value);
    /* M1.32cg (t171): cross-vCPU atomic LSE helpers (JIT slow path, g_engine-bound). */
    bool lse_atomic_rmw(uint64_t address, unsigned size, unsigned op, unsigned order,
                        uint64_t src, uint64_t pc, uint64_t *old_out);
    bool lse_atomic_cas(uint64_t address, unsigned size, unsigned order, uint64_t cmp,
                        uint64_t newv, uint64_t pc, uint64_t *old_out, uint32_t *wrote_out);
    bool lse_atomic_casp(uint64_t address, unsigned size, unsigned order, uint64_t cmp_lo,
                         uint64_t cmp_hi, uint64_t new_lo, uint64_t new_hi, uint64_t pc,
                         uint64_t *old_lo_out, uint64_t *old_hi_out, uint32_t *wrote_out);
    bool mmu_translate_fetch(uint64_t pc, uint64_t *pa, uint32_t *fsc);
    bool read_phys_u32(uint64_t pa, uint32_t *word) const;
    /* M1.4a region-aware RAM access (any region, no GIC/device side effects). */
    bool ram_read(uint64_t addr, unsigned size, uint64_t *value) const;
    bool ram_write(uint64_t addr, unsigned size, uint64_t value);
    bool ram_window_ptr(uint64_t addr, unsigned size, const uint8_t **host_out) const;
    void deliver_insn_abort(uint64_t pc, uint32_t fsc);

    JitExitReason exit_reason() const;
    void clear_exit_reason();
    /* XLT_SYSREG_TRACE_PC_START/END: the JIT dispatcher notes the block PC so MRS/MSR
     * tracing can report a useful address for compiled code too. */
    void note_block_pc(uint64_t pc);
    /* WP-C3: inline-accessible hot dispatch pointers so LibXlt::run_impl skips 10+ cross-TU
     * diagnostic/state calls per block dispatch when no trace/dump/watch hooks are armed. */
    struct DispatchFastHooks {
        uint64_t *cur_pc = nullptr;
        uint64_t *block_pc_hint = nullptr;
        uint64_t *kernel_anchor = nullptr;
        JitExitReason *exit_reason = nullptr;
        bool fast_eligible = false;
    };
    DispatchFastHooks fast_dispatch_hooks() const;
    /* M1.27: XLT_CALL_TRACE — record a bl/blr/blraa call site and print its result when the
     * return address is reached (both no-ops unless the knob is on). */
    /* XLT_DUMP_AT_PC as a runtime VA for block splitting (0 when unset). */
    uint64_t dump_split_va() const;
    /* XLT_DUMP_AT_PC set: route the whole run through the interpreter (step_one), where
     * maybe_dump (and the kernel anchor) always fire, instead of the batched JIT path. */
    bool force_interp_for_dump() const;

    void call_trace_arm(uint64_t pc, uint64_t target);
    void call_trace_check(uint64_t pc);
    /* M1.29: XLT_STORE_TRACE — debug-only guest store trace (JIT hook + interpreter). */
    void store_trace(uint64_t pc, uint64_t addr, unsigned size, uint64_t value);
    void set_kernel_entry(uint64_t pc);
    /* M1.22 diagnostics: record one JIT block transition (pc -> successor). */
    void note_dispatch(uint64_t pc, uint64_t next);
    /* XLT_DUMP_AT_PC check at the JIT dispatch (before the block executes). */
    void note_dump_pc(uint64_t pc);
    /* XLT_INSN_TRACE_PC_OFF window (pc & 0x3fff): the JIT dispatch asks these to run a
     * window block through the interpreter, which is the only place the per-instruction
     * trace exists (the trace inside step_one is a no-op for JIT blocks). */
    bool insn_trace_window(uint64_t pc) const;
    bool regs_trace_window(uint64_t pc) const;
    /* XLT_REGS_TRACE window bounds as runtime VAs (~0 when unset/anchor unknown). */
    uint64_t regs_split_lo() const;
    uint64_t regs_split_hi() const;
    uint64_t kernel_anchor() const;
    bool insn_trace_off_active() const;
    bool insn_trace_off_in_window(uint64_t pc) const;
    void request_p2_step();
    void shadow_check_vecld(CpuRegs *regs, uint64_t pc, uint64_t addr, uint64_t meta,
                            uint64_t r12, uint64_t r13);
    void record_sync_fault(uint32_t ec, uint32_t iss, uint64_t elr, uint64_t far, bool set_far);
    void record_align_fault(uint64_t pc, uint64_t addr, bool is_write);
    void commit_pending_fault();
    int step_one(std::string *error);
    int step_block(uint64_t max_steps, uint64_t *executed, std::string *error);

    bool has_illegal_state() const;
    bool poll_irq(bool check_timer = true);

    /* Cooperative SMP support (single host thread, N guest CPUs).
     * make_current() rebinds the process-wide trampoline target (g_engine) before a slice
     * executes; the constructor only claims it when no other engine owns it. */
    void make_current();
    /* Slice end: release this thread's binding to the engine (M1.6 thread-local slot). */
    void clear_current();
    void set_cpu(unsigned index, unsigned count);
    unsigned cpu_index() const;
    unsigned cpu_count() const;
    /* M1.32be: MPIDR_EL1 affinity override.  The QEMU machine may give a core an mp-affinity
     * that differs from its vCPU index (the SEP runs at cpu_index 2 with mp-affinity 0).
     * When set, MPIDR_EL1 = 0x80000000 | (affinity & 0xffffff); without it the historical
     * 0x80000000 | (cpu_index & 0xff) is reported.  cpu_index stays the routing identity
     * (GIC redistributor frame, EXC attribution, TLB epoch, GXF). */
    void set_mpidr_affinity(uint64_t affinity);
    void clear_mpidr_affinity();
    /* Reset architectural state for a CPU brought up through PSCI CPU_ON. */
    void reset_for_cpu_on();
    /* Deliver SGI `intid` into this CPU's redistributor pending set. */
    void inject_sgi(unsigned intid);
    /* Replay a GICD register write into this vCPU's distributor copy (no re-broadcast). */
    void mirror_gic_write(uint64_t addr, unsigned size, uint32_t value);
    /* Slice mode: WFI/WFE with no pending IRQ ends the slice instead of sleeping. */
    void set_slice_mode(bool enabled);
    bool take_wfi_yield();
    /* Guest PC of the WFI that parked the vCPU (0 when none).  The dispatcher resumes at
     * wait_pc + 4: a woken WFI is complete (ARM/KVM semantics), so the PC advances past the
     * wait, an interrupt at the wake boundary gets ELR = WFI + 4, and the instructions before
     * the WFI in its block are not replayed. */
    uint64_t wfi_resume_pc() const;
    /* WFE is a pure yield (TCG: HELPER(yield) -> EXCP_YIELD): it must not rewind the PC and
     * must not park the vCPU the way WFI does.  Reported separately so the dispatcher can
     * hand the host thread back without re-executing the WFE. */
    bool take_wfe_yield();
    /* Per-vCPU architectural state that must never be shared between slices: the exclusive
     * monitor (keyed by PA) and the event register used by SEV/WFE. */
    xlt::ExclusiveMonitor &excl();
    void set_event();
    bool consume_event();
    /* SEV broadcasts to every registered vCPU, like the real event signal. */
    static void broadcast_event();
    void request_off();
    bool take_off_request();

    /* M1.5a: per-engine halt (a slice ends cleanly at the next block boundary). The AP and
     * SEP engines share one QEMU process, so this must never be a process-wide flag; a host
     * kick calls clear_wfi_stall() instead, which wakes the vCPU without halting it. */
    void request_halt();
    bool halt_requested() const;
    void clear_wfi_stall();

    /* P3.3 PA-based exclusive monitor helpers under MMU=1. */
    bool mmu_excl_pa(uint64_t va, uint64_t *pa);
    void mmu_excl_reserve_val(uint64_t va, uint32_t size, uint64_t val_lo, uint64_t val_hi);
    uint32_t mmu_ldxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t *v0_out, uint64_t *v1_out,
                      bool jit_caller);
    uint32_t mmu_stxr(uint64_t pc, uint64_t va, uint32_t size, uint64_t val, bool jit_caller);
    uint32_t mmu_stxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t v0, uint64_t v1,
                      bool jit_caller);
    uint64_t ptw_walks() const;

    /* M1.5c PSCI 0.2/1.0 conduit: SMC #0 (or HVC #0) with x0 = function id.  The engine
     * decodes the call, performs the local state transitions (CPU_OFF, SYSTEM_OFF,
     * AFFINITY_INFO of the calling CPU) and asks the host only for cross-CPU actions through
     * HostOps::psci_cpu_on / psci_affinity_info.  x0 is left holding the PSCI return value. */
    bool psci_call(uint64_t function);

    /* M1.5c Apple hypervisor HVC ABI (apple-virt): GENTER/GEXIT, SPRR/GXF system-register
     * access and TLBI, decoded from the 16-bit HVC immediate.  Returns true when the call was
     * consumed.  Unsupported operations print a diagnostic instead of silently doing nothing. */
    bool apple_hvc(uint32_t imm);

    /* True while the vCPU runs in the Apple guarded world (GENTER entered, GEXIT not yet). */
    bool guarded() const;

    /* JIT-path entry point: xlt_hvc() must decode the trap whichever engine produced the call.
     * Handles Apple HVC immediates and PSCI, leaves regs->pc at the next instruction (or at
     * the GENTER/GEXIT target) and returns 1 when consumed, 0 when the host conduit owns the
     * trap and -1 when nothing can implement it (already reported).  `is_smc` selects the SMC
     * encoding: Apple HVC immediates never travel on SMC. */
    int handle_hypercall(CpuRegs *regs, uint32_t imm, uint64_t pc, bool is_smc = false);

    /* Execute until halted or until SCTLR_EL1.M is cleared. Returns 0, or -1 with error set. */
    int run(uint64_t max_instructions, uint64_t *executed, std::string *error);

    /* XLT_PA_LOG_PC: dump how the PC translates and its next 64 instruction bytes. */
    void log_translation(uint64_t pc);

    /* System-register model shared with the JIT path through the xlt_sysreg_* trampolines. */
    bool sysreg_trap_check(uint32_t reg, int is_write, uint64_t pc);
    bool sysreg_read(uint32_t reg, uint64_t *value) const;
    bool sysreg_write(uint32_t reg, uint64_t value);
    /* M1.32aa: guest memory read through the engine's own VA -> PA walk (host diagnostics). */
    bool read_guest_bytes(uint64_t va, uint8_t *buf, unsigned n);
    bool pstate_write(uint32_t pstate, uint64_t immediate);
    void sp_write(uint64_t value);
    void fpsr_or(uint32_t value);

    /* Used by the ERET trap helper from generated code. */
    void eret();

    /* GIC MMIO intercepted on the flat JIT path (MMU off) as well as in the interpreter. */
    bool mmio_read(uint64_t addr, unsigned size, uint64_t *value) const;
    bool mmio_write(uint64_t addr, unsigned size, uint64_t value);

    /* Device IRQ input: level-sensitive INTID injection from the machine model. */
    bool set_irq(unsigned intid, bool level);

    /* M1.2 external GIC: latch the host-driven CPU line level.  fiq selects FIQ (else IRQ);
     * the exception is taken at the next block boundary when PSTATE.DAIF allows, through the
     * same ELR/SPSR/vector entry as the internal GIC path.  Only external_gic engines consume
     * these levels; internal mode keeps using its embedded controller. */
    void set_irq_level(bool fiq, bool level);

    /* M1.27: host-provided identification registers (XLT_ID_* order).  The accelerator owns
     * the CPU model, so the guest's feature detection (and therefore its crypto code paths)
     * must see the same values it sees under TCG.  Values are copied; a later call replaces
     * them.  n must be 16 (XLT_ID_REG_COUNT). */
    void set_id_regs(const uint64_t *regs, unsigned n);

    /* Shared -M xlt device-window policy (also used by the flat JIT trampolines). */
    static bool is_device_window(uint64_t addr, unsigned size);
    /* Host-provided MMIO windows (xlt_host_ops.mmio_regions) when the embedding machine
     * installed them; falls back to the built-in -M xlt map otherwise.  The flat (MMU-off)
     * JIT trampolines route through this so an embedding accelerator can hand the engine a
     * machine-specific device map. */
    bool device_window(uint64_t addr, unsigned size) const;
    void flat_data_abort(uint64_t addr, unsigned size, uint64_t pc, bool write);
    bool has_pending_fault() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/* Process-wide hooks called by libxlt.cpp. The engine is single-threaded in this milestone. */
/* SGI routing across vCPUs: LibXlt registers a router that injects into the target engine. */
using P2SgiRouter = void (*)(unsigned cpu, unsigned intid, void *opaque);
void p2_set_sgi_router(P2SgiRouter router, void *opaque);

/* Broadcast of distributor (GICD) register writes to the sibling vCPUs.  The distributor is
 * global hardware but the cooperative engine keeps a register-granular copy per vCPU; the
 * hook lets LibXlt replay cpu0's GICD_* programming into every other engine. */
using P2GicMirror = void (*)(unsigned cpu, uint64_t addr, unsigned size, uint32_t value, void *opaque);
void p2_set_gic_mirror(P2GicMirror mirror, void *opaque);

/* M1.5c: LibXlt registers the cooperative PSCI hooks so an engine without a host provider can
 * still bring CPUs up (the standalone xlt CLI and the engine tests).  A host-installed
 * HostOps::psci_cpu_on takes precedence. */
using P2PsciCpuOn = int (*)(unsigned cpu, uint64_t entry, uint64_t context, void *opaque);
using P2PsciAffinity = int (*)(unsigned cpu, void *opaque);
void p2_set_psci_hooks(P2PsciCpuOn cpu_on, P2PsciAffinity affinity, void *opaque);

/* M1.6: run every engine in its own registry domain (no cross-CPU SEV/TLBI-IS/IC IALLU).  Call
 * before the first engine is created. */
void p2_set_isolated_engines(bool isolated);
bool p2_isolated_engines();

/* JIT trampoline entry: dispatch an HVC/SMC to the currently bound engine (g_engine).
 * 1 = the engine consumed the trap and set regs->pc; 0 = not the engine's business (the host
 * conduit owns it); -1 = the engine saw a hypercall it cannot implement (reported loudly). */
int p2_hvc_dispatch(CpuRegs *regs, uint32_t imm, uint64_t pc);

/* M1.27: XLT_CALL_TRACE debug hook for the JIT'd bl/blr/blraa.  arm() records the call site
 * when it is inside the XLT_CALL_TRACE window; check() prints one line when the return
 * address is reached (and disarms).  No-ops when the debug knob is off. */
void xlt_call_trace_arm(uint64_t pc, uint64_t target);
void xlt_call_trace_check(uint64_t pc);
/* M1.29: XLT_STORE_TRACE JIT hook: print one XS line for a guest store in the window. */
void xlt_store_trace(uint64_t pc, uint64_t addr, uint64_t size, uint64_t val);

bool p2_sysreg_read(uint32_t reg, uint64_t *value);
bool p2_sysreg_write(uint32_t reg, uint64_t value);
bool p2_sysreg_trap(uint32_t reg, int is_write, uint64_t pc);
void p2_set_sysreg_trapped(bool value);
bool p2_sysreg_trapped();
bool p2_pstate_write(uint32_t pstate, uint64_t immediate);
void p2_sp_write(uint64_t value);
void p2_fpsr_or(uint32_t value);
bool p2_mmio_read(uint64_t addr, unsigned size, uint64_t *value);
bool p2_mmio_write(uint64_t addr, unsigned size, uint64_t value);
/* True only for the -M xlt device windows; every other address is guest memory or a fault. */
bool p2_device_window(uint64_t addr, unsigned size);
/* Record a guest data abort (EC 0x25/0x24, DFSC 6, FAR=addr) for a flat-block access that does
 * not resolve to RAM or a device. The block must exit so the dispatcher can take the exception. */
void p2_flat_data_abort(uint64_t addr, unsigned size, uint64_t pc, bool write);
bool p2_has_pending_fault();
bool p2_set_irq(unsigned intid, bool level);
/* External GIC line injection (M1.2) on the current engine: fiq=1 drives the FIQ line. */
bool p2_set_irq_level(bool fiq, bool level);
bool p2_mmu_slow_ld(uint64_t addr, unsigned size, uint64_t pc, uint64_t *value);
void p2_shadow_check_vecld(CpuRegs *regs, uint64_t pc, uint64_t addr, uint64_t meta,
                           uint64_t r12, uint64_t r13);
bool p2_mmu_slow_st(uint64_t addr, unsigned size, uint64_t pc, uint64_t value);
bool p2_lse_atomic_rmw(uint64_t addr, unsigned size, unsigned op, unsigned order, uint64_t src,
                       uint64_t pc, uint64_t *old_out);
bool p2_lse_atomic_cas(uint64_t addr, unsigned size, unsigned order, uint64_t cmp, uint64_t newv,
                       uint64_t pc, uint64_t *old_out, uint32_t *wrote_out);
bool p2_lse_atomic_casp(uint64_t addr, unsigned size, unsigned order, uint64_t cmp_lo,
                        uint64_t cmp_hi, uint64_t new_lo, uint64_t new_hi, uint64_t pc,
                        uint64_t *old_lo_out, uint64_t *old_hi_out, uint32_t *wrote_out);
bool p2_read_phys_u32(uint64_t pa, uint32_t *word);
/* M1.4a: resolve a guest physical range against the engine's RAM region table. */
bool p2_ram_read(uint64_t addr, unsigned size, uint64_t *value);
bool p2_ram_write(uint64_t addr, unsigned size, uint64_t value);
bool p2_ram_window(uint64_t addr, unsigned size, const uint8_t **host_out);
void p2_record_sync_fault(uint32_t ec, uint32_t iss, uint64_t elr, uint64_t far, bool set_far);
void p2_record_align_fault(uint64_t pc, uint64_t addr, bool is_write);
void p2_request_step();
void p2_tlbi();
void p2_tlbi_op(uint32_t raw);
void p2_ic_invalidate();
uint32_t p2_ic_ivau(uint64_t va);
void p2_register_compiled_page(uint64_t va_page, uint64_t pa_page);
void p2_mmu_excl_reserve(uint64_t va, uint32_t size);
void p2_mmu_excl_reserve_val(uint64_t va, uint32_t size, uint64_t val_lo, uint64_t val_hi);
uint32_t p2_mmu_excl_claim(uint64_t va, uint32_t size);
uint32_t p2_mmu_excl_claim_pair(uint64_t va, uint32_t size);
uint32_t p2_mmu_ldxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t *v0_out, uint64_t *v1_out);
uint32_t p2_mmu_stxr(uint64_t pc, uint64_t va, uint32_t size, uint64_t val);
uint32_t p2_mmu_stxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t v0, uint64_t v1);

} // namespace xlt

#endif /* XLT_P2_H */
