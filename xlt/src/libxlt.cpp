// SPDX-License-Identifier: MIT
/*
 * libxlt.cpp — host-neutral engine core, host callback trampolines and
 * dispatcher.
 *
 * The generated code calls the fixed C symbols below. Each one forwards to the
 * HostOps table installed by the embedding host. This keeps the engine free of
 * stdio, QEMU and loader dependencies while preserving the M1 fast path through
 * a host RAM pointer.
 */
#include "libxlt.h"
#include "sampling.h"

#include "crash_diag.h"
#include "direct_jit.h"
#include "flat_map.h"
#include "jit.h"
#include "p2.h"
#include "hwmmu_audit.h"
#include "hwmmu/kvm_vcpu.h"
#include "hwmmu/kvm_vm.h"
#include "shared_direct_cache.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

extern "C" void xlt_excl_clrex();

namespace xlt
{

namespace
{
/* M1.27: per-vCPU last-PC rings.  The SEP mailbox traffic floods a single global ring, so
 * each vCPU keeps its own 4096-entry (pc, word) window; the dump groups by vCPU and
 * XLT_LAST_PCS_VCPU=<n> restricts it to one. */
struct LastPcEntry {
    uint64_t pc;
    uint32_t word;
    uint32_t pad;
};
constexpr unsigned kLastPcCount = 4096;
constexpr unsigned kLastPcVcpus = 8;
LastPcEntry g_last_pcs[kLastPcVcpus][kLastPcCount];
std::atomic<unsigned> g_last_pcs_head[kLastPcVcpus];
/* The recording vCPU is per-thread: each vCPU's engine runs in its own host thread, so a
 * global atomic races (two engines interleave set/record and the SEP's WFE spin lands in the
 * AP's bucket).  The accelerator sets it once per slice in the vcpu thread. */
thread_local unsigned g_last_pcs_vcpu = 0;
std::atomic<bool> g_last_pcs_signal_ready{false};
} // namespace

extern "C" void xlt_last_pcs_record(uint64_t pc, uint32_t word)
{
    const unsigned v = g_last_pcs_vcpu % kLastPcVcpus;
    const unsigned i = g_last_pcs_head[v].fetch_add(1, std::memory_order_relaxed) & (kLastPcCount - 1);
    g_last_pcs[v][i] = LastPcEntry{pc, word, 0};
}

extern "C" void xlt_last_pcs_set_vcpu(unsigned vcpu)
{
    g_last_pcs_vcpu = vcpu;
}

static void last_pcs_dump_range(int only_vcpu, unsigned limit)
{
    for (unsigned v = 0; v < kLastPcVcpus; ++v) {
        if (only_vcpu >= 0 && static_cast<int>(v) != only_vcpu)
            continue;
        const unsigned head = g_last_pcs_head[v].load(std::memory_order_relaxed);
        if (head == 0)
            continue;
        const unsigned total = head < kLastPcCount ? head : kLastPcCount;
        const unsigned n = (limit != 0 && limit < total) ? limit : total;
        std::fprintf(stderr, "xlt: LAST-PCS vcpu=%u %u entries (newest last%s):\n", v, n,
                     n < total ? ", tail" : "");
        for (unsigned k = 0; k < n; ++k) {
            const unsigned i = (head - n + k) & (kLastPcCount - 1);
            const LastPcEntry &e = g_last_pcs[v][i];
            std::fprintf(stderr, "xlt:   vcpu=%u pc=%016llx w=%08x\n", v,
                         static_cast<unsigned long long>(e.pc), e.word);
        }
    }
}

extern "C" void xlt_last_pcs_dump()
{
    /* XLT_LAST_PCS_ONCE=1: the panic loop re-triggers thousands of times (each period-2
     * revisit of a different PC); a long run then fills the log.  With ONCE the first dump
     * wins and later triggers are cheap no-ops. */
    static std::atomic<bool> once_done{false};
    if (std::getenv("XLT_LAST_PCS_ONCE") != nullptr && once_done.exchange(true))
        return;
    const char *only = std::getenv("XLT_LAST_PCS_VCPU");
    const int only_vcpu = only != nullptr ? std::atoi(only) : -1;
    last_pcs_dump_range(only_vcpu, 0);
}

extern "C" void xlt_last_pcs_dump_vcpu(unsigned vcpu, unsigned last_n)
{
    last_pcs_dump_range(static_cast<int>(vcpu % kLastPcVcpus), last_n);
}

/* Async-signal-safe-ish flush for SIGINT/SIGTERM: the ring dump is best-effort. */
extern "C" void xlt_last_pcs_flush()
{
    xlt_last_pcs_dump();
}

extern "C" void xlt_last_pcs_install_signal_flush()
{
    if (g_last_pcs_signal_ready.exchange(true))
        return;
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = [](int) { xlt_last_pcs_flush(); };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}



namespace
{

/* M1.6: the host ops belong to the engine, and one host thread executes one engine's slice at a
 * time, so this slot is thread-local exactly like p2's g_engine.  Two vCPUs running on two host
 * threads would otherwise overwrite each other's MMIO/fatal handlers. */
thread_local const HostOps *g_host = nullptr;

/* M1.5a: process-wide diagnostic halt. Only the standalone CLI (SIGTERM/SIGINT handler) and
 * tests reach it. The QEMU accelerator never installs a handler and never calls
 * xlt_request_halt(), so a QEMU kick (SIG_IPI == SIGUSR1) can no longer stop a guest, and the
 * per-engine flag on LibXlt keeps AP and SEP from halting each other. */
std::atomic<int> g_halt_requested{0};

/* SIGTERM/SIGINT only: SIGUSR1 is QEMU's SIG_IPI and must stay untouched. */
extern "C" void xlt_halt_signal_handler(int /*sig*/)
{
    g_halt_requested.store(1, std::memory_order_relaxed);
}

/* Installed once per process, and only when the host does not own signals. The old
 * SignalHaltGuard ran per slice and also claimed SIGUSR1, which turned every QEMU vCPU kick
 * into "halt the guest" for every engine in the process. */
void install_halt_signal_handlers()
{
    static bool installed = false;
    if (installed) {
        return;
    }
    installed = true;
    struct sigaction sa{};
    sa.sa_handler = xlt_halt_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
}

uint64_t now_ns()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

/* M1.4a: a PC may execute from any RAM region the host marked executable, from pflash, or
 * from the legacy single window. Regions keep data-only windows (exec == false) out of the
 * instruction stream, which is what makes a stray branch into them a clean "bad PC" error
 * instead of a decode of arbitrary bytes. */
bool executable_pc(uint64_t pc, const HostOps *ops)
{
    /* Pflash window used by the QEMU pflash pair. */
    if (pc < 64ULL * 1024 * 1024) {
        return true;
    }
    if (ops != nullptr && ops->ram_regions != nullptr && ops->ram_region_count != 0) {
        for (unsigned i = 0; i < ops->ram_region_count; i++) {
            const HostOps::RamRegion &r = ops->ram_regions[i];
            if (r.host != nullptr && r.exec && pc - r.base < r.size) {
                return true;
            }
        }
        return false;
    }
    const uint64_t ram_base = ops != nullptr ? ops->ram_base : 0;
    const uint64_t ram_size = ops != nullptr ? ops->ram_size : 0;
    return pc >= ram_base && pc - ram_base < ram_size;
}

/* HALT-SET-* diagnostics: opt-in. Under QEMU every vCPU kick used to print one. */
bool halt_diag()
{
    static const bool enabled = std::getenv("XLT_HALT_DIAG") != nullptr;
    return enabled;
}

/* Cached hot-path env switches (std::getenv/strcmp showed up at ~7% of host time). */
static bool hwmmu_debug_enabled()
{
    static const bool enabled = std::getenv("XLT_HWMMU_DEBUG") != nullptr;
    return enabled;
}
static bool hwmmu_debug_blk_enabled()
{
    static const bool enabled = std::getenv("XLT_HWMMU_DEBUG_BLK") != nullptr;
    return enabled;
}
static bool hwmmu_l1dbg_enabled()
{
    static const bool enabled = std::getenv("XLT_HWMMU_L1DBG") != nullptr;
    return enabled;
}
static bool hwmmu_el0_only_enabled()
{
    static const bool enabled = []() -> bool {
        const char *v = std::getenv("XLT_HWMMU_EL0_ONLY");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();
    return enabled;
}

std::string hex_value(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char buffer[19];
    buffer[0] = '0';
    buffer[1] = 'x';
    for (int i = 0; i < 16; i++) {
        buffer[2 + i] = digits[(value >> (60 - i * 4)) & 0xf];
    }
    buffer[18] = '\0';
    return std::string(buffer);
}

[[noreturn]] void host_fatal(const std::string &message, int exit_code)
{
    if (g_host != nullptr && g_host->fatal != nullptr) {
        g_host->fatal(g_host->opaque, message.c_str(), exit_code);
    }
    std::_Exit(exit_code);
}

} // namespace

void set_host_ops(const HostOps *ops)
{
    g_host = ops;
}

const HostOps *host_ops()
{
    return g_host;
}

void request_halt()
{
    g_halt_requested.store(1, std::memory_order_relaxed);
}

bool halt_requested()
{
    return g_halt_requested.load(std::memory_order_relaxed) != 0;
}

} // namespace xlt

/* Flat (MMU-off) blocks reach the host only through the machine's device windows. Any other
 * address is a guest data abort: the translation unit (*pa = va when SCTLR.M is clear) must
 * never hand an arbitrary address to the host address space. */
extern "C" uint64_t xlt_host_read(uint64_t addr, uint64_t size, uint64_t pc)
{
    uint64_t p2_value = 0;
    /* Another RAM region (M1.4a): the block's inline fast path is bounded by its own region,
     * so cross-region accesses land here and resolve against the host's region table. */
    if (xlt::p2_ram_read(addr, static_cast<unsigned>(size), &p2_value))
        return p2_value;
    if (xlt::p2_mmio_read(addr, static_cast<unsigned>(size), &p2_value))
        return p2_value;
    if (xlt::p2_device_window(addr, static_cast<unsigned>(size))) {
        const xlt::HostOps *ops = xlt::host_ops();
        if (ops == nullptr || ops->read_mem == nullptr) {
            xlt::host_fatal("xlt: unsupported guest MMIO read at " + xlt::hex_value(addr), 70);
        }
        return ops->read_mem(ops->opaque, addr, static_cast<unsigned>(size));
    }
    xlt::p2_flat_data_abort(addr, static_cast<unsigned>(size), pc, false);
    return 0;
}

extern "C" uint64_t xlt_host_write(uint64_t addr, uint64_t value, uint64_t size, uint64_t pc)
{
    if (xlt::p2_ram_write(addr, static_cast<unsigned>(size), value))
        return 0;
    if (xlt::p2_mmio_write(addr, static_cast<unsigned>(size), value))
        return 0;
    if (xlt::p2_device_window(addr, static_cast<unsigned>(size))) {
        const xlt::HostOps *ops = xlt::host_ops();
        if (ops == nullptr || ops->write_mem == nullptr) {
            xlt::host_fatal("xlt: unsupported guest MMIO write at " + xlt::hex_value(addr), 70);
        }
        ops->write_mem(ops->opaque, addr, value, static_cast<unsigned>(size));
        return 0;
    }
    xlt::p2_flat_data_abort(addr, static_cast<unsigned>(size), pc, true);
    return 1;
}

/* Lift-time instruction fetch for a region outside RAM (pflash, ROM windows). This runs while
 * a block is being compiled, so it must never record a guest fault: return 0 and let the
 * decoder reject the region instead. */
extern "C" uint64_t xlt_host_probe_read(uint64_t addr, uint64_t size)
{
    if (!xlt::p2_device_window(addr, static_cast<unsigned>(size)))
        return 0;
    const xlt::HostOps *ops = xlt::host_ops();
    if (ops == nullptr || ops->read_mem == nullptr)
        return 0;
    return ops->read_mem(ops->opaque, addr, static_cast<unsigned>(size));
}

/* Generated code checks this right after a host trampoline: a recorded data abort means the
 * block must hand control back so the dispatcher can raise the guest exception. */
extern "C" uint32_t xlt_flat_faulted(void)
{
    return xlt::p2_has_pending_fault() ? 1u : 0u;
}

/* M1.22: the host's cpreg access check runs before the engine model, so an EL0 read of
 * SCTLR_EL1 or an EL1 read of HCR_EL2 traps like TCG instead of being answered.  A trapped
 * access parks the flag for the JIT lowering, which exits the block without storing. */
extern "C" uint32_t xlt_sysreg_trapped(void)
{
    return xlt::p2_sysreg_trapped() ? 1u : 0u;
}

extern "C" uint64_t xlt_sysreg_read(uint32_t reg, uint64_t pc)
{
    xlt::p2_set_sysreg_trapped(false);
    if (xlt::p2_sysreg_trap(reg, 0, pc)) {
        xlt::p2_set_sysreg_trapped(true);
        return 0;
    }
    uint64_t value = 0;
    if (xlt::p2_sysreg_read(reg, &value)) {
        return value;
    }
    const xlt::HostOps *ops = xlt::host_ops();
    if (ops == nullptr || ops->read_sysreg == nullptr) {
        return 0;
    }
    return ops->read_sysreg(ops->opaque, reg);
}

extern "C" void xlt_sysreg_write(uint32_t reg, uint64_t value, uint64_t pc)
{
    xlt::p2_set_sysreg_trapped(false);
    if (xlt::p2_sysreg_trap(reg, 1, pc)) {
        xlt::p2_set_sysreg_trapped(true);
        return;
    }
    if (xlt::p2_sysreg_write(reg, value)) {
        return;
    }
    const xlt::HostOps *ops = xlt::host_ops();
    if (ops != nullptr && ops->write_sysreg != nullptr) {
        ops->write_sysreg(ops->opaque, reg, value);
    }
}

extern "C" void xlt_fpsr_or(uint32_t value)
{
    xlt::p2_fpsr_or(value);
}

extern "C" void xlt_pstate_write(uint32_t pstate, uint64_t immediate)
{
    (void)xlt::p2_pstate_write(pstate, immediate);
}

extern "C" void xlt_sp_write(uint64_t value)
{
    xlt::p2_sp_write(value);
}

namespace {
/* A JIT block cannot fail its slice through a return value, so the trampoline parks the error
 * here and LibXlt::run_vcpu turns it into the slice error. */
bool g_hvc_failed = false;
std::string g_hvc_error;
} // namespace

extern "C" uint64_t xlt_hvc(xlt::CpuRegs *regs, uint64_t imm, uint64_t pc)
{
    /* M1.5c: the JIT path calls this trampoline directly, so it must be able to consume the
     * same traps as the interpreter: Apple HVC immediates and PSCI first, then the host. */
    const int verdict = xlt::p2_hvc_dispatch(regs, static_cast<uint32_t>(imm), pc);
    if (verdict > 0) {
        return regs->pc;
    }
    if (verdict < 0) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "xlt: unimplemented hypercall imm=0x%x at pc=0x%llx",
                      static_cast<unsigned>(imm), static_cast<unsigned long long>(pc));
        g_hvc_error = buf;
        g_hvc_failed = true;
        return pc + 4;
    }
    const xlt::HostOps *ops = xlt::host_ops();
    if (ops == nullptr || ops->hvc == nullptr) {
        xlt::host_fatal("xlt: unsupported HVC/SMC at pc " + xlt::hex_value(pc), 71);
    }
    ops->hvc(ops->opaque, regs, static_cast<uint32_t>(imm));
    /* A host handler that moved the PC owns the return; otherwise execution falls through. */
    return regs->pc != pc ? regs->pc : pc + 4;
}

extern "C" void xlt_semihost(xlt::CpuRegs *regs)
{
    const xlt::HostOps *ops = xlt::host_ops();
    if (ops != nullptr && ops->semihost != nullptr) {
        ops->semihost(ops->opaque, regs);
    }
}

extern "C" uint64_t xlt_cntvct()
{
    const xlt::HostOps *ops = xlt::host_ops();
    if (ops == nullptr || ops->cntvct == nullptr) {
        return 0;
    }
    return ops->cntvct(ops->opaque);
}

extern "C" void xlt_bad_mem(uint64_t addr, uint64_t size)
{
    (void)size;
    xlt::host_fatal("xlt: bad guest memory access at " + xlt::hex_value(addr), 70);
}

extern "C" void xlt_unsupported(uint64_t pc, uint64_t insn)
{
    (void)insn;
    xlt::host_fatal("xlt: unsupported instruction at " + xlt::hex_value(pc), 71);
}

extern "C" void xlt_at_unsupported(uint64_t pc, uint64_t at_op)
{
    static const char *names[] = {"s1e1r", "s1e1w", "s1e0r", "s1e0w",
                                  "s1e2r", "s1e2w", "s12e1r", "s12e1w",
                                  "s12e0r", "s12e0w"};
    const char *name = at_op < 10 ? names[at_op] : "?";
    xlt::host_fatal("xlt: AT " + std::string(name) + " at " + xlt::hex_value(pc) +
                        " needs the P2 guest walker (the flat JIT has no exception "
                        "model); run this code with the P2 engine",
                    70);
}

extern "C" void xlt_lse_align_fault(uint64_t pc, uint64_t addr, uint32_t size)
{
    /* The flat JIT has no guest exception model, so this is a host-side trap rather than a
     * synchronous data abort.  The diagnostic carries the architectural ESR bits: EC 0x25
     * (data abort, same EL) and DFSC 0x21 (alignment fault), matching what the P2 engine
     * delivers to the guest vector. */
    xlt::host_fatal("xlt: alignment fault (exclusive or atomic access, ESR 0x96000021) at " +
                        xlt::hex_value(pc) + " addr=" + xlt::hex_value(addr) + " size=" +
                        std::to_string(size),
                    70);
}

extern "C" void xlt_lse_unsupported(uint64_t pc, uint64_t insn)
{
    (void)insn;
    xlt::host_fatal("xlt: unsupported LSE atomic at " + xlt::hex_value(pc), 72);
}

extern "C" uint32_t xlt_mmu_slow_ld(uint64_t addr, uint32_t size, uint64_t pc, uint64_t *out_val)
{
    uint64_t value = 0;
    if (!xlt::p2_mmu_slow_ld(addr, size, pc, &value))
        return 1u;
    if (out_val != nullptr)
        *out_val = value;
    return 0u;
}

extern "C" void xlt_vecld_shadow_check(xlt::CpuRegs *regs, uint64_t pc, uint64_t addr,
                                       uint64_t meta, uint64_t r12, uint64_t r13)
{
    xlt::p2_shadow_check_vecld(regs, pc, addr, meta, r12, r13);
}

extern "C" uint32_t xlt_mmu_slow_st(uint64_t addr, uint64_t val, uint32_t size, uint64_t pc)
{
    return xlt::p2_mmu_slow_st(addr, size, pc, val) ? 0u : 1u;
}

/* M1.32cg (t171): guest LSE read-modify-write on the JIT path.  Each returns 1 when a guest
 * fault ended the instruction (the block must exit to the dispatcher), 0 otherwise; the old
 * value(s) are written through the out pointers. */
extern "C" uint32_t xlt_lse_atomic_rmw(uint64_t addr, uint32_t size, uint32_t op, uint32_t order,
                                       uint64_t src, uint64_t pc, uint64_t *out_old)
{
    uint64_t old = 0;
    if (!xlt::p2_lse_atomic_rmw(addr, size, op, order, src, pc, &old))
        return 1u;
    if (out_old != nullptr)
        *out_old = old;
    return 0u;
}

extern "C" uint32_t xlt_lse_atomic_cas(uint64_t addr, uint32_t size, uint32_t order, uint64_t cmp,
                                       uint64_t newv, uint64_t pc, uint64_t *out_old)
{
    uint64_t old = 0;
    uint32_t wrote = 0;
    if (!xlt::p2_lse_atomic_cas(addr, size, order, cmp, newv, pc, &old, &wrote))
        return 1u;
    if (out_old != nullptr)
        *out_old = old;
    return 0u;
}

extern "C" uint32_t xlt_lse_atomic_casp(uint64_t addr, uint32_t size, uint32_t order,
                                        uint64_t cmp_lo, uint64_t cmp_hi, uint64_t new_lo,
                                        uint64_t new_hi, uint64_t pc, uint64_t *out_lo,
                                        uint64_t *out_hi)
{
    uint64_t lo = 0;
    uint64_t hi = 0;
    uint32_t wrote = 0;
    if (!xlt::p2_lse_atomic_casp(addr, size, order, cmp_lo, cmp_hi, new_lo, new_hi, pc, &lo, &hi,
                                 &wrote))
        return 1u;
    if (out_lo != nullptr)
        *out_lo = lo;
    if (out_hi != nullptr)
        *out_hi = hi;
    return 0u;
}

extern "C" void xlt_record_sync_fault(uint32_t ec, uint32_t iss, uint64_t elr, uint64_t far,
                                      uint32_t set_far)
{
    xlt::p2_record_sync_fault(ec, iss, elr, far, set_far != 0);
}

extern "C" void xlt_record_align_fault(uint64_t pc, uint64_t addr, uint32_t is_write)
{
    xlt::p2_record_align_fault(pc, addr, is_write != 0);
}

extern "C" void xlt_request_p2_step()
{
    xlt::p2_request_step();
}

extern "C" void xlt_tlbi()
{
    xlt::p2_tlbi();
}

extern "C" void xlt_tlbi_op(uint32_t raw)
{
    xlt::p2_tlbi_op(raw);
}

extern "C" void xlt_ic_invalidate()
{
    xlt::p2_ic_invalidate();
}

extern "C" uint32_t xlt_ic_ivau(uint64_t va)
{
    return xlt::p2_ic_ivau(va);
}

extern "C" void xlt_mmu_excl_reserve(uint64_t va, uint32_t size)
{
    xlt::p2_mmu_excl_reserve(va, size);
}

extern "C" void xlt_mmu_excl_reserve_val(uint64_t va, uint32_t size, uint64_t val_lo,
                                         uint64_t val_hi)
{
    xlt::p2_mmu_excl_reserve_val(va, size, val_lo, val_hi);
}

extern "C" uint32_t xlt_mmu_excl_claim(uint64_t va, uint32_t size)
{
    return xlt::p2_mmu_excl_claim(va, size);
}

extern "C" uint32_t xlt_mmu_excl_claim_pair(uint64_t va, uint32_t size)
{
    return xlt::p2_mmu_excl_claim_pair(va, size);
}

extern "C" uint32_t xlt_mmu_ldxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t *v0_out,
                                 uint64_t *v1_out)
{
    return xlt::p2_mmu_ldxp(pc, va, size, v0_out, v1_out);
}

extern "C" uint32_t xlt_mmu_stxr(uint64_t pc, uint64_t va, uint32_t size, uint64_t val)
{
    return xlt::p2_mmu_stxr(pc, va, size, val);
}

extern "C" uint32_t xlt_mmu_stxp(uint64_t pc, uint64_t va, uint32_t size, uint64_t v0, uint64_t v1)
{
    return xlt::p2_mmu_stxp(pc, va, size, v0, v1);
}

namespace xlt
{

bool hwmmu_reject_reason_for_pc(uint64_t pc, std::string *out);

static std::mutex g_comp_kind_mu;
static std::unordered_map<uint64_t, uint8_t> g_comp_kind;
struct K15Watch { uint64_t pc; bool disp; bool set; };
static std::mutex g_k15_mu;
static std::vector<K15Watch> g_k15_watch;
static std::atomic<bool> g_k15_any{false};
static thread_local uint64_t tls_cm_pending_nx = ~0ULL;
static thread_local uint64_t tls_cm_pending_ep = 0;
static thread_local uint64_t tls_cm_after_ek = 0, tls_cm_after_nk = 0;
static thread_local uint64_t tls_cm_exp_hit = 0, tls_cm_exp_other = 0, tls_cm_exp_abs = 0, tls_cm_exp_rep = 0;
static thread_local std::unordered_set<uint64_t> tls_ins_pairs;
static thread_local std::unordered_map<uint64_t, uint64_t> tls_ep_stamp;
static thread_local uint64_t tls_ep_clock = 0;
static constexpr uint32_t kEpMissingRank = 0xffffffffu;
static inline uint32_t tls_ep_rank(uint64_t ep)
{
    auto it = tls_ep_stamp.find(ep);
    if (it == tls_ep_stamp.end())
        return kEpMissingRank;
    const uint64_t age = tls_ep_clock - it->second;
    return age >= 0xfffffffeULL ? 0xfffffffeu : static_cast<uint32_t>(age);
}
static inline void tls_ep_touch(uint64_t ep)
{
    if (ep == 0) return;
    ++tls_ep_clock;
    tls_ep_stamp[ep] = tls_ep_clock;
    if (tls_ep_stamp.size() > 200000u) {
        /* Rare prune: drop epochs not touched in the last quarter of the clock. */
        const uint64_t cutoff = tls_ep_clock / 4u;
        for (auto it = tls_ep_stamp.begin(); it != tls_ep_stamp.end();) {
            if (it->second < cutoff) it = tls_ep_stamp.erase(it);
            else ++it;
        }
    }
}
static void k15_watch_add(uint64_t pc)
{
    std::lock_guard<std::mutex> lk(g_k15_mu);
    if (g_k15_watch.size() >= 32u) return;
    for (auto &w : g_k15_watch) if (w.pc == pc) return;
    g_k15_watch.push_back(K15Watch{pc, false, false});
    g_k15_any.store(true, std::memory_order_relaxed);
}
static void k15_disp_note(uint64_t pc)
{
    std::lock_guard<std::mutex> lk(g_k15_mu);
    for (auto &w : g_k15_watch) if (w.pc == pc && !w.disp) {
        w.disp = true;
        std::fprintf(stderr, "[k15-disp] pc=%016llx\n", (unsigned long long)pc);
    }
}
static void k15_set_note(uint64_t pc, uint8_t k)
{
    std::lock_guard<std::mutex> lk(g_k15_mu);
    for (auto &w : g_k15_watch) if (w.pc == pc && !w.set) {
        w.set = true;
        std::fprintf(stderr, "[k15-set] pc=%016llx k=0x%02x\n", (unsigned long long)pc, (unsigned)k);
    }
}
static void set_comp_kind(uint64_t pc, uint8_t k)
{
    {
        std::lock_guard<std::mutex> lk(g_comp_kind_mu);
        g_comp_kind[pc] = k;
    }
    if (g_k15_any.load(std::memory_order_relaxed)) k15_set_note(pc, k);
}
static int get_comp_kind(uint64_t pc)
{
    std::lock_guard<std::mutex> lk(g_comp_kind_mu);
    auto it = g_comp_kind.find(pc);
    return it == g_comp_kind.end() ? -1 : static_cast<int>(it->second);
}

/* P3.2 keyed block cache, shared by every vCPU and persisted across scheduling slices. */
struct BlockKey {
    uint64_t va = std::numeric_limits<uint64_t>::max();
    uint64_t pa = 0;
    uint64_t code_epoch = 0;
    /* M1.22b: fingerprint of the guest bytes at `pa` when the block was translated (0 = the
     * page is not host-backed RAM).  iBoot/iLLB rewrite code pages in place and then issue
     * `tlbi vmalle1; dsb; isb`; without this a block translated from the old contents kept
     * executing (`msr elr_el1, xzr` -> ERET to 0).  A content change re-keys the block, so
     * the stale translation can never be hit again. */
    uint64_t code_fp = 0;
    uint8_t mmu_mode = 0xffu;
    /* vCPU identity: a block's baked SoftTLB/TLB-epoch references are only meaningful for the
     * vCPU that compiled it, so blocks are never reused across vCPUs until the engine gains a
     * per-vCPU TLB base. */
    uint32_t cpu = 0xffffffffu;
    bool operator==(const BlockKey &o) const noexcept
    {
        return va == o.va && pa == o.pa && code_epoch == o.code_epoch && code_fp == o.code_fp &&
               mmu_mode == o.mmu_mode && cpu == o.cpu;
    }
};
struct BlockKeyHash {
    size_t operator()(const BlockKey &k) const noexcept
    {
        uint64_t h = k.va ^ (k.pa * 0x9e3779b97f4a7c15ULL);
        h ^= (k.code_epoch * 0xbf58476d1ce4e5b9ULL) ^ (k.code_fp * 0x94d049bb133111ebULL) ^
             (static_cast<uint64_t>(k.mmu_mode) << 56) ^ (static_cast<uint64_t>(k.cpu) << 48);
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 27;
        return static_cast<size_t>(h);
    }
};

/* M1.22b: fingerprint of the guest code that a block starts with.  The MMU dispatcher already
 * has the translated PA, so this reads the same host bytes the lifter will read.  It covers the
 * first 128 bytes (or up to the page end), which is where the prologue/head of a self-modifying
 * routine lives; a change anywhere in that window invalidates the cached block.  Returns 0 for
 * pages that are not host-backed RAM (MMIO/ROM windows), which is stable across dispatches. */
constexpr uint64_t kCodeFpBytes = 128;
uint64_t code_page_fingerprint(const P2Engine *p2, uint64_t pa)
{
    if (p2 == nullptr)
        return 0;
    const uint64_t page_left = 4096ULL - (pa & 0xfffULL);
    const unsigned len = static_cast<unsigned>(std::min<uint64_t>(kCodeFpBytes, page_left));
    const uint8_t *code = nullptr;
    if (!p2->ram_window_ptr(pa, len, &code) || code == nullptr)
        return 0;
    /* Four independent FNV lanes: the serial 16-word chain was a measurable share of
     * dispatcher time (one multiply-latency per 8 bytes).  The result still covers every
     * byte of the window; only the exact hash value changes. */
    uint64_t h0 = 0x9e3779b97f4a7c15ULL;
    uint64_t h1 = 0xbf58476d1ce4e5b9ULL;
    uint64_t h2 = 0x94d049bb133111ebULL;
    uint64_t h3 = 0x2545f4914f6cdd1dULL;
    unsigned i = 0;
    for (; i + 32 <= len; i += 32) {
        uint64_t w0, w1, w2, w3;
        std::memcpy(&w0, code + i + 0, 8);
        std::memcpy(&w1, code + i + 8, 8);
        std::memcpy(&w2, code + i + 16, 8);
        std::memcpy(&w3, code + i + 24, 8);
        h0 = (h0 ^ w0) * 0x100000001b3ULL;
        h1 = (h1 ^ w1) * 0x100000001b3ULL;
        h2 = (h2 ^ w2) * 0x100000001b3ULL;
        h3 = (h3 ^ w3) * 0x100000001b3ULL;
    }
    for (; i + 8 <= len; i += 8) {
        uint64_t w = 0;
        std::memcpy(&w, code + i, sizeof(w));
        h0 = (h0 ^ w) * 0x100000001b3ULL;
    }
    for (; i < len; i++) {
        h0 = (h0 ^ code[i]) * 0x100000001b3ULL;
    }
    uint64_t h = h0 ^ (h1 * 0x9e3779b97f4a7c15ULL) ^ (h2 >> 17) ^ (h3 << 13);
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    return h == 0 ? 1 : h;
}

/* Full 4 KiB code-page content hash used for lazy IC IALLU verification: allows unchanged
 * ORC JIT blocks to stay resident across IC IALLU/IC IALLUIS instead of reclaiming and
 * re-loading 500 MB of slabs from DiskCodeCache. Returns 0 when the page is not host-backed
 * RAM (non-RAM pages are conservatively evicted on IC IALLU). */
uint64_t code_full_page_hash(const P2Engine *p2, uint64_t pa_page)
{
    if (p2 == nullptr)
        return 0;
    const uint8_t *code = nullptr;
    if (!p2->ram_window_ptr(pa_page & ~0xfffULL, 4096u, &code) || code == nullptr)
        return 0;
    uint64_t h0 = 0x9e3779b97f4a7c15ULL;
    uint64_t h1 = 0xbf58476d1ce4e5b9ULL;
    uint64_t h2 = 0x94d049bb133111ebULL;
    uint64_t h3 = 0x2545f4914f6cdd1dULL;
    for (unsigned i = 0; i < 4096u; i += 32u) {
        uint64_t w0, w1, w2, w3;
        std::memcpy(&w0, code + i + 0, 8);
        std::memcpy(&w1, code + i + 8, 8);
        std::memcpy(&w2, code + i + 16, 8);
        std::memcpy(&w3, code + i + 24, 8);
        h0 = (h0 ^ w0) * 0x100000001b3ULL;
        h1 = (h1 ^ w1) * 0x100000001b3ULL;
        h2 = (h2 ^ w2) * 0x100000001b3ULL;
        h3 = (h3 ^ w3) * 0x100000001b3ULL;
    }
    uint64_t h = h0 ^ (h1 * 0x9e3779b97f4a7c15ULL) ^ (h2 >> 17) ^ (h3 << 13);
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    return h == 0 ? 1ULL : h;
}
struct CachedBlock {
    BlockFn fn = nullptr;
    void *fast_fn = nullptr;
    void *pic_fn = nullptr;
    uint64_t insns = 0;
    uint32_t exec_count = 0;
    uint8_t tier = 0;
    uint8_t backend = 0;
    uint8_t extra_pa_count = 0;
    uint64_t verified_ic_gen = 0;
    uint64_t pa_page_hash = 0;
    uint64_t extra_pa[4] = {};
    uint64_t extra_hash[4] = {};
};
/* WP-D2: 32-byte zero-collision compact L1 slot (down from 80B).
 * 4-way L1Set is 128B (exact 2 cache lines, 64B aligned, down from 328B straddling 6 lines).
 * Default 8192 sets = 1.0 MiB/vCPU (8 MiB across 8 cores, fitting comfortably inside 40 MiB L3). */
struct CompactL1Slot {
    uint64_t va_mode = 0;   /* (va & ~3ULL) | (mmu_mode & 3ULL) */
    uint64_t pa = 0;        /* exact 64-bit guest physical address */
    void *entry = nullptr;  /* bit 0 = 1 -> direct PIC fast_code; bit 0 = 0 -> BlockFn */
    uint32_t code_fp32 = 0; /* folded 32-bit code fingerprint */
    uint32_t insns_meta = 0;/* [15:0]=insns, [18:16]=backend, [20:19]=tier, [29:21]=cpu, [31:30]=rr(way0) */

    static uint64_t make_va_mode(uint64_t va, uint8_t mode) noexcept
    {
        return (va & ~3ULL) | static_cast<uint64_t>(mode & 3u);
    }
    static uint32_t fold_fp32(uint64_t fp) noexcept
    {
        return static_cast<uint32_t>(fp ^ (fp >> 32));
    }
    static uint32_t pack_meta(uint64_t insns, uint8_t backend, uint8_t tier, uint32_t cpu,
                              uint32_t keep_rr) noexcept
    {
        const uint32_t ins = static_cast<uint32_t>(insns > 0xffffULL ? 0xffffULL : insns);
        return (keep_rr & 0xc0000000u) |
               ((cpu & 0x1ffu) << 21) |
               ((static_cast<uint32_t>(tier) & 3u) << 19) |
               ((static_cast<uint32_t>(backend) & 7u) << 16) |
               ins;
    }
    uint64_t insns() const noexcept { return insns_meta & 0xffffu; }
    uint8_t backend() const noexcept { return static_cast<uint8_t>((insns_meta >> 16) & 7u); }
    uint8_t tier() const noexcept { return static_cast<uint8_t>((insns_meta >> 19) & 3u); }
    uint32_t cpu() const noexcept { return (insns_meta >> 21) & 0x1ffu; }
    bool is_fast_pic() const noexcept { return (reinterpret_cast<uintptr_t>(entry) & 1ULL) != 0; }
    void *fast_ptr() const noexcept
    {
        return reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(entry) & ~1ULL);
    }
    BlockFn block_fn() const noexcept { return reinterpret_cast<BlockFn>(entry); }
};
static_assert(sizeof(CompactL1Slot) == 32, "CompactL1Slot must be 32 bytes");
using L1Slot = CompactL1Slot;

struct alignas(64) L1Set {
    CompactL1Slot way[4];
    uint8_t rr_next() const noexcept { return static_cast<uint8_t>(way[0].insns_meta >> 30); }
    void set_rr_next(uint8_t v) noexcept
    {
        way[0].insns_meta =
            (way[0].insns_meta & 0x3fffffffu) | (static_cast<uint32_t>(v & 3u) << 30);
    }
};
static_assert(sizeof(L1Set) == 128, "L1Set must be 128 bytes (2 cache lines)");

struct PaSweepState {
    uint64_t hash = 0;
    uint64_t ic_gen = 0;
};

struct MmuCache {
    static uint32_t l1_sets_from_env()
    {
        const char *v = std::getenv("XLT_L1_SETS_BITS");
        unsigned bits = 13u; /* 8192 sets * 128B = 1.0 MiB/vCPU (8 MiB / 8 cores) */
        if (v != nullptr && v[0] != '\0') {
            const unsigned long b = std::strtoul(v, nullptr, 0);
            if (b >= 10u && b <= 15u)
                bits = static_cast<unsigned>(b);
        }
        return 1u << bits;
    }

    std::vector<L1Set> l1;
    uint64_t l1_code_epoch = ~0ULL;
    FlatMap<BlockKey, CachedBlock, BlockKeyHash> l2;
    std::unordered_map<uint64_t, std::vector<BlockKey>> l2_by_va_page;
    std::unordered_map<uint64_t, std::vector<BlockKey>> l2_by_pa_page;
    FlatMap<uint64_t, uint64_t> verified_page_hashes;
    FlatMap<uint64_t, PaSweepState> pa_sweep_state;
    FlatMap<BlockKey, uint32_t, BlockKeyHash> tier0_hits;
    std::unordered_set<uint64_t> seen_vas;
    std::vector<std::pair<uint64_t, uint64_t>> invalid_pages;
    uint64_t orphan_evictions = 0;
    uint64_t reclaimed_epoch = 0;
    uint64_t last_ic_verify_gen = 0;
    uint64_t chain_gen = 1;
    /* Shared-cache code generation: advances only when compiled code content
     * (not mere translation/TLBI epoches) is invalidated, so the cross-ASID
     * shared table survives TLBI storms. */
    uint64_t shared_gen = 1;
    /* One chain epoch per MMU mode: a mode switch (EL0/EL1 translation on/off) only selects a
     * different set of blocks, it does not invalidate the edges compiled for the other mode.
     * A single global epoch made every EL0<->EL1 flip flush the whole chain graph (~1.4k/s in
     * the real VM, 95% chain misses).  Real invalidations (code pages, recompiles) still bump
     * every mode. */
    uint64_t chain_gen_by_mode[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    uint64_t chain_bump_page = 0;
    uint64_t chain_bump_cep = 0;
    uint64_t chain_bump_tlbep = 0;
    uint64_t chain_bump_mode = 0;
    uint64_t chain_bump_ic = 0;
    uint64_t chain_bump_force = 0;
    uint64_t chain_bump_zero = 0;
    uint64_t chain_bump_top = 0;
    uint64_t chain_last_cepoch = 0;
    uint64_t chain_last_tlb_epoch = 0;
    /* M1.22b: last JitTlbState::code_gen observed by the dispatcher (bumped by every TLBI). */
    uint64_t chain_last_code_gen = 0;
    uint64_t chain_last_p2_epoch = 0;
    uint8_t chain_last_mode = 0;
    /* Last P2Engine::chain_space_token() published; 0 = republish on next dispatch. */
    uint64_t chain_last_space = 0;
    unsigned fault_streak = 0;
    bool started = false;

    MmuCache() : l1(l1_sets_from_env()) {}
};

/* Parsed once per engine (LibXlt::Impl construction).  Tests set the XLT_* knobs before
 * constructing LibXlt/P2Engine, so a per-instance snapshot preserves their semantics while
 * removing ~50 getenv/strtoull calls from every run_impl() slice entry (profiled at ~15-25%
 * of boot CPU in 2026-12). */
struct RunEnvSnapshot {
    uint64_t stop_pc = ~0ULL;
    bool has_stop_pc = false;
    uint64_t stop_before_pc = ~0ULL;
    bool has_stop_before = false;
    uint64_t watch_pc = 0;
    uint64_t watch_limit = 200;
    uint64_t pa_log_pc = 0;
    uint64_t pa_log_mask = ~0ULL;
    uint64_t pa_log_want = 0;
    unsigned long pa_log_limit = 1;
    bool br_trace = false;
    uint64_t after_pc = ~0ULL;
    bool has_watch_reg = false;
    int watch_reg = -1;
    uint64_t watch_arm_off = ~0ULL;
    uint64_t watch_arm_pc = ~0ULL;
    uint64_t watch_skip = 0;
    uint64_t after_off = ~0ULL;
    bool has_after_off = false;
    bool cache_stats_en = false;
    uint64_t stats_interval_ns = 0;
    std::string stats_file;
    uint64_t debug_miss_limit = 0;
    uint64_t dbg_pc_start = 0;
    uint64_t dbg_pc_end = ~0ULL;
    bool soft_tlb_en = true;
    bool opt_override = false;
    bool tiered = false;
    uint32_t hot_threshold = 256;
    uint32_t jit_threshold = 2;
    uint64_t raw_chain_budget = 64;
    bool trace_window_armed = false;
    bool dump_armed = false;
    uint64_t orphan_reclaim_limit = 65536;
    bool disp_prof = false;
    /* XLT_ASYNC_JIT=1: compile missing tier-0 blocks on a worker thread and keep
     * interpreting with P2 until the object is ready (only active with tiering). */
    bool async_jit = false;
    bool async_promote = false;
    unsigned async_workers = 1;
    bool shared_before_tier0 = true;
    bool l2_skip_shared = false;
    bool hw_mmu = false;
    bool hw_mmu_ap_only = true;
};

static RunEnvSnapshot parse_run_env()
{
    RunEnvSnapshot e;
    const char *v = nullptr;
    auto nonempty = [](const char *s) { return s != nullptr && s[0] != '\0'; };
    v = std::getenv("XLT_STOP_PC");
    e.stop_pc = v != nullptr ? std::strtoull(v, nullptr, 0) : ~0ULL;
    e.has_stop_pc = nonempty(v);
    v = std::getenv("XLT_STOP_BEFORE_PC");
    e.stop_before_pc = nonempty(v) ? std::strtoull(v, nullptr, 0) : ~0ULL;
    e.has_stop_before = e.stop_before_pc != ~0ULL;
    v = std::getenv("XLT_WATCH_PC");
    e.watch_pc = nonempty(v) ? std::strtoull(v, nullptr, 0) : 0ULL;
    v = std::getenv("XLT_WATCH_LIMIT");
    e.watch_limit = nonempty(v) ? std::strtoull(v, nullptr, 0) : 200ULL;
    v = std::getenv("XLT_PA_LOG_PC");
    e.pa_log_pc = nonempty(v) ? std::strtoull(v, nullptr, 0) : 0ULL;
    if (nonempty(v)) {
        const char *digits = v;
        if (digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X'))
            digits += 2;
        unsigned n = 0;
        while (digits[n] != '\0')
            n++;
        if (n > 0 && n < 16) {
            e.pa_log_mask = ~((1ULL << (4u * (16u - n))) - 1ULL);
            e.pa_log_want = e.pa_log_pc << (4u * (16u - n));
        }
    }
    if (e.pa_log_mask == ~0ULL)
        e.pa_log_want = e.pa_log_pc;
    v = std::getenv("XLT_PA_LOG_LIMIT");
    e.pa_log_limit = nonempty(v) ? std::strtoul(v, nullptr, 0) : 1UL;
    v = std::getenv("XLT_BR_TRACE");
    e.br_trace = nonempty(v) && v[0] != '0';
    v = std::getenv("XLT_P2_AFTER_PC");
    e.after_pc = v != nullptr ? std::strtoull(v, nullptr, 0) : ~0ULL;
    v = std::getenv("XLT_WATCH_REG");
    if (nonempty(v)) {
        e.has_watch_reg = true;
        e.watch_reg = std::atoi(v);
    }
    v = std::getenv("XLT_WATCH_ARM_OFF");
    e.watch_arm_off = nonempty(v) ? std::strtoull(v, nullptr, 0) : ~0ULL;
    v = std::getenv("XLT_WATCH_ARM_PC");
    e.watch_arm_pc = nonempty(v) ? std::strtoull(v, nullptr, 0) : ~0ULL;
    v = std::getenv("XLT_WATCH_ARM_SKIP");
    e.watch_skip = v != nullptr ? std::strtoull(v, nullptr, 0) : 0ULL;
    v = std::getenv("XLT_P2_AFTER_PC_OFF");
    e.after_off = nonempty(v) ? std::strtoull(v, nullptr, 0) : ~0ULL;
    e.has_after_off = e.after_off != ~0ULL;
    v = std::getenv("XLT_CACHE_STATS");
    e.cache_stats_en = nonempty(v) && std::strcmp(v, "0") != 0;
    v = std::getenv("XLT_STATS_INTERVAL");
    double interval_sec = v != nullptr ? std::strtod(v, nullptr) : 0.0;
    if (interval_sec < 0.0)
        interval_sec = 0.0;
    e.stats_interval_ns = interval_sec > 0.0 ? static_cast<uint64_t>(interval_sec * 1e9) : 0ULL;
    v = std::getenv("XLT_STATS_FILE");
    if (nonempty(v))
        e.stats_file = v;
    v = std::getenv("XLT_JIT_DEBUG_MISS");
    e.debug_miss_limit = v != nullptr ? std::strtoull(v, nullptr, 0) : 0ULL;
    v = std::getenv("XLT_JIT_DEBUG_PC_START");
    e.dbg_pc_start = v != nullptr ? std::strtoull(v, nullptr, 0) : 0ULL;
    v = std::getenv("XLT_JIT_DEBUG_PC_END");
    e.dbg_pc_end = v != nullptr ? std::strtoull(v, nullptr, 0) : ~0ULL;
    v = std::getenv("XLT_SOFTTLB");
    e.soft_tlb_en = v == nullptr || (v[0] != '\0' && std::strcmp(v, "0") != 0);
    e.opt_override = std::getenv("XLT_OPT") != nullptr;
    v = std::getenv("XLT_TIER");
    e.tiered = !e.opt_override && nonempty(v) && std::strcmp(v, "0") != 0;
    v = std::getenv("XLT_HOT_THRESHOLD");
    e.hot_threshold = v != nullptr ? static_cast<uint32_t>(std::strtoul(v, nullptr, 0)) : 256u;
    v = std::getenv("XLT_JIT_THRESHOLD");
    e.jit_threshold =
        v != nullptr ? static_cast<uint32_t>(std::strtoul(v, nullptr, 0)) : 2u;
    if (e.jit_threshold == 0)
        e.jit_threshold = 1u;
    v = std::getenv("XLT_CHAIN_BUDGET");
    e.raw_chain_budget = v != nullptr ? std::strtoull(v, nullptr, 0) : 64ULL;
    e.trace_window_armed = nonempty(std::getenv("XLT_REGS_TRACE")) ||
                           nonempty(std::getenv("XLT_INSN_TRACE_PC_OFF")) ||
                           nonempty(std::getenv("XLT_INSN_TRACE_LINK")) ||
                           nonempty(std::getenv("XLT_INSN_TRACE_RELVBAR"));
    e.dump_armed = nonempty(std::getenv("XLT_STOP_DUMP_PC")) ||
                   nonempty(std::getenv("XLT_DUMP_AT_PC")) ||
                   nonempty(std::getenv("XLT_DUMP_VA_AT"));
    v = std::getenv("XLT_ORPHAN_RECLAIM_LIMIT");
    if (nonempty(v)) {
        const unsigned long long n = std::strtoull(v, nullptr, 0);
        if (n >= 1ULL)
            e.orphan_reclaim_limit = static_cast<uint64_t>(n);
    }
    e.disp_prof = std::getenv("XLT_DISP_PROF") != nullptr;
    v = std::getenv("XLT_ASYNC_JIT");
    e.async_jit = nonempty(v) && std::strcmp(v, "0") != 0;
    v = std::getenv("XLT_ASYNC_PROMOTE");
    /* Tier-2 hot-block promotion on the async worker pool: ~5% faster boot and keeps
     * long-lived userland blocks from stalling a vCPU for ~90ms; XLT_ASYNC_PROMOTE=0 restores
     * the synchronous path. */
    e.async_promote = !(nonempty(v) && std::strcmp(v, "0") == 0);
    v = std::getenv("XLT_ASYNC_WORKERS");
    if (nonempty(v)) {
        const unsigned long n = std::strtoul(v, nullptr, 0);
        if (n >= 1 && n <= 4)
            e.async_workers = static_cast<unsigned>(n);
    }
    v = std::getenv("XLT_SHARED_BEFORE_TIER0");
    e.shared_before_tier0 = !(nonempty(v) && std::strcmp(v, "0") == 0);
    v = std::getenv("XLT_L2_SKIP_SHARED");
    e.l2_skip_shared = nonempty(v) && std::strcmp(v, "0") != 0;
    v = std::getenv("XLT_HWMMU");
    e.hw_mmu = nonempty(v) && std::strcmp(v, "0") != 0;
    v = std::getenv("XLT_HWMMU_AP_ONLY");
    e.hw_mmu_ap_only = !(nonempty(v) && std::strcmp(v, "0") == 0);
    return e;
}

/* 2026-12: asynchronous JIT compile (XLT_ASYNC_JIT=1, tiered mode only).  A worker thread
 * compiles a missing block while the vCPU keeps interpreting it with P2; the result is
 * installed on a later dispatch of the same block key. */
struct AsyncCompileState {
    std::atomic<bool> done{false};
    BlockFn fn = nullptr;
    void *fast_fn = nullptr;
    void *pic_fn = nullptr;
    uint64_t insns = 0;
    uint8_t tier = 0;
    uint8_t backend = 0;
    uint64_t extra_pa[4] = {};
    uint8_t extra_pa_count = 0;
    Jit::Timing timing{};
    std::string error;
};

struct AsyncPool {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::function<void()>> queue;
    std::vector<std::thread> threads;
    bool stop = false;

    void submit(std::function<void()> job, unsigned worker_count)
    {
        std::lock_guard<std::mutex> lk(mu);
        if (threads.empty()) {
            const unsigned n = worker_count == 0 ? 1u : worker_count;
            for (unsigned i = 0; i < n; ++i)
                threads.emplace_back([this]() { worker_loop(); });
        }
        queue.push_back(std::move(job));
        cv.notify_one();
    }

    void worker_loop()
    {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [this]() { return stop || !queue.empty(); });
                if (stop && queue.empty())
                    return;
                job = std::move(queue.front());
                queue.pop_front();
            }
            job();
        }
    }

    ~AsyncPool()
    {
        {
            std::lock_guard<std::mutex> lk(mu);
            stop = true;
        }
        cv.notify_all();
        for (auto &t : threads) {
            if (t.joinable())
                t.join();
        }
    }
};

struct LibXlt::Impl {
    HostOps host;
    /* 2026-12: env snapshot, see RunEnvSnapshot. */
    RunEnvSnapshot run_env = parse_run_env();
    bool watch_reg_applied = false;
    bool sampling_configured = false;
    /* M1.4a: the RAM region a block is compiled against. `baked` means the host pointer is an
     * immediate in generated code (region table path) and the block must not read
     * xlt_sym_ram; the legacy single window keeps the runtime symbol so its behaviour is
     * bit-identical. */
    struct RamMap {
        uint8_t *host = nullptr;
        uint64_t base = 0;
        uint64_t size = 0;
        /* >= 0: index into the published region table (host pointer loaded at run time). */
        int index = -1;
    };
    RamMap ram_map_for(uint64_t pc) const
    {
        if (host.ram_regions != nullptr && host.ram_region_count != 0) {
            for (unsigned i = 0; i < host.ram_region_count; i++) {
                const HostOps::RamRegion &r = host.ram_regions[i];
                if (r.host != nullptr && pc - r.base < r.size) {
                    return {r.host, r.base, r.size, static_cast<int>(i)};
                }
            }
        }
        return {host.ram, host.ram_base, host.ram_size, -1};
    }
    /* Physical-address lookup for MMU-on translations: the host region that covers
     * pa.  Returns a null host when no host-backed RAM region covers pa. */
    RamMap ram_map_for_pa(uint64_t pa) const
    {
        if (host.ram_regions != nullptr && host.ram_region_count != 0) {
            for (unsigned i = 0; i < host.ram_region_count; i++) {
                const HostOps::RamRegion &r = host.ram_regions[i];
                if (r.host != nullptr && pa - r.base < r.size) {
                    return {r.host, r.base, r.size, static_cast<int>(i)};
                }
            }
        }
        return {nullptr, 0, 0, -1};
    }
    /* M1.32bu: guards creation/initialisation of `jit` and the one-time publication of
     * `ram_region_hosts`.  vCPU threads of one engine can enter run_impl() together; without
     * this lock both could create the Jit and call Jit::init() concurrently (double init of
     * the same LLJIT).  Lock order: jit_init_mu -> Jit's internal mutex; never the reverse. */
    std::mutex jit_init_mu;
    std::vector<void *> ram_region_hosts;
    std::unique_ptr<Jit> jit;
    std::unique_ptr<JitTlbState> soft_tlb;
    std::unique_ptr<JitChainState> chain_state;
    std::unique_ptr<JitDirectEdgeRegistry> direct_edges;
    struct Vcpu {
        CpuRegs *regs = nullptr;
        std::unique_ptr<P2Engine> p2;
        /* M1.5a: a host kick wakes this vCPU from a WFI/WFE slice end. Never a halt. */
        std::atomic<int> kick_pending{0};
        /* M1.5c: PSCI power state. The boot CPU is ON; the others are OFF until CPU_ON. */
        bool on = false;
        /* M1.32bk: host line levels delivered before p2 exists.  A sink callback (GIC
         * update) can arrive on another vCPU's thread while this vCPU has not yet run its
         * first slice; the level must be latched here and applied when p2 is created. */
        int pending_irq_level = 0;
        int pending_fiq_level = 0;
        /* M9.1: per-vCPU KVM hardware MMU handle (null when XLT_HWMMU=0 or SEP AP-only). */
        std::unique_ptr<hwmmu::KvmVcpu> hwmmu_vcpu;
        bool hwmmu_init_attempted = false;
    };
    std::vector<std::unique_ptr<Vcpu>> vcpus;

    /* M1.32al: logical vCPU identity for a host that runs one LibXlt per guest vCPU (the
     * QEMU accelerator). Such an engine has a single local vCPU (index 0), so the local
     * table index/count would make every guest CPU look like CPU0 (MPIDR_EL1, exception
     * trace cpu=, TLB epoch tag, GIC routing). set_vcpu_index() pins the real guest
     * number and VM-wide count instead. */
    bool vcpu_identity_override = false;
    unsigned vcpu_identity_index = 0;
    unsigned vcpu_identity_count = 1;
    unsigned logical_vcpu_index(std::size_t local) const
    {
        return vcpu_identity_override ? vcpu_identity_index + static_cast<unsigned>(local)
                                      : static_cast<unsigned>(local);
    }
    unsigned logical_vcpu_count() const
    {
        return vcpu_identity_override ? vcpu_identity_count
                                      : static_cast<unsigned>(vcpus.size());
    }

    /* M1.32be: MPIDR_EL1 mp-affinity override.  Kept separate from the logical vCPU
     * identity above: the index stays the GIC/EXC/TLB/GXF routing identity, while
     * MPIDR_EL1 may need to report the machine's mp-affinity instead (the SEP core has
     * cpu_index 2 but mp-affinity 0).  Applied to existing and later-created engines. */
    bool mpidr_affinity_override = false;
    uint64_t mpidr_affinity = 0;
    void apply_mpidr_affinity(P2Engine *p2) const
    {
        if (mpidr_affinity_override && p2 != nullptr) {
            p2->set_mpidr_affinity(mpidr_affinity);
        }
    }

    /* M1.5c: cooperative PSCI hooks. A host that does not provide its own callbacks (the CLI
     * and the engine tests) gets real CPU_ON semantics inside the process: the target vCPU is
     * reset to the PSCI entry state and marked on, and its next run_vcpu() slice starts at
     * the entry point with x0 = context_id. */
    static int psci_cpu_on_hook(unsigned cpu, uint64_t entry, uint64_t context, void *opaque)
    {
        auto *impl = static_cast<Impl *>(opaque);
        if (impl == nullptr || cpu >= impl->vcpus.size())
            return -6; /* PSCI_NOT_PRESENT */
        Vcpu &vc = *impl->vcpus[cpu];
        if (vc.on)
            return -3; /* PSCI_ALREADY_ON */
        if (vc.p2 != nullptr) {
            vc.p2->reset_for_cpu_on();
            vc.p2->set_slice_mode(true);
        }
        vc.regs->pc = entry;
        vc.regs->x[0] = context;
        vc.regs->halted = 0;
        vc.regs->exit_code = 0;
        vc.on = true;
        return 0;
    }

    static int psci_affinity_hook(unsigned cpu, void *opaque)
    {
        auto *impl = static_cast<Impl *>(opaque);
        if (impl == nullptr || cpu >= impl->vcpus.size())
            return 1; /* OFF */
        return impl->vcpus[cpu]->on ? 0 : 1;
    }
    P2Engine *p2 = nullptr; /* current vCPU's engine (non-owning) */
    /* Per-engine halt flag: AP and SEP live in one process and must not stop each other. */
    std::atomic<int> halt_requested{0};
    /* M1.27: host CPU-model identification registers (XLT_ID_* order). */
    uint64_t host_id_regs[16] = {};
    bool host_id_regs_valid = false;
    /* M1.32aa: kernel entry kept here so a vCPU engine created later (CPU_ON, SEP) gets the
     * same anchor instead of starting from the pc heuristic. */
    uint64_t kernel_entry_pc = 0;
    std::unique_ptr<MmuCache> mmu_cache;
    bool run_started = false;
    bool jit_ready = false;
    uint64_t slice_end = 0;
    Stats stats;
    CodeCacheStats cache_stats;
    uint64_t chain_bump_page = 0;
    uint64_t chain_bump_cep = 0;
    uint64_t chain_bump_tlbep = 0;
    uint64_t chain_bump_mode = 0;
    uint64_t chain_bump_space = 0;
    uint64_t chain_space_asid = 0;
    uint64_t chain_space_base = 0;
    uint64_t chain_space_gen = 0;
    uint64_t chain_space_other = 0;
    uint64_t chain_prev_base = 0, chain_prev_asid = 0, chain_prev_gen = 0, chain_prev_asid_gen = 0;
    uint64_t chain_bump_ic = 0;
    uint64_t chain_bump_force = 0;
    uint64_t chain_bump_zero = 0;
    uint64_t chain_bump_top = 0;
    uint64_t wall_ns_value = 0;
    uint64_t translate_ns_value = 0;
    uint64_t pass_ns_value = 0;
    uint64_t codegen_ns_value = 0;
    uint64_t codegen_obj_ns_value = 0;
    uint64_t load_ns_value = 0;
    uint64_t diskput_ns_value = 0;
    uint64_t opt_jit_ns_value = 0;
    uint64_t dispatch_count = 0;
    uint64_t last_pc = 0;
    /* ENGINE_LOST_PC bookkeeping: when a block hands back no successor (or the
     * guest stops at XLT_STOP_PC) keep the register state and a short ring of
     * recent block transitions instead of exiting silently. */
    struct LostPc {
        uint64_t events = 0;
        uint64_t pc = 0;
        uint64_t next = 0;
        uint64_t hist_pc[8] = {};
        uint64_t hist_next[8] = {};
        unsigned hist_pos = 0;
        void note(uint64_t p, uint64_t n)
        {
            hist_pc[hist_pos] = p;
            hist_next[hist_pos] = n;
            hist_pos = (hist_pos + 1) & 7u;
        }
    } lost_pc;

    void report_lost_pc(const char *reason, uint64_t pc, uint64_t next, const CpuRegs *regs)
    {
        lost_pc.events++;
        stats.lost_pc_events++;
        lost_pc.pc = pc;
        lost_pc.next = next;
        std::fprintf(stderr,
                     "XLT ENGINE_LOST_PC reason=%s pc=%016llx next=%016llx sp=%016llx nzcv=%08x\n",
                     reason, (unsigned long long)pc, (unsigned long long)next,
                     (unsigned long long)regs->sp, regs->nzcv);
        for (unsigned i = 0; i < 31; i += 4) {
            std::fprintf(stderr, "XLT ENGINE_LOST_PC regs");
            for (unsigned j = i; j < i + 4 && j < 31; j++)
                std::fprintf(stderr, " x%u=%016llx", j, (unsigned long long)regs->x[j]);
            std::fprintf(stderr, "\n");
        }
        for (unsigned i = 0; i < 8; i++) {
            const unsigned slot = (lost_pc.hist_pos + i) & 7u;
            if (lost_pc.hist_pc[slot] == 0 && lost_pc.hist_next[slot] == 0)
                continue;
            std::fprintf(stderr,
                         "XLT ENGINE_LOST_PC hist[%u] pc=%016llx successor=%016llx\n", i,
                         (unsigned long long)lost_pc.hist_pc[slot],
                         (unsigned long long)lost_pc.hist_next[slot]);
        }
        std::fflush(stderr);
    }

    uint64_t run_begin_ns = 0;
    /* Last periodic XLT_CACHE_STATS emission; lives on the engine so the interval keeps
     * counting across the accel's per-slice run_vcpu calls instead of restarting each slice. */
    uint64_t last_stats_emit_ns = 0;
    uint64_t prev_emit_lookups = 0;
    uint64_t prev_emit_chains = 0;
    uint64_t prev_emit_opt_ns = 0;
    FILE *stats_fp = nullptr;
    bool close_stats_fp = false;
    bool emit_final_stats = false;

    /* Async JIT state.  Declared last so ~Impl runs AsyncPool's destructor (joining compile
     * workers) before the maps holding worker state and the JIT/TLB/chain objects die. */
    std::unordered_map<BlockKey, std::shared_ptr<AsyncCompileState>, BlockKeyHash> async_compiles;
    std::unordered_map<BlockKey, std::shared_ptr<AsyncCompileState>, BlockKeyHash> async_promotes;
    std::atomic<uint32_t> async_promote_pending{0};
    AsyncPool async_pool;

    static Impl *active_stats_impl;
    static bool stats_atexit_registered;

    static void emit_cache_stats(Impl *impl, uint64_t cur_pc, uint64_t now, bool is_final)
    {
        if (impl == nullptr || impl->stats_fp == nullptr)
            return;
        const CodeCacheStats &cs = impl->cache_stats;
        const double elapsed_s = static_cast<double>(now - impl->run_begin_ns) / 1e9;
        const uint64_t stlb_hits = impl->soft_tlb != nullptr ? impl->soft_tlb->tlb_hits : 0;
        const uint64_t stlb_misses = impl->soft_tlb != nullptr ? impl->soft_tlb->tlb_misses : 0;
        const uint64_t stlb_fills = impl->soft_tlb != nullptr ? impl->soft_tlb->tlb_fills : 0;
        const uint64_t stlb_flushes = impl->soft_tlb != nullptr ? impl->soft_tlb->tlb_flushes : 0;
        const uint64_t stlb_selective =
            impl->soft_tlb != nullptr ? impl->soft_tlb->tlb_selective : 0;
        const uint64_t ptw = impl->p2 != nullptr ? impl->p2->ptw_walks() : 0;
        const uint64_t live = impl->jit != nullptr ? impl->jit->live_modules() : cs.live_modules;
        const uint64_t reclaimed =
            impl->jit != nullptr ? impl->jit->reclaimed_modules() : cs.modules_reclaimed;
        const uint64_t chains =
            impl->chain_state != nullptr ? impl->chain_state->chained_hops : cs.chained_hops;
        const uint64_t chain_misses =
            impl->chain_state != nullptr ? impl->chain_state->chain_misses : cs.chain_misses;
        const uint64_t chain_gen =
            impl->chain_state != nullptr ? impl->chain_state->active_epoch_mode : 0;
        const uint64_t disk_hits =
            impl->jit != nullptr ? impl->jit->disk_cache_hits() : cs.disk_cache_hits;
        const uint64_t disk_writes =
            impl->jit != nullptr ? impl->jit->disk_cache_writes() : cs.disk_cache_writes;
        const uint64_t d_lookups = cs.lookups - impl->prev_emit_lookups;
        const uint64_t d_chains = chains - impl->prev_emit_chains;
        const double d_opt_ms =
            static_cast<double>(impl->opt_jit_ns_value - impl->prev_emit_opt_ns) / 1e6;
        impl->prev_emit_lookups = cs.lookups;
        impl->prev_emit_chains = chains;
        impl->prev_emit_opt_ns = impl->opt_jit_ns_value;
        const uint64_t cm_ret = impl->chain_state != nullptr ? impl->chain_state->chain_miss_kind[0] : 0;
        const uint64_t cm_br = impl->chain_state != nullptr ? impl->chain_state->chain_miss_kind[1] : 0;
        const uint64_t cm_blr = impl->chain_state != nullptr ? impl->chain_state->chain_miss_kind[2] : 0;
        const uint64_t cm_sx = impl->chain_state != nullptr ? impl->chain_state->chain_miss_kind[3] : 0;
        const uint64_t cm_ss = impl->chain_state != nullptr ? impl->chain_state->chain_miss_kind[4] : 0;
        const uint64_t cm_lde = impl->chain_state != nullptr ? impl->chain_state->chain_miss_kind[5] : 0;
        const uint64_t cm_lind = impl->chain_state != nullptr ? impl->chain_state->chain_miss_kind[6] : 0;
        std::fprintf(
            impl->stats_fp,
            "XLTCACHE t=%.3f pc=%016llx lookups=%llu l1_hits=%llu l2_hits=%llu misses=%llu "
            "recompiles=%llu promotes=%llu epoch_flushes=%llu live=%llu reclaimed=%llu "
            "translate_ns=%llu pass_ns=%llu codegen_ns=%llu obj_ns=%llu load_ns=%llu diskput_ns=%llu opt_jit_ns=%llu softtlb_hits=%llu softtlb_misses=%llu fills=%llu "
            "flushes=%llu sel_flushes=%llu ptw=%llu p2_steps=%llu sync_faults=%llu chains=%llu chain_misses=%llu "
            "chain_gen=%llu chain_flushes=%llu bump_page=%llu bump_cep=%llu bump_tlbep=%llu bump_mode=%llu tlb_ep=%llu cep=%llu mode=%u tier0=%llu disk_hits=%llu disk_writes=%llu d_lookups=%llu "
            "d_chains=%llu d_opt_ms=%.1f "
            "ic_gen=%llu ic_bumps=%llu ver_calls=%llu ver_fails=%llu full_hashes=%llu fp_calls=%llu "
            "c_dir=%llu c_vld_m=%llu c_vld_l=%llu c_oth_m=%llu c_oth_l=%llu sh_hits=%llu "
            "e_dir=%llu e_vld=%llu e_oth=%llu "
            "cm_ret=%llu cm_br=%llu cm_blr=%llu cm_sx=%llu cm_ss=%llu cm_lde=%llu cm_lind=%llu%s\n",
            elapsed_s, static_cast<unsigned long long>(cur_pc),
            static_cast<unsigned long long>(cs.lookups),
            static_cast<unsigned long long>(cs.l1_hits),
            static_cast<unsigned long long>(cs.l2_hits),
            static_cast<unsigned long long>(cs.misses),
            static_cast<unsigned long long>(cs.recompiles),
            static_cast<unsigned long long>(cs.tier_promotions),
            static_cast<unsigned long long>(cs.epoch_flushes),
            static_cast<unsigned long long>(live), static_cast<unsigned long long>(reclaimed),
            static_cast<unsigned long long>(impl->translate_ns_value),
            static_cast<unsigned long long>(impl->pass_ns_value),
            static_cast<unsigned long long>(impl->codegen_ns_value),
            static_cast<unsigned long long>(impl->codegen_obj_ns_value),
            static_cast<unsigned long long>(impl->load_ns_value),
            static_cast<unsigned long long>(impl->diskput_ns_value),
            static_cast<unsigned long long>(impl->opt_jit_ns_value),
            static_cast<unsigned long long>(stlb_hits),
            static_cast<unsigned long long>(stlb_misses),
            static_cast<unsigned long long>(stlb_fills),
            static_cast<unsigned long long>(stlb_flushes),
            static_cast<unsigned long long>(stlb_selective), static_cast<unsigned long long>(ptw),
            static_cast<unsigned long long>(cs.p2_steps),
            static_cast<unsigned long long>(cs.sync_faults),
            static_cast<unsigned long long>(chains),
            static_cast<unsigned long long>(chain_misses),
            static_cast<unsigned long long>(chain_gen),
            static_cast<unsigned long long>(impl->cache_stats.chain_flushes),
            static_cast<unsigned long long>(impl->chain_bump_page),
            static_cast<unsigned long long>(impl->chain_bump_cep),
            static_cast<unsigned long long>(impl->chain_bump_tlbep),
            static_cast<unsigned long long>(impl->chain_bump_mode),
            static_cast<unsigned long long>(impl->soft_tlb != nullptr ? impl->soft_tlb->tlb_epoch : 0),
            static_cast<unsigned long long>(impl->p2->code_epoch()),
            static_cast<unsigned>(impl->p2->mmu_mode()),
            static_cast<unsigned long long>(cs.tier0_blocks),
            static_cast<unsigned long long>(disk_hits),
            static_cast<unsigned long long>(disk_writes),
            static_cast<unsigned long long>(d_lookups), static_cast<unsigned long long>(d_chains),
            d_opt_ms,
            static_cast<unsigned long long>(impl->p2 != nullptr ? impl->p2->ic_verify_gen() : 0),
            static_cast<unsigned long long>(cs.ic_iallu_bumps),
            static_cast<unsigned long long>(cs.verify_calls),
            static_cast<unsigned long long>(cs.verify_fails),
            static_cast<unsigned long long>(cs.full_page_hashes),
            static_cast<unsigned long long>(cs.code_fp_calls),
            static_cast<unsigned long long>(cs.compiled_direct),
            static_cast<unsigned long long>(cs.compiled_vecld_mini),
            static_cast<unsigned long long>(cs.compiled_vecld_llvm),
            static_cast<unsigned long long>(cs.compiled_other_mini),
            static_cast<unsigned long long>(cs.compiled_other_llvm),
            static_cast<unsigned long long>(cs.shared_direct_hits),
            static_cast<unsigned long long>(cs.exec_direct),
            static_cast<unsigned long long>(cs.exec_vecld_fb),
            static_cast<unsigned long long>(cs.exec_other_fb),
            static_cast<unsigned long long>(cm_ret),
            static_cast<unsigned long long>(cm_br),
            static_cast<unsigned long long>(cm_blr),
            static_cast<unsigned long long>(cm_sx),
            static_cast<unsigned long long>(cm_ss),
            static_cast<unsigned long long>(cm_lde),
            static_cast<unsigned long long>(cm_lind),
            is_final ? " final=1" : "");
        std::fflush(impl->stats_fp);
    }

    static void emit_at_exit()
    {
        Impl *impl = active_stats_impl;
        if (impl == nullptr || !impl->emit_final_stats)
            return;
        impl->emit_final_stats = false;
        active_stats_impl = nullptr;
        emit_cache_stats(impl, impl->last_pc, now_ns(), true);
        if (impl->close_stats_fp && impl->stats_fp != nullptr) {
            std::fclose(impl->stats_fp);
            impl->stats_fp = nullptr;
            impl->close_stats_fp = false;
        }
    }
};

LibXlt::Impl *LibXlt::Impl::active_stats_impl = nullptr;
bool LibXlt::Impl::stats_atexit_registered = false;

LibXlt::LibXlt(const HostOps &ops) : impl_(std::make_unique<Impl>())
{
    hwmmu_audit_init_once();
    impl_->host = ops;
    set_host_ops(&impl_->host);
    /* M1.5a: only the standalone CLI owns process signals. A QEMU accelerator kicks vCPU
     * threads with SIGUSR1 (SIG_IPI); installing any handler there turned a kick into a guest
     * halt for every engine in the process. */
    if (!ops.host_owns_signals) {
        install_halt_signal_handlers();
    }
}

LibXlt::~LibXlt()
{
    if (Impl::active_stats_impl == impl_.get()) {
        Impl::active_stats_impl = nullptr;
    }
    if (host_ops() == &impl_->host) {
        set_host_ops(nullptr);
    }
}

bool LibXlt::init(std::string *error)
{
    std::lock_guard<std::mutex> init_lk(impl_->jit_init_mu);
    if (impl_->jit == nullptr) {
        impl_->jit = std::make_unique<Jit>();
    }
    if (!impl_->jit_ready) {
        /* Publish the region host pointers before init(): translated code reads them through
         * the xlt_sym_ram_regions symbol, which keeps cached objects relocatable. */
        if (impl_->host.ram_regions != nullptr && impl_->host.ram_region_count != 0 &&
            impl_->ram_region_hosts.empty()) {
            impl_->ram_region_hosts.reserve(impl_->host.ram_region_count);
            for (unsigned i = 0; i < impl_->host.ram_region_count; i++) {
                impl_->ram_region_hosts.push_back(impl_->host.ram_regions[i].host);
            }
            impl_->jit->set_ram_region_table(impl_->ram_region_hosts.data(),
                                             impl_->ram_region_hosts.size());
        }
        if (!impl_->jit->init(error)) {
            return false;
        }
        impl_->jit_ready = true;
    }
    return true;
}

BlockFn LibXlt::get(uint64_t pc, uint64_t *instruction_count, std::string *error)
{
    Impl::RamMap map = impl_->ram_map_for(pc);
    {
        /* M1.32bu: serialise the one-time fallback publication against a concurrent init(). */
        std::lock_guard<std::mutex> init_lk(impl_->jit_init_mu);
        /* CLI / single-RAM embedders never call set_ram_region_table(); translated code still
         * reads the region table through xlt_sym_ram_regions, so publish a one-entry fallback
         * instead of letting the generated code load from a null table. */
        if (impl_->ram_region_hosts.empty() && map.host != nullptr) {
            impl_->ram_region_hosts.push_back(map.host);
            impl_->jit->set_ram_region_table(impl_->ram_region_hosts.data(), 1);
            map.index = 0;
        }
    }
    return impl_->jit->get(pc, map.host, map.base, map.size, instruction_count, error,
                           TranslateOptions{}, map.index);
}

int LibXlt::run_impl(std::size_t vcpu_index, CpuRegs *regs, uint64_t budget_instructions,
                     bool trace, Stats *stats, std::string *error, int *slice_reason)
{
    if (impl_->vcpus.empty()) {
        if (add_vcpu(regs) < 0) {
            if (error != nullptr) {
                *error = "xlt: cannot register vCPU";
            }
            return -1;
        }
        vcpu_index = 0;
    }
    if (vcpu_index >= impl_->vcpus.size()) {
        if (error != nullptr) {
            *error = "xlt: bad vCPU index";
        }
        return -1;
    }
    Impl::Vcpu &vc = *impl_->vcpus[vcpu_index];
    regs = vc.regs;
    /* M1.32bs: default-off host crash diagnostics.  The first slice installs the handlers
     * when XLT_CRASH_DIAG is set; the identity is per-thread and refreshed on every slice. */
    crash_diag_install_once();
    crash_diag_set_thread_engine(impl_->logical_vcpu_index(vcpu_index),
                                 impl_->logical_vcpu_count());
    /* In slice mode the per-slice budget is enforced by slice_end so a slice can return
     * kSliceBudget without being reported as an engine error; the per-call hard limit only
     * applies to the top-level run(). */
    const uint64_t max_instructions = slice_reason != nullptr ? 0 : budget_instructions;
    /* M1.4a: several engines (e.g. an AP engine and a SEP engine) can share one host thread and
     * interleave slices, while the JIT trampolines and the P2 engine resolve their host through
     * process-wide state. Republish this engine's host ops and P2 context on every entry. */
    set_host_ops(&impl_->host);
    if (impl_->p2 != nullptr) {
        impl_->p2->make_current();
    }
    {
        /* M1.32bu: the first slice of two vCPU threads can race here.  Serialise creation and
         * init; the rest of the slice (Jit::get / P2) is guarded per component. */
        std::lock_guard<std::mutex> init_lk(impl_->jit_init_mu);
        if (impl_->jit == nullptr) {
            impl_->jit = std::make_unique<Jit>();
        }
        if (!impl_->jit_ready) {
            /* Jit::init() rebuilds both LLJIT instances and their ThreadSafeContext, which would
             * orphan every module already registered in the code cache; in slice mode a vCPU
             * re-enters run_impl thousands of times, so initialise exactly once. */
            if (!impl_->jit->init(error)) {
                return -1;
            }
            impl_->jit_ready = true;
        }
    }
    if (!impl_->sampling_configured) {
        impl_->sampling_configured = true;
        sampling_configure();
    }
    sampling_arm_thread();
    sampling_maybe_snapshot();
    const bool top_level = !impl_->run_started;
    if (top_level) {
        impl_->run_started = true;
        impl_->stats = Stats{};
        impl_->cache_stats = CodeCacheStats{};
        impl_->translate_ns_value = 0;
        impl_->pass_ns_value = 0;
        impl_->codegen_ns_value = 0;
        impl_->codegen_obj_ns_value = 0;
        impl_->load_ns_value = 0;
        impl_->diskput_ns_value = 0;
        impl_->opt_jit_ns_value = 0;
        impl_->dispatch_count = 0;
    }

    struct DCacheEntry {
        uint64_t pc;
        BlockFn fn;
        uint64_t insns;
        bool mmu;
        uint64_t gen;
    };
    /* M1.6: per-thread dispatch cache — run_impl can execute on two host threads at once.
     * Cleared by generation bump instead of a per-slice memset: the accel calls run_vcpu
     * every slice, and wiping 8192 entries there cost ~19 us of every WFI slice. */
    static thread_local std::unique_ptr<DCacheEntry[]> dc_storage;
    if (!dc_storage) dc_storage = std::make_unique<DCacheEntry[]>(1u << 13);
    DCacheEntry *const dc = dc_storage.get();
    static thread_local uint64_t dc_gen = 0;
    const uint64_t cur_dc_gen = ++dc_gen;

    if (impl_->soft_tlb == nullptr) {
        impl_->soft_tlb = std::make_unique<JitTlbState>();
    } else if (top_level) {
        /* Reset counters and bump tlb_epoch so prior run's entries are O(1) invalidated
         * while keeping the JitTlbState address stable for the lifetime of LibXlt. */
        impl_->soft_tlb->tlb_epoch += 16ULL;
        impl_->soft_tlb->tlb_epoch_hi += 16ULL;
        impl_->soft_tlb->tlb_epoch_el0 += 16ULL;
        impl_->soft_tlb->tlb_epoch_el0_hi += 16ULL;
        impl_->soft_tlb->tlb_hits = 0;
        impl_->soft_tlb->tlb_misses = 0;
        impl_->soft_tlb->tlb_fills = 0;
        impl_->soft_tlb->tlb_flushes = 0;
        impl_->soft_tlb->ptw_walks = 0;
    }
    if (impl_->chain_state == nullptr) {
        impl_->chain_state = std::make_unique<JitChainState>();
        impl_->chain_state->active_epoch_mode = 1;
        impl_->direct_edges = std::make_unique<JitDirectEdgeRegistry>();
        impl_->chain_state->direct_edges = impl_->direct_edges.get();
    } else if (top_level) {
        impl_->chain_state->active_epoch_mode++;
        if (impl_->chain_state->active_epoch_mode == 0)
            impl_->chain_state->active_epoch_mode = 1;
        impl_->chain_state->budget = 0;
        impl_->chain_state->chained_hops = 0;
        impl_->chain_state->chained_insns = 0;
        impl_->chain_state->chain_misses = 0;
        for (auto &k : impl_->chain_state->chain_miss_kind) k = 0;
    }
    impl_->soft_tlb->chain_state = impl_->chain_state.get();
    impl_->soft_tlb->excl_line_mask_ptr = &xlt_excl_line_mask;
    if (vc.p2 == nullptr) {
        vc.p2 = std::make_unique<P2Engine>(&impl_->host, regs, impl_->soft_tlb.get());
        vc.p2->set_chain_state(impl_->chain_state.get());
        if (impl_->host_id_regs_valid)
            vc.p2->set_id_regs(impl_->host_id_regs, 16);
        vc.p2->set_cpu(impl_->logical_vcpu_index(vcpu_index), impl_->logical_vcpu_count());
        impl_->apply_mpidr_affinity(vc.p2.get());
        vc.p2->set_slice_mode(slice_reason != nullptr);
        if (vc.pending_irq_level != 0 || vc.pending_fiq_level != 0) {
            vc.p2->set_irq_level(false, vc.pending_irq_level != 0);
            vc.p2->set_irq_level(true, vc.pending_fiq_level != 0);
            vc.pending_irq_level = 0;
            vc.pending_fiq_level = 0;
        }
    }
    impl_->p2 = vc.p2.get();
    /* M1.6: release this thread's engine binding on every exit path from the slice. */
    struct EngineSlotGuard {
        P2Engine *engine;
        ~EngineSlotGuard()
        {
            if (engine != nullptr)
                engine->clear_current();
        }
    } engine_slot_guard{impl_->p2};
    impl_->p2->make_current();
    if (impl_->run_env.hw_mmu && !vc.hwmmu_init_attempted) {
        vc.hwmmu_init_attempted = true;
        const unsigned cid = impl_->logical_vcpu_index(vcpu_index);
        const bool is_sep = (cid >= 8u);
        if (!impl_->run_env.hw_mmu_ap_only || !is_sep) {
            void *arena_base = nullptr;
            size_t arena_size = 0;
            if (direct_jit_primary_arena(&arena_base, &arena_size)) {
                std::string kerr;
                auto vm = hwmmu::KvmVm::get_or_create_shared(impl_->host, arena_base, arena_size,
                                                             &kerr);
                if (vm) {
                    vc.hwmmu_vcpu = hwmmu::KvmVcpu::create(vm, cid, &kerr);
                    if (vc.hwmmu_vcpu) {
                        impl_->p2->set_hwmmu_vcpu(vc.hwmmu_vcpu.get());
                        impl_->p2->sync_hwmmu_state();
                    } else if (hwmmu_debug_enabled()) {
                        std::fprintf(stderr, "xlt-hwmmu: vCPU %u KvmVcpu::create failed: %s\n", cid,
                                     kerr.c_str());
                    }
                } else if (hwmmu_debug_enabled()) {
                    std::fprintf(stderr, "xlt-hwmmu: vCPU %u KvmVm failed: %s\n", cid, kerr.c_str());
                }
            }
        }
    }
    if (slice_reason != nullptr) {
        impl_->slice_end = budget_instructions == 0
                               ? std::numeric_limits<uint64_t>::max()
                               : impl_->stats.instructions_executed + budget_instructions;
    }

    uint64_t pc = regs->pc;
    const uint64_t begin = now_ns();
    impl_->run_begin_ns = begin;
    impl_->last_pc = pc;
    impl_->prev_emit_lookups = 0;
    impl_->prev_emit_chains = 0;
    impl_->prev_emit_opt_ns = 0;

    const RunEnvSnapshot &re = impl_->run_env;
    const uint64_t stop_pc = re.stop_pc;
    const bool has_stop_pc = re.has_stop_pc;
    /* M1.17 diagnostics for the iBoot 0xe4fe abort:
     *  - XLT_STOP_BEFORE_PC=<pc>: print the full register file when the guest is about to
     *    execute that PC, then stop (pre-state, unlike XLT_STOP_PC which stops on arrival).
     *  - XLT_BR_TRACE=1: log any control transfer whose target is below 0x10000 (a low
     *    branch target is never legitimate code) with prev PC and x0..x30.  Frequency is
     *    low by construction, so it is safe on a 76k-exception boot. */
    const uint64_t stop_before_pc = re.stop_before_pc;
    const bool has_stop_before = re.has_stop_before;
    /* XLT_WATCH_PC=<pc>: block-level watch for integration bring-up.  The region split
     * (stop_split_pc) makes the PC a block boundary, chaining is disabled so every
     * iteration passes the dispatcher, and the first XLT_WATCH_LIMIT (default 200) hits
     * print the full register file.  Low frequency by construction. */
    const uint64_t watch_pc = re.watch_pc;
    const uint64_t watch_limit = re.watch_limit;
    uint64_t watch_hits = 0;
    /* XLT_PA_LOG_PC: JIT-path counterpart of the P2 XLT_FETCH_LOG_PC.  Chaining is disabled
     * so the PC reaches the dispatcher, and the engine reports VA->PA plus 64 instruction
     * bytes through the live mapping. */
    /* A value shorter than 16 hex digits is a *prefix* pattern (XLT_PA_LOG_PC=0xfffffe00),
     * because hot PCs in the real VM keep a fixed page offset but randomise the high bits.
     * parse_run_env() computes the mask/want pair once per engine. */
    const uint64_t pa_log_pc = re.pa_log_pc;
    const uint64_t pa_log_mask = re.pa_log_mask;
    const uint64_t pa_log_want = re.pa_log_want;
    const unsigned long pa_log_limit = re.pa_log_limit;
    unsigned long pa_log_hits = 0;
    auto pa_log_match = [&](uint64_t addr) {
        return pa_log_pc != 0 && (addr & pa_log_mask) == pa_log_want;
    };
    bool pa_logged = false;
    const bool br_trace = re.br_trace;

    const uint64_t after_pc = re.after_pc;
    bool after_hit = false;

    /* M1.17: XLT_P2_AFTER_PC_OFF=<offset from VBAR> switches to the interpreter once the guest
     * reaches VBAR+offset (the iBoot image base is randomised, VBAR+offset is not), and
     * XLT_WATCH_REG=<n> then reports every interpreter instruction that changes x[n]. */
    if (re.has_watch_reg && !impl_->watch_reg_applied) {
        impl_->p2->set_watch_reg(re.watch_reg);
        impl_->watch_reg_applied = true;
    }
    const uint64_t watch_arm_off = re.watch_arm_off;
    const uint64_t watch_arm_pc = re.watch_arm_pc;
    const uint64_t watch_skip = re.watch_skip;
    /* Process-static: a run slice is a short function call, so arming state must survive
     * across slices (otherwise every slice re-arms and SKIP loses its meaning). */
    static bool watch_armed = watch_arm_off == std::numeric_limits<uint64_t>::max() &&
                              watch_arm_pc == std::numeric_limits<uint64_t>::max();
    static uint64_t watch_arms = 0;
    /* M1.17: JIT block-level watch — compares x[watch_reg] before/after every compiled block and
     * prints the block that changed it (no interpreter switch, so the guest keeps its rate).
     * Arming (optional): XLT_WATCH_ARM_PC=<abs pc> or XLT_WATCH_ARM_OFF=<pc-vbar offset> with
     * XLT_WATCH_ARM_SKIP=<n> to skip earlier images that share the same offset. */
    auto watch_block_report = [&](uint64_t blk, uint64_t oldv, uint64_t newv, uint64_t vbar) {
        std::fprintf(stderr,
                     "xlt: WATCHBLK x%d blk=0x%llx off=0x%llx old=0x%llx new=0x%llx sp=0x%llx\n",
                     impl_->p2->watch_reg(), (unsigned long long)blk,
                     (unsigned long long)(blk - vbar), (unsigned long long)oldv,
                     (unsigned long long)newv, (unsigned long long)regs->sp);
        for (int i = 0; i < 24; i++) {
            uint64_t pa = 0;
            uint32_t fsc = 0;
            if (impl_->p2->mmu_on()) {
                if (!impl_->p2->mmu_translate_fetch(blk + 4ULL * (uint64_t)i, &pa, &fsc))
                    break;
            } else {
                pa = blk + 4ULL * (uint64_t)i;
            }
            if (impl_->host.read_mem == nullptr)
                break;
            const uint32_t word = static_cast<uint32_t>(
                impl_->host.read_mem(impl_->host.opaque, pa, sizeof(word)));
            std::fprintf(stderr, "xlt:   +0x%02x %08x\n", i * 4u, word);
        }
    };
    auto watch_block = [&](uint64_t blk, uint64_t oldv, bool after) {
        if (!after || impl_->p2->watch_reg() < 0 || !watch_armed)
            return;
        const uint64_t newv = regs->x[impl_->p2->watch_reg()];
        if (newv == oldv)
            return;
        uint64_t vb = 0;
        impl_->p2->sysreg_read(0xc600, &vb);
        watch_block_report(blk, oldv, newv, vb);
    };
    auto watch_arm_check = [&](uint64_t blk) {
        if (watch_armed)
            return;
        uint64_t vb = 0;
        impl_->p2->sysreg_read(0xc600, &vb);
        if (vb < 0xff00000000000000ULL)
            return;
        bool hit = false;
        if (watch_arm_pc != std::numeric_limits<uint64_t>::max())
            hit = blk >= watch_arm_pc;
        else if (watch_arm_off != std::numeric_limits<uint64_t>::max())
            hit = blk >= vb + watch_arm_off;
        if (hit && watch_arms++ >= watch_skip) {
            watch_armed = true;
            std::fprintf(stderr, "xlt: WATCH-ARMED blk=0x%llx vbar=0x%llx skip=%llu\n",
                         (unsigned long long)blk, (unsigned long long)vb,
                         (unsigned long long)watch_skip);
        }
    };
    const uint64_t after_off = re.after_off;
    const bool has_after_off = re.has_after_off;

    auto dump_gprs = [&](const char *tag, uint64_t at, uint64_t prev, CpuRegs *r) {
        std::fprintf(stderr, "xlt: %s at=%016llx prev=%016llx sp=%016llx nzcv=%08x\n", tag,
                     (unsigned long long)at, (unsigned long long)prev,
                     (unsigned long long)r->sp, r->nzcv);
        for (unsigned base = 0; base < 31; base += 8) {
            char line[512];
            size_t off = 0;
            for (unsigned i = base; i < base + 8 && i < 31; i++)
                off += static_cast<size_t>(std::snprintf(line + off, sizeof(line) - off,
                                                         "x%u=%016llx ", i,
                                                         (unsigned long long)r->x[i]));
            std::fprintf(stderr, "xlt: %s   %s\n", tag, line);
        }
    };

    const bool cache_stats_en = re.cache_stats_en;
    const uint64_t stats_interval_ns = re.stats_interval_ns;
    FILE *stats_fp = stderr;
    bool close_stats_fp = false;
    if (!re.stats_file.empty()) {
        FILE *f = std::fopen(re.stats_file.c_str(), "a");
        if (f != nullptr) {
            stats_fp = f;
            close_stats_fp = true;
        }
    }
    uint64_t &last_stats_ns = impl_->last_stats_emit_ns;
    if (last_stats_ns == 0)
        last_stats_ns = begin;
    impl_->stats_fp = stats_fp;
    impl_->close_stats_fp = close_stats_fp;
    impl_->emit_final_stats = cache_stats_en || stats_interval_ns != 0;
    if (impl_->emit_final_stats) {
        Impl::active_stats_impl = impl_.get();
        if (!Impl::stats_atexit_registered) {
            Impl::stats_atexit_registered = true;
            std::atexit(Impl::emit_at_exit);
        }
    }

    auto emit_cache_stats_line = [&](uint64_t cur_pc, uint64_t now, bool is_final = false) {
        impl_->last_pc = cur_pc;
        Impl::emit_cache_stats(impl_.get(), cur_pc, now, is_final);
        if (is_final) {
            impl_->emit_final_stats = false;
            if (Impl::active_stats_impl == impl_.get()) {
                Impl::active_stats_impl = nullptr;
            }
        }
    };

    auto close_stats = [&]() {
        impl_->emit_final_stats = false;
        if (Impl::active_stats_impl == impl_.get()) {
            Impl::active_stats_impl = nullptr;
        }
        if (close_stats_fp && stats_fp != nullptr) {
            std::fclose(stats_fp);
            stats_fp = stderr;
            close_stats_fp = false;
            impl_->stats_fp = nullptr;
            impl_->close_stats_fp = false;
        }
    };

    const uint64_t debug_miss_limit = re.debug_miss_limit;
    const uint64_t dbg_pc_start = re.dbg_pc_start;
    const uint64_t dbg_pc_end = re.dbg_pc_end;
    uint64_t debug_dispatches = 0;

    if (impl_->p2->jit_mmu_enabled()) {
        /* P3.2/P3.3 two-level keyed code cache + 3-table Inline SoftTLB + tiered opt.
         * L1 direct-mapped + L2 hash map keyed by (va, pa, mmu_mode, code_epoch). */
        const bool soft_tlb_en = re.soft_tlb_en;
        const bool opt_override = re.opt_override;
        /* Tier promotion is opt-in (XLT_TIER=1): a promoted block is recompiled from
         * scratch, and on real firmware the second compile dominated the run (15 s of a
         * 25 s boot, 755 promotions x ~20 ms) while the measured throughput gain was
         * negative.  Non-tiered blocks are compiled once with the lean hot pipeline. */
        const bool tiered = re.tiered;
        const bool async_jit = re.async_jit && tiered;
        const bool async_promote = async_jit || (re.async_promote && tiered);
        const uint32_t hot_threshold = re.hot_threshold;
        uint32_t jit_threshold = re.jit_threshold;
        const bool shared_before_tier0 = re.shared_before_tier0;
        const bool l2_skip_shared = re.l2_skip_shared;
        const uint64_t raw_chain_budget = re.raw_chain_budget;
        /* Per-instruction traces live in the interpreter and need the dispatcher to see
         * every pc inside the window.  Chaining would musttail straight into a traced block
         * (and a warm cached block may not even carry the window split), so disable it. */
        const bool trace_window_armed = re.trace_window_armed;
        /* Dump channels (M1.30): the stop-dump / dump-at / dump-va-at hooks run in the
         * dispatcher at block boundaries.  Chaining would musttail straight into the next
         * block and skip that hook (and the dump pc split would be invisible), so disable
         * chaining while any such channel is armed. */
        const bool dump_armed = re.dump_armed;
        const bool chain_enabled =
            raw_chain_budget > 0 && !has_stop_pc && !trace_window_armed && !dump_armed &&
            after_pc == std::numeric_limits<uint64_t>::max() && debug_miss_limit == 0 && !trace &&
            !sampling_pc_enabled;
        const uint64_t chain_budget = chain_enabled ? raw_chain_budget : 0ULL;
        const bool count_tlb_hits = cache_stats_en;
        static const bool fast_dispatch_hooks_env = []() -> bool {
            const char *v = std::getenv("XLT_FAST_DISPATCH_HOOKS");
            return v == nullptr || v[0] == '\0' || std::strcmp(v, "0") != 0;
        }();
        const P2Engine::DispatchFastHooks fh = impl_->p2->fast_dispatch_hooks();
        const bool fast_hooks_base =
            fast_dispatch_hooks_env && fh.fast_eligible && !trace_window_armed && !dump_armed &&
            !re.disp_prof && watch_pc == 0 && pa_log_limit == 0 && watch_armed;

        /* The keyed block cache is shared by every vCPU and survives slice boundaries; only
         * a new top-level run resets the epoch bookkeeping. */
        if (impl_->mmu_cache == nullptr) {
            impl_->mmu_cache = std::make_unique<MmuCache>();
        }
        MmuCache &mc = *impl_->mmu_cache;
        auto encode_chain_epoch = [](uint64_t gen, uint8_t m, uint64_t space) -> uint64_t {
            /* The space token (per-ASID / TTBR1 generation, see
             * P2Engine::chain_space_token) is mixed into the tag so a context switch, TLBI
             * ASIDE1 or TTBR0 base change only invalidates the chains of that address space
             * while the kernel's TTBR1 chain entries stay valid. */
            uint64_t v = space ^ (gen * 0x9E3779B97F4A7C15ULL) ^
                         (static_cast<uint64_t>(m & 7u) * 0xD6E8FEB86659FD93ULL);
            v ^= v >> 30;
            v *= 0xBF58476D1CE4E5B9ULL;
            v ^= v >> 27;
            v *= 0x94D049BB133111EBULL;
            v ^= v >> 31;
            if (v == 0 || v == kChainForceInvalidEpoch)
                v ^= 2ULL;
            return v;
        };
        /* For the hwmmu KVM backend, EL1 with PAN=0 (mode 1) and PAN=1 (mode 2) share
         * identical generated code; the shadow CR3/root switch is done by the ring-0
         * monitor via SWITCH_VIEW.  Keying the chain epoch on the PAN bit makes every
         * copy_{to,from}_user toggle invalidate the whole kernel chain, so unify 1/2. */
        auto chain_epoch_mode = [&](uint8_t m) -> uint8_t {
            if ((m == 1u || m == 2u) && impl_->p2 != nullptr &&
                impl_->p2->hwmmu_vcpu() != nullptr && !hwmmu_el0_only_enabled())
                return 1u;
            return m;
        };
        auto shared_epoch_for = [&](uint8_t m) -> uint64_t {
            const uint8_t em = chain_epoch_mode(m);
            /* Shared-cache validity is enforced per entry by Ring-0 stage-1
             * validation + selective host clears, not by wholesale gen bumps. */
            return encode_chain_epoch(1ULL, em, 0ULL);
        };
        if (!mc.started) {
            mc.started = true;
            mc.reclaimed_epoch = impl_->p2->code_epoch();
            mc.last_ic_verify_gen = impl_->p2->ic_verify_gen();
            mc.chain_gen++;
            if (mc.chain_gen == 0)
                mc.chain_gen = 1;
            for (auto &g : mc.chain_gen_by_mode)
                g = mc.chain_gen;
            mc.shared_gen = mc.chain_gen;
            mc.chain_last_cepoch = mc.reclaimed_epoch;
            mc.chain_last_tlb_epoch = impl_->soft_tlb->tlb_epoch;
            mc.chain_last_code_gen = impl_->soft_tlb->code_gen;
            mc.chain_last_p2_epoch = impl_->p2->chain_epoch();
            mc.chain_last_mode = impl_->p2->mmu_mode();
            mc.chain_last_space = 0;
            const uint8_t init_mode = chain_epoch_mode(mc.chain_last_mode);
            const uint64_t init_ep = encode_chain_epoch(
                mc.chain_gen_by_mode[init_mode & 7u], init_mode, 0);
            __atomic_store_n(&impl_->chain_state->active_epoch_mode, init_ep, __ATOMIC_RELEASE);
        } else if (top_level) {
            impl_->chain_bump_top++;
            /* A fresh top-level run invalidates every cached block through the epoch. */
            mc.tier0_hits.clear();
            /* Async state may outlive the run: drop only finished results, workers still
             * reference the shared state through their own shared_ptr. */
            for (auto it = impl_->async_compiles.begin();
                 it != impl_->async_compiles.end();) {
                if (it->second->done.load(std::memory_order_acquire))
                    it = impl_->async_compiles.erase(it);
                else
                    ++it;
            }
            for (auto it = impl_->async_promotes.begin();
                 it != impl_->async_promotes.end();) {
                if (it->second->done.load(std::memory_order_acquire)) {
                    impl_->async_promote_pending.fetch_sub(1, std::memory_order_relaxed);
                    it = impl_->async_promotes.erase(it);
                } else {
                    ++it;
                }
            }
            mc.seen_vas.clear();
            mc.invalid_pages.clear();
            mc.l2.clear();
            mc.l2_by_va_page.clear();
            mc.l2_by_pa_page.clear();
            mc.verified_page_hashes.clear();
            mc.pa_sweep_state.clear();
            std::fill(mc.l1.begin(), mc.l1.end(), L1Set{});
            mc.reclaimed_epoch = impl_->p2->code_epoch();
            mc.l1_code_epoch = mc.reclaimed_epoch;
            mc.last_ic_verify_gen = impl_->p2->ic_verify_gen();
            mc.chain_gen++;
            if (mc.chain_gen == 0)
                mc.chain_gen = 1;
            for (auto &g : mc.chain_gen_by_mode)
                g = mc.chain_gen;
            mc.shared_gen = mc.chain_gen;
            mc.chain_last_cepoch = mc.reclaimed_epoch;
            mc.chain_last_tlb_epoch = impl_->soft_tlb->tlb_epoch;
            mc.chain_last_code_gen = impl_->soft_tlb->code_gen;
            mc.chain_last_p2_epoch = impl_->p2->chain_epoch();
            mc.chain_last_mode = impl_->p2->mmu_mode();
            mc.chain_last_space = 0;
            const uint8_t init_mode = chain_epoch_mode(mc.chain_last_mode);
            const uint64_t init_ep = encode_chain_epoch(
                mc.chain_gen_by_mode[init_mode & 7u], init_mode, 0);
            __atomic_store_n(&impl_->chain_state->active_epoch_mode, init_ep, __ATOMIC_RELEASE);
            mc.fault_streak = 0;
        }
        auto &l1 = mc.l1;
        const uint32_t l1_mask = static_cast<uint32_t>(l1.size() - 1u);
        auto &l2 = mc.l2;
        auto &l2_by_va_page = mc.l2_by_va_page;
        auto &l2_by_pa_page = mc.l2_by_pa_page;
        auto &verified_page_hashes = mc.verified_page_hashes;
        auto &pa_sweep_state = mc.pa_sweep_state;
        auto &tier0_hits = mc.tier0_hits;
        auto &seen_vas = mc.seen_vas;
        auto &invalid_pages = mc.invalid_pages;
        auto &orphan_evictions = mc.orphan_evictions;
        auto &reclaimed_epoch = mc.reclaimed_epoch;
        auto &last_ic_verify_gen = mc.last_ic_verify_gen;
        auto &chain_gen = mc.chain_gen;
        auto &chain_last_cepoch = mc.chain_last_cepoch;
        auto &chain_last_tlb_epoch = mc.chain_last_tlb_epoch;
        auto &chain_last_code_gen = mc.chain_last_code_gen;
        auto &chain_last_p2_epoch = mc.chain_last_p2_epoch;
        auto &chain_last_mode = mc.chain_last_mode;
        auto &chain_last_space = mc.chain_last_space;
        auto &fault_streak = mc.fault_streak;

        /* M1.22b: fingerprint of the block's first guest bytes, recomputed per dispatch and
         * folded into the block key (and the persistent-cache key via make_opts). */
        uint64_t cur_code_fp = 0;
        static thread_local uint64_t tls_kvm_ns = 0;
static const bool g_lprof_en = []() -> bool {
    const char *v = std::getenv("XLT_HWMMU_LPROF");
    return v != nullptr && v[0] != '\0' && v[0] != '0';
}();
static thread_local uint64_t tls_lf_pre = 0, tls_lf_prep = 0, tls_lf_post = 0, tls_lf_tail = 0;
static thread_local uint64_t tls_lf_prev_t4 = 0;
        static thread_local uint64_t tls_cm_abs = 0, tls_cm_exact = 0, tls_cm_otherep = 0, tls_cm_stale = 0;
        static thread_local uint64_t tls_sh_ins[4] = {}, tls_sh_exact = 0, tls_sh_empty = 0, tls_sh_stale = 0, tls_sh_rr = 0;
        static thread_local uint64_t tls_sh_ep[5] = {};
        static thread_local uint64_t tls_kvm_calls = 0;
        static thread_local uint64_t tls_kvm_insns = 0;
        static thread_local uint64_t tls_hw_ins = 0, tls_hw_evict = 0, tls_hw_nonkvm_clr = 0;
        static thread_local uint64_t tls_hw_pg_inv = 0, tls_hw_pg_l1clr = 0;
        static thread_local uint64_t tls_hw_rg_inv = 0, tls_hw_rg_l1clr = 0;
        static thread_local uint64_t tls_hw_ic_chg = 0, tls_hw_ic_l1clr = 0;
        static thread_local uint64_t tls_hw_dirty_ev = 0, tls_hw_ic_ops = 0, tls_hw_tlbi_ops = 0;
        static thread_local uint64_t tls_hw_tlbi_ovf = 0, tls_hw_tlbi_ovf_max = 0;
        auto make_opts = [&](bool mmu_now, uint64_t pa, uint64_t cepoch, uint8_t mode,
                             uint8_t tier) -> TranslateOptions {
            TranslateOptions opts;
            opts.jit_mmu = true;
            opts.mmu_on = mmu_now;
            opts.soft_tlb = soft_tlb_en && mmu_now && mode >= 1 && mode <= 3;
            opts.opt_tier = tier;
            opts.mmu_mode = mode;
            opts.pa_page = pa & ~0xfffULL;
            opts.code_epoch = cepoch;
            opts.code_fp = cur_code_fp;
            if (opts.soft_tlb) {
                opts.tlb_state = impl_->soft_tlb.get();
                opts.tlb_table = &impl_->soft_tlb->tables[mode - 1][0];
                opts.tlb_epoch_ptr = &impl_->soft_tlb->tlb_epoch;
                opts.tlb_hits_ptr = count_tlb_hits ? &impl_->soft_tlb->tlb_hits : nullptr;
            }
            if (chain_enabled && watch_pc == 0) {
                opts.chain_state = impl_->chain_state.get();
            }
            opts.page_splits = &impl_->cache_stats.page_splits;
            /* Debug PC hook: split the region at XLT_STOP_PC / XLT_P2_AFTER_PC so those PCs
             * are block boundaries even inside a straight-line JIT run. */
            if (watch_pc != 0)
                opts.stop_split_pc = watch_pc;
            else if (has_stop_pc)
                opts.stop_split_pc = stop_pc;
            else if (after_pc != std::numeric_limits<uint64_t>::max())
                opts.stop_split_pc = after_pc;
            /* XLT_DUMP_AT_PC: also split there, so the JIT dispatch hook sees the pc and the
             * dump fires on the batch path too (the anchor is set by then). */
            if (impl_->p2 != nullptr)
                opts.dump_split_pc = impl_->p2->dump_split_va();
            if (impl_->p2 != nullptr) {
                opts.regs_split_lo = impl_->p2->regs_split_lo();
                opts.regs_split_hi = impl_->p2->regs_split_hi();
            }
            return opts;
        };

        auto reclaim_stale_epochs = [&](uint64_t cur_epoch) {
            if (cur_epoch <= reclaimed_epoch)
                return;
            l2.clear();
            l2_by_va_page.clear();
            l2_by_pa_page.clear();
            verified_page_hashes.clear();
            pa_sweep_state.clear();
            std::fill(l1.begin(), l1.end(), L1Set{});
            mc.l1_code_epoch = cur_epoch;
            tier0_hits.clear();
            if (impl_->chain_state->direct_edges != nullptr)
                impl_->chain_state->direct_edges->clear();
            impl_->jit->reclaim_before(cur_epoch);
            impl_->cache_stats.epoch_flushes++;
            impl_->cache_stats.modules_reclaimed = impl_->jit->reclaimed_modules();
            impl_->cache_stats.live_modules = impl_->jit->live_modules();
            reclaimed_epoch = cur_epoch;
        };

        auto full_page_hash_cached = [&](uint64_t pa_pg) -> uint64_t {
            pa_pg &= ~0xfffULL;
            auto it = verified_page_hashes.find(pa_pg);
            if (it != verified_page_hashes.end())
                return it->second;
            const uint64_t h = code_full_page_hash(impl_->p2, pa_pg);
            if (cache_stats_en) impl_->cache_stats.full_page_hashes++;
            verified_page_hashes.emplace(pa_pg, h);
            return h;
        };

        auto verify_cached_block = [&](const CachedBlock &cb, uint64_t pa_pg) -> bool {
            if (cache_stats_en) impl_->cache_stats.verify_calls++;
            if (cb.extra_pa_count == 0xffu || cb.pa_page_hash == 0) {
                if (cache_stats_en) impl_->cache_stats.verify_fails++;
                return false;
            }
            if (full_page_hash_cached(pa_pg) != cb.pa_page_hash) {
                if (cache_stats_en) impl_->cache_stats.verify_fails++;
                return false;
            }
            for (uint8_t i = 0; i < cb.extra_pa_count; ++i) {
                if (cb.extra_hash[i] == 0 ||
                    full_page_hash_cached(cb.extra_pa[i]) != cb.extra_hash[i]) {
                    if (cache_stats_en) impl_->cache_stats.verify_fails++;
                    return false;
                }
            }
            return true;
        };

        auto index_l2_entry = [&](const BlockKey &k, const CachedBlock &cb) {
            l2_by_va_page[k.va & ~0xfffULL].push_back(k);
            l2_by_pa_page[k.pa & ~0xfffULL].push_back(k);
            if (cb.extra_pa_count <= 4u) {
                for (uint8_t i = 0; i < cb.extra_pa_count; ++i)
                    l2_by_pa_page[cb.extra_pa[i] & ~0xfffULL].push_back(k);
            }
        };

        auto evict_l2_keys = [&](std::vector<BlockKey> &keys) {
            for (const BlockKey &k : keys) {
                auto it = l2.find(k);
                if (it != l2.end()) {
                    l2.erase(it);
                    orphan_evictions++;
                }
                const uint32_t sidx =
                    static_cast<uint32_t>(((k.va >> 2) ^ (k.va >> 16) ^
                                           (static_cast<uint64_t>(k.mmu_mode) * 0x9e37ULL)) &
                                          l1_mask);
                const uint64_t vm = CompactL1Slot::make_va_mode(k.va, k.mmu_mode);
                const uint32_t fp32 = CompactL1Slot::fold_fp32(k.code_fp);
                for (unsigned w = 0; w < 4; ++w) {
                    CompactL1Slot &cw = l1[sidx].way[w];
                    if (cw.entry != nullptr && cw.va_mode == vm && cw.pa == k.pa &&
                        cw.code_fp32 == fp32)
                        cw.entry = nullptr;
                }
            }
        };

        const uint64_t orphan_reclaim_limit = re.orphan_reclaim_limit;

        bool diag_halted = false;
        /* WFE back-off: consecutive yields before a short sleep (env override for tuning). */
        static const unsigned wfe_backoff = [] {
            const char *v = std::getenv("XLT_WFE_BACKOFF");
            const long n = v != nullptr ? std::strtol(v, nullptr, 0) : 64;
            return static_cast<unsigned>(n > 0 ? n : 1);
        }();
        unsigned wfe_yields = 0;
        /* XLT_DISP_PROF: default-off per-segment dispatch timing (M1.13 throughput work). */
        const bool disp_prof = re.disp_prof;
        uint64_t prof_pre = 0, prof_call = 0, prof_post = 0, prof_loop_ts = 0;
        JitDirectEdge *patch_edge = nullptr;
        impl_->chain_state->pending_patch_edge = nullptr;

        /* ---- 2026-12 async JIT helpers (see XLT_ASYNC_JIT) ---- */
        auto add_jit_timing = [&](const Jit::Timing &t) {
            impl_->translate_ns_value += t.translate_ns;
            impl_->pass_ns_value += t.pass_ns;
            impl_->codegen_ns_value += t.codegen_ns;
            impl_->codegen_obj_ns_value += t.codegen_obj_ns;
            impl_->load_ns_value += t.load_ns;
            impl_->diskput_ns_value += t.diskput_ns;
            impl_->opt_jit_ns_value += t.opt_jit_ns;
        };
        auto run_tier0_block = [&]() -> int {
            uint64_t step_cap = 64ULL;
            if (max_instructions != 0) {
                const uint64_t rem =
                    max_instructions > impl_->stats.instructions_executed
                        ? (max_instructions - impl_->stats.instructions_executed)
                        : 0ULL;
                if (rem == 0) {
                    if (error != nullptr) {
                        *error = "instruction limit exceeded at " + hex_value(pc);
                    }
                    close_stats();
                    return -1;
                }
                step_cap = std::min<uint64_t>(step_cap, rem);
            }
            regs->pc = pc;
            uint64_t stepped = 0;
            if (impl_->p2->step_block(step_cap, &stepped, error) != 0) {
                close_stats();
                return -1;
            }
            impl_->stats.instructions_executed += stepped;
            impl_->stats.blocks_executed++;
            impl_->cache_stats.lookups--;
            impl_->cache_stats.tier0_blocks++;
            impl_->dispatch_count++;
            if (stats_interval_ns != 0 && (impl_->dispatch_count & 63ULL) == 0) {
                const uint64_t now = now_ns();
                if (now - last_stats_ns >= stats_interval_ns) {
                    emit_cache_stats_line(regs->pc, now);
                    last_stats_ns = now;
                }
            }
            if (max_instructions != 0 &&
                impl_->stats.instructions_executed > max_instructions) {
                if (error != nullptr) {
                    *error = "instruction limit exceeded at " + hex_value(pc);
                }
                close_stats();
                return -1;
            }
            if (regs->halted != 0)
                return 1;
            pc = regs->pc;
            patch_edge = nullptr;
            return 0;
        };
        auto submit_async_job = [&](const BlockKey &key, uint64_t job_pc, uint64_t job_pa,
                                    uint64_t job_cepoch, uint8_t job_mode, bool job_mmu_now,
                                    uint8_t job_tier, bool promotion) -> bool {
            if (promotion) {
                if (impl_->async_promotes.find(key) != impl_->async_promotes.end())
                    return true;
            } else {
                if (impl_->async_compiles.find(key) != impl_->async_compiles.end())
                    return true;
                if (impl_->async_compiles.size() >= 8192u) {
                    for (auto it = impl_->async_compiles.begin();
                         it != impl_->async_compiles.end();) {
                        if (it->second->done.load(std::memory_order_acquire))
                            it = impl_->async_compiles.erase(it);
                        else
                            ++it;
                    }
                }
            }
            /* The worker thread has no vCPU thread-local state: it can fetch guest code
             * only from the host RAM region handed to Jit::get.  MMU-on translations fetch
             * by physical address (entry page only), so pick the region covering pa_page;
             * MMU-off translations fetch by (identity) pc plus up to the longest
             * straight-line block (256 instructions).  When the region table cannot cover
             * the fetch, decline the async job: the caller then compiles synchronously on
             * the vCPU thread, where p2_read_phys_u32 / xlt_host_probe_read can serve any
             * physical page.  (Before this check, a kernel block at a PA outside the legacy
             * single-window map was translated from zero words into an all-UDF block that
             * fell back to P2 at every instruction: boot hung right after iBoot.) */
            Impl::RamMap map{};
            if (job_mmu_now) {
                const uint64_t pa_pg = job_pa & ~0xfffULL;
                map = impl_->ram_map_for_pa(pa_pg);
                if (map.host == nullptr || pa_pg < map.base ||
                    pa_pg + 0x1000ULL > map.base + map.size)
                    return false;
            } else {
                map = impl_->ram_map_for(job_pc);
                if (map.host == nullptr || job_pc < map.base ||
                    job_pc + 257ULL * 4ULL > map.base + map.size)
                    return false;
            }
            auto st = std::make_shared<AsyncCompileState>();
            st->tier = job_tier;
            TranslateOptions opts = make_opts(job_mmu_now, job_pa, job_cepoch, job_mode, job_tier);
            opts.out_tier = &st->tier;
            opts.out_backend = &st->backend;
            opts.out_fast_code = &st->fast_fn;
            opts.out_pic_code = &st->pic_fn;
            opts.out_extra_pages = st->extra_pa;
            opts.out_extra_page_count = &st->extra_pa_count;
            /* The worker must not touch the vCPU's statistics counters. */
            opts.page_splits = nullptr;
            Jit *jit = impl_->jit.get();
            AsyncCompileState *raw = st.get();
            impl_->async_pool.submit(
                [jit, raw, job_pc, map, opts]() {
                    std::string err;
                    uint64_t insns = 0;
                    BlockFn fn = jit->get(job_pc, map.host, map.base, map.size, &insns, &err, opts,
                                          map.index);
                    raw->fn = fn;
                    raw->insns = insns;
                    raw->error = std::move(err);
                    raw->timing = jit->timing();
                    raw->done.store(true, std::memory_order_release);
                },
                re.async_workers);
            if (promotion) {
                impl_->async_promotes.emplace(key, st);
                impl_->async_promote_pending.fetch_add(1, std::memory_order_relaxed);
            } else {
                impl_->async_compiles.emplace(key, st);
            }
            return true;
        };
        auto poll_promotion = [&](const BlockKey &key, BlockFn &fn_ref, void *&fast_fn_ref,
                                  void *&pic_fn_ref, uint64_t &insns_ref,
                                  uint8_t &tier_ref, uint64_t &active_chain_ep) -> bool {
            auto pit = impl_->async_promotes.find(key);
            if (pit == impl_->async_promotes.end())
                return false;
            auto st = pit->second;
            if (!st->done.load(std::memory_order_acquire))
                return false;
            impl_->async_promotes.erase(pit);
            impl_->async_promote_pending.fetch_sub(1, std::memory_order_relaxed);
            add_jit_timing(st->timing);
            if (st->fn == nullptr)
                return false;
            fn_ref = st->fn;
            fast_fn_ref = st->fast_fn;
            pic_fn_ref = st->pic_fn;
            insns_ref = st->insns;
            tier_ref = 2;
            impl_->cache_stats.tier_promotions++;
            impl_->cache_stats.live_modules = impl_->jit->live_modules();
            /* Promotion swaps in newer valid code for this PC; existing chain entries still
             * target the older valid block, so do not retire every vCPU's chain epoch. */
            return true;
        };
        auto clear_shared_for_pc = [&](uint64_t va) {
            auto *sh = vc.hwmmu_vcpu
                           ? reinterpret_cast<HwMmuSharedSlot *>(
                                 vc.hwmmu_vcpu->shared_code_raw())
                           : nullptr;
            if (sh == nullptr)
                return;
            const uint32_t sidx = static_cast<uint32_t>(
                ((va >> 2) ^ (va >> 16)) & HWMMU_SHARED_SET_MASK);
            HwMmuSharedSlot *sset = &sh[sidx * HWMMU_SHARED_WAYS];
            for (uint32_t w = 0; w < HWMMU_SHARED_WAYS; ++w) {
                if (__atomic_load_n(&sset[w].key_va, __ATOMIC_RELAXED) == va) {
                    __atomic_store_n(&sset[w].key_epoch, 0ULL, __ATOMIC_RELEASE);
                    __atomic_store_n(&sset[w].key_va, 0ULL, __ATOMIC_RELEASE);
                }
            }
        };
        auto sweep_pa_page = [&](uint64_t pa_pg, uint64_t sweep_ic_gen) -> bool {
            auto pit = l2_by_pa_page.find(pa_pg);
            if (pit == l2_by_pa_page.end())
                return true;
            const uint64_t cur_pg_hash = full_page_hash_cached(pa_pg);
            if (cur_pg_hash != 0) {
                auto sit = pa_sweep_state.find(pa_pg);
                if (sit != pa_sweep_state.end() && sit->second.hash == cur_pg_hash &&
                    sit->second.ic_gen == sweep_ic_gen)
                    return true;
            }
            auto &vec = pit->second;
            size_t write_idx = 0;
            for (size_t i = 0; i < vec.size(); ++i) {
                auto lit = l2.find(vec[i]);
                if (lit == l2.end())
                    continue;
                if (lit->second.verified_ic_gen != sweep_ic_gen) {
                    if (!verify_cached_block(lit->second, lit->first.pa & ~0xfffULL)) {
                        clear_shared_for_pc(lit->first.va);
                        l2.erase(lit);
                        orphan_evictions++;
                        continue;
                    }
                    lit->second.verified_ic_gen = sweep_ic_gen;
                }
                if (cur_pg_hash != 0 && (lit->first.pa & ~0xfffULL) == pa_pg &&
                    lit->second.pa_page_hash != 0 &&
                    lit->second.pa_page_hash != cur_pg_hash) {
                    clear_shared_for_pc(lit->first.va);
                    l2.erase(lit);
                    orphan_evictions++;
                    continue;
                }
                vec[write_idx++] = vec[i];
            }
            vec.resize(write_idx);
            if (orphan_evictions >= orphan_reclaim_limit) {
                impl_->p2->bump_code_epoch();
                orphan_evictions = 0;
                return false;
            }
            if (cur_pg_hash != 0)
                pa_sweep_state[pa_pg] = PaSweepState{cur_pg_hash, sweep_ic_gen};
            return true;
        };
        static const bool shared_direct_en = []() -> bool {
            const char *sd = std::getenv("XLT_SHARED_DIRECT");
            if (sd != nullptr && sd[0] != '\0' && std::strcmp(sd, "0") == 0)
                return false;
            const char *dp = std::getenv("XLT_DIRECT_PIC");
            if (dp != nullptr && dp[0] != '\0' && std::strcmp(dp, "0") == 0)
                return false;
            const char *dj = std::getenv("XLT_DIRECT_JIT");
            if (dj != nullptr && dj[0] != '\0' && std::strcmp(dj, "0") == 0)
                return false;
            return true;
        }();
        static const bool direct_trace_env = std::getenv("XLT_BLOCK_TRACE") != nullptr ||
                                             std::getenv("XLT_CALL_TRACE") != nullptr ||
                                             std::getenv("XLT_STORE_TRACE") != nullptr ||
                                             std::getenv("XLT_LAST_PCS") != nullptr;
        static const DirectFastEnterFn fast_enter_tbl[4] = {
            nullptr,
            direct_jit_enter_pic_fn(1),
            direct_jit_enter_pic_fn(2),
            direct_jit_enter_pic_fn(3),
        };
        static const bool chain_fast_merge_en = []() -> bool {
            const char *v = std::getenv("XLT_CHAIN_FAST_MERGE");
            return v == nullptr || v[0] == '\0' || std::strcmp(v, "0") != 0;
        }();
        const bool hwmmu_active = (vc.hwmmu_vcpu != nullptr);
        const bool hwmmu_el0_only = hwmmu_el0_only_enabled();
        const uint64_t hwmmu_enter_va =
            hwmmu_active ? direct_jit_hwmmu_enter_tramp_kvm_va() : 0ULL;
        static const uint64_t hwmmu_chain_budget = []() -> uint64_t {
            const char *v = std::getenv("XLT_HWMMU_CHAIN_BUDGET");
            if (v != nullptr && v[0] != '\0') {
                const unsigned long long n = std::strtoull(v, nullptr, 0);
                if (n > 0) return static_cast<uint64_t>(n);
            }
            return 262144ULL;
        }();
        auto *hw_chain =
            hwmmu_active ? reinterpret_cast<JitChainState *>(vc.hwmmu_vcpu->chain_state_raw())
                         : nullptr;
        auto *hw_l1 =
            hwmmu_active ? reinterpret_cast<HwMmuL1Slot *>(vc.hwmmu_vcpu->compact_l1_raw())
                         : nullptr;
        auto *hw_ctrl =
            hwmmu_active ? vc.hwmmu_vcpu->ctrl() : nullptr;
        auto *hw_shared = hwmmu_active
                              ? reinterpret_cast<HwMmuSharedSlot *>(
                                    vc.hwmmu_vcpu->shared_code_raw())
                              : nullptr;
        static thread_local std::unique_ptr<uint8_t[]> hw_l1_rr_storage;
        static thread_local std::unique_ptr<uint8_t[]> hw_chain_rr_storage;
        static thread_local std::unique_ptr<uint8_t[]> hw_shared_rr_storage;
        if (!hw_l1_rr_storage) hw_l1_rr_storage = std::make_unique<uint8_t[]>(kChainBuckets);
        if (!hw_chain_rr_storage) hw_chain_rr_storage = std::make_unique<uint8_t[]>(kChainBuckets);
        if (!hw_shared_rr_storage) hw_shared_rr_storage = std::make_unique<uint8_t[]>(HWMMU_SHARED_SETS);
        uint8_t *const hw_l1_rr = hw_l1_rr_storage.get();
        uint8_t *const hw_chain_rr = hw_chain_rr_storage.get();
        uint8_t *const hw_shared_rr = hw_shared_rr_storage.get();
        static thread_local uint64_t tls_xnext = 0;
        static thread_local uint64_t tls_dbg_hot_pc = 0;
        static thread_local unsigned tls_dbg_hot_n = 0;
        static thread_local uint64_t tls_xcls_b[8] = {};
        static thread_local uint64_t tls_xcls_m[8] = {};
        static thread_local std::unordered_set<uint64_t> tls_epoch_seen[4];
        static thread_local std::unordered_set<uint64_t> tls_demoted_pcs;
        /* COLD_ABORT hot spots: per-fault-PC hit counter for targeted host demotion. */
        static thread_local std::unique_ptr<uint64_t[]> tls_cold_fp_pc_storage;
        static thread_local std::unique_ptr<uint16_t[]> tls_cold_fp_cnt_storage;
        if (!tls_cold_fp_pc_storage) tls_cold_fp_pc_storage = std::make_unique<uint64_t[]>(16384);
        if (!tls_cold_fp_cnt_storage) tls_cold_fp_cnt_storage = std::make_unique<uint16_t[]>(16384);
        uint64_t *const tls_cold_fp_pc = tls_cold_fp_pc_storage.get();
        uint16_t *const tls_cold_fp_cnt = tls_cold_fp_cnt_storage.get();
        /* Index of every PC this thread has ever inserted into the KVM chain/L1 tables,
         * grouped by 4 KiB page.  Page/range invalidations use it to retire only the
         * affected entries instead of scanning 1024 VAs x 10 slots per page. */
        static thread_local std::unordered_map<uint64_t, std::vector<uint64_t>> tls_hw_page_pcs;
        static thread_local std::unordered_set<uint64_t> tls_hw_pc_recorded;
        static thread_local const void *tls_hw_index_owner = nullptr;
        static thread_local uint64_t tls_x_b0rec = 0, tls_x_b0dem = 0, tls_x_b0other = 0;

        auto write_l1_slot = [&](L1Slot &dst, const BlockKey &bk, BlockFn bfn, void *bfast,
                                 void *bpic, uint64_t binsns, uint8_t btier, uint8_t bbackend) {
            const bool is_hwmmu_blk = (bbackend == 5u && bfast != nullptr);
            const bool can_encode_fast =
                is_hwmmu_blk ||
                (bfast != nullptr && bpic != nullptr && chain_fast_merge_en &&
                 bk.mmu_mode >= 1u && bk.mmu_mode <= 3u &&
                 fast_enter_tbl[bk.mmu_mode] != nullptr &&
                 (reinterpret_cast<uintptr_t>(bfast) & 1ULL) == 0ULL);
            dst.va_mode = CompactL1Slot::make_va_mode(bk.va, bk.mmu_mode);
            dst.pa = bk.pa;
            dst.entry = can_encode_fast
                            ? reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(bfast) | 1ULL)
                            : reinterpret_cast<void *>(bfn);
            dst.code_fp32 = CompactL1Slot::fold_fp32(bk.code_fp);
            dst.insns_meta =
                CompactL1Slot::pack_meta(binsns, bbackend, btier, bk.cpu, dst.insns_meta);
        };
        auto install_compiled_cb = [&](const BlockKey &cb_key, BlockFn cb_fn, void *cb_fast_fn,
                                       void *cb_pic_fn, uint64_t cb_insns,
                                       uint8_t cb_tier, uint8_t cb_backend,
                                       const uint64_t *extra_pa_pages,
                                       uint8_t extra_pa_count, uint64_t cb_ic_gen, L1Slot &cb_slot,
                                       uint64_t cb_pa, bool from_shared = false) {
            const uint64_t pa_pg = cb_pa & ~0xfffULL;
            const bool skip_l2 = l2_skip_shared && from_shared && !tiered && cb_backend == 0u &&
                                 extra_pa_count == 0u && cb_fast_fn != nullptr &&
                                 cb_pic_fn != nullptr && cb_key.mmu_mode >= 1u &&
                                 cb_key.mmu_mode <= 3u &&
                                 fast_enter_tbl[cb_key.mmu_mode] != nullptr;
            if (!skip_l2) {
                CachedBlock cb{};
                cb.fn = cb_fn;
                cb.fast_fn = cb_fast_fn;
                cb.pic_fn = cb_pic_fn;
                cb.insns = cb_insns;
                cb.exec_count = 1u;
                cb.tier = cb_tier;
                cb.backend = cb_backend;
                cb.extra_pa_count = extra_pa_count;
                cb.verified_ic_gen = cb_ic_gen;
                cb.pa_page_hash = full_page_hash_cached(pa_pg);
                if (extra_pa_count <= 4u) {
                    for (uint8_t i = 0; i < extra_pa_count; ++i) {
                        cb.extra_pa[i] = extra_pa_pages[i] & ~0xfffULL;
                        cb.extra_hash[i] = full_page_hash_cached(cb.extra_pa[i]);
                    }
                }
                l2.emplace(cb_key, cb);
                index_l2_entry(cb_key, cb);
            }
            /* P2 records every compiled code page for guest IC IVAU/IALLU and
             * cross-engine invalidation (p2_register_compiled_page is a no-op when
             * called from an async compile worker, which has no thread-local
             * P2 engine).  Register on the vCPU thread at install time so sync and
             * async compiles populate the same invalidation sets. */
            impl_->p2->register_compiled_page(cb_key.va, cb_pa);
            for (uint8_t i = 0; i < extra_pa_count && i < 4u; ++i)
                impl_->p2->register_compiled_page(extra_pa_pages[i], extra_pa_pages[i]);
            write_l1_slot(cb_slot, cb_key, cb_fn, cb_fast_fn, cb_pic_fn, cb_insns, cb_tier,
                          cb_backend);
            if (cache_stats_en && !from_shared) {
                if (cb_backend == 0u) impl_->cache_stats.compiled_direct++;
                else if (cb_backend == 1u) impl_->cache_stats.compiled_vecld_mini++;
                else if (cb_backend == 2u) impl_->cache_stats.compiled_vecld_llvm++;
                else if (cb_backend == 3u) impl_->cache_stats.compiled_other_mini++;
                else impl_->cache_stats.compiled_other_llvm++;
            }
            impl_->stats.blocks_translated++;
            impl_->stats.instructions_translated += cb_insns;
            impl_->cache_stats.live_modules = impl_->jit->live_modules();
        };
        while (regs->halted == 0) {
            const uint64_t lf_tt0 = g_lprof_en ? now_ns() : 0;
            if (impl_->p2->take_remote_bcast_pending())
                impl_->p2->wait_remote_shadow_acks();
            {
                static const bool exec_prof_en = []() {
                    const char *v = std::getenv("XLT_EXEC_PROF");
                    return v != nullptr && v[0] != 0 && v[0] != '0';
                }();
                if (__builtin_expect(exec_prof_en, 0)) {
                    static thread_local uint64_t ep_t = 0, ep_i = 0, ep_b = 0;
                    const uint64_t t = now_ns();
                    if (ep_t != 0 && t - ep_t >= 2000000000ULL) {
                        const double dt = (double)(t - ep_t) / 1e9;
                        std::fprintf(stderr,
                                     "[execprof vcpu=%u] dt=%.2fs insns/s=%.1fM blocks/s=%.2fM total_insns=%llu\n",
                                     vcpu_index, dt,
                                     (double)(impl_->stats.instructions_executed - ep_i) / 1e6 / dt,
                                     (double)(impl_->stats.blocks_executed - ep_b) / 1e6 / dt,
                                     (unsigned long long)impl_->stats.instructions_executed);
                        ep_t = t; ep_i = impl_->stats.instructions_executed;
                        ep_b = impl_->stats.blocks_executed;
                    } else if (ep_t == 0) {
                        ep_t = t; ep_i = impl_->stats.instructions_executed;
                        ep_b = impl_->stats.blocks_executed;
                    }
                }
            }
            if (slice_reason != nullptr && impl_->p2->take_off_request()) {
                *slice_reason = kSliceOff;
                break;
            }
            if (slice_reason != nullptr && impl_->stats.instructions_executed >= impl_->slice_end) {
                *slice_reason = kSliceBudget;
                break;
            }
            if (g_k15_any.load(std::memory_order_relaxed)) k15_disp_note(pc);
            if (impl_->vcpus[vcpu_index]->kick_pending.exchange(0, std::memory_order_relaxed) !=
                0) {
                /* M1.5a: a host kick wakes the vCPU (any WFI stall was cleared); it is never a
                 * halt, so the guest keeps running. */
                pc = regs->pc;
                patch_edge = nullptr;
                continue;
            }
            /* M1.30: stop-dump / dump-at / dump-va-at hooks must run on this (the main,
             * chained) dispatch loop too, not only on the plain loop below. */
            impl_->p2->note_dump_pc(pc);
            if (has_stop_before && pc == stop_before_pc) {
                dump_gprs("STOP-BEFORE", pc, impl_->last_pc, regs);
                regs->pc = pc;
                regs->halted = 1;
                regs->exit_code = kDiagHaltExitCode;
                diag_halted = true;
                break;
            }
            if (halt_requested() || (has_stop_pc && pc == stop_pc)) {
                if (has_stop_pc && pc == stop_pc)
                    impl_->report_lost_pc("stop_pc", pc, 0, regs);
                regs->pc = pc;
                regs->halted = 1;
                regs->exit_code = kDiagHaltExitCode;
                if (halt_diag())
                    std::fprintf(stderr, "xlt: HALT-SET-1 pc=%016llx exit=%d\n",
                                 (unsigned long long)regs->pc, (int)regs->exit_code);
                diag_halted = true;
                break;
            }
            if (!after_hit && after_pc != std::numeric_limits<uint64_t>::max() && pc == after_pc) {
                impl_->p2->activate();
                after_hit = true;
            }
            if (impl_->p2->p2_forced()) {
                uint64_t executed = 0;
                if (impl_->p2->run(max_instructions, &executed, error) != 0) {
                    close_stats();
                    return -1;
                }
                impl_->stats.instructions_executed += executed;
                if (regs->halted != 0) {
                    if (regs->exit_code == kDiagHaltExitCode)
                        diag_halted = true;
                    break;
                }
                pc = regs->pc;
                patch_edge = nullptr;
                continue;
            }
            if (impl_->p2->poll_irq((impl_->dispatch_count & 15ULL) == 0)) {
                pc = regs->pc;
                patch_edge = nullptr;
                continue;
            }
            if (slice_reason != nullptr && impl_->p2->take_wfi_yield()) {
                /* WFI: the vCPU is idle and returns to the host.  When a wake event arrives the
                 * wait is complete (KVM "Complete WFI/WFE instructions", TCG trans_WFI advances
                 * PC before parking), so resume at WFI+4: an interrupt taken at the wake boundary
                 * records ELR = WFI+4 and the handler's ERET continues after the wait instead of
                 * re-entering WFI forever (M1.32bv, t153 wfi-stress).  Resume at the wait+4, not
                 * at the block start: replaying the whole block would re-run its loads/stores and
                 * vpiop polls, which is exactly the SEP-ROM livelock the M1.15 work fixed. */
                const uint64_t wait_pc = impl_->p2->wfi_resume_pc();
                regs->pc = wait_pc != 0 ? wait_pc + 4 : pc;
                *slice_reason = kSliceWfi;
                break;
            }
            if (slice_reason != nullptr && impl_->p2->take_wfe_yield()) {
                /* WFE is a pure yield (TCG HELPER(yield) -> EXCP_YIELD): the PC already points
                 * past the wait and no state parks the vCPU.  Bounded back-off keeps a polling
                 * guest from pinning the host thread while it waits for its mailbox. */
                *slice_reason = kSliceWfe;
                if (++wfe_yields >= wfe_backoff) {
                    wfe_yields = 0;
                    const struct timespec delay = {0, 200000};
                    nanosleep(&delay, nullptr);
                }
                break;
            }
            if (impl_->p2->has_illegal_state()) {
                regs->pc = pc;
                if (impl_->p2->step_one(error) != 0) {
                    return -1;
                }
                impl_->stats.instructions_executed++;
                impl_->cache_stats.p2_steps++;
                pc = regs->pc;
                patch_edge = nullptr;
                continue;
            }

            if (has_after_off && !impl_->p2->p2_forced()) {
                uint64_t vb = 0;
                impl_->p2->sysreg_read(0xc600, &vb);
                /* Only the high (kernel/iBoot) mapping is interesting here: the bootROM
                 * installs VBAR at 0x100800 early in boot and would otherwise trip the
                 * offset before the image under study has even been mapped. */
                if (vb >= 0xff00000000000000ULL && pc >= vb + after_off) {
                    std::fprintf(stderr, "xlt: P2-AFTER-OFF pc=%016llx vbar=%016llx\n",
                                 (unsigned long long)pc, (unsigned long long)vb);
                    impl_->p2->set_p2_forced(true);
                }
            }
            const bool mmu_now = impl_->p2->mmu_on();
            uint64_t pa = pc;
            if (hwmmu_debug_enabled()) {
                static int dbg_disp_n = 0;
                if (dbg_disp_n++ < 30)
                    std::fprintf(stderr, "[dbg-disp] pc=%016llx mmu=%d mode=%u\n",
                                 (unsigned long long)pc, (int)mmu_now,
                                 (unsigned)impl_->p2->mmu_mode());
            }
            if (mmu_now) {
                if ((pc & 3ULL) != 0) {
                    regs->pc = pc;
                    if (impl_->p2->step_one(error) != 0) {
                        return -1;
                    }
                    impl_->stats.instructions_executed++;
                    impl_->cache_stats.p2_steps++;
                    pc = regs->pc;
                    patch_edge = nullptr;
                    continue;
                }
                uint32_t fsc = 0;
                if (!impl_->p2->mmu_translate_fetch(pc, &pa, &fsc)) {
                    impl_->p2->deliver_insn_abort(pc, fsc);
                    impl_->cache_stats.sync_faults++;
                    if (++fault_streak > 4) {
                        if (error != nullptr) {
                            *error = "instruction abort loop at " + hex_value(pc);
                        }
                        return -1;
                    }
                    pc = regs->pc;
                    patch_edge = nullptr;
                    continue;
                }
                fault_streak = 0;
            } else {
                if (!executable_pc(pc, &impl_->host)) {
                    if (error != nullptr) {
                        *error = "bad PC " + hex_value(pc);
                    }
                    return -1;
                }
                fault_streak = 0;
            }
            /* XLT_FETCH_TRACE=<pc>: report the VA->PA the engine uses for one guest pc and the
             * instruction words it fetches there, so a wrong translation can be told apart
             * from a page whose contents disagree with the guest's view (capped at 32 hits). */
            static const char *fetch_trace_env = std::getenv("XLT_FETCH_TRACE");
            static const uint64_t fetch_trace_pc =
                fetch_trace_env != nullptr ? std::strtoull(fetch_trace_env, nullptr, 0) : 0;
            static unsigned fetch_trace_hits = 0;
            if (fetch_trace_pc != 0 && pc == fetch_trace_pc && fetch_trace_hits < 32) {
                fetch_trace_hits++;
                std::fprintf(stderr, "xlt: FETCH pc=%016llx pa=%016llx mmu=%d hit=%u win:",
                             (unsigned long long)pc, (unsigned long long)pa, mmu_now ? 1 : 0,
                             fetch_trace_hits);
                for (unsigned i = 0; i < 8; i++) {
                    const uint64_t va = pc + 4ULL * i;
                    uint64_t wpa = va;
                    uint32_t wfsc = 0;
                    if (mmu_now && !impl_->p2->mmu_translate_fetch(va, &wpa, &wfsc))
                        break;
                    uint32_t word = 0;
                    if (!impl_->p2->read_phys_u32(wpa, &word))
                        break;
                    std::fprintf(stderr, " %08x", word);
                }
                std::fprintf(stderr, "\n");
            }
            /* M1.22b: the guest may have rewritten this code page since it was translated
             * (iBoot/iLLB zero a page and issue TLBI).  Fold the current content into the
             * block key so the stale translation is a different key and is never executed. */
            cur_code_fp = code_page_fingerprint(impl_->p2, pa);
            if (cache_stats_en) impl_->cache_stats.code_fp_calls++;

            bool had_page_invalidation = false;
            bool had_pa_only_inval = false;
            impl_->p2->sync_remote_invalidations();
            if (impl_->p2->has_pending_invalid_pages()) {
                had_page_invalidation = true;
                invalid_pages.clear();
                impl_->p2->take_pending_invalid_pages(&invalid_pages);
                static constexpr uint64_t kNoInvalidPage = ~0ULL;
                for (const auto &pg : invalid_pages) {
                    const uint64_t inv_va = pg.first;
                    const uint64_t inv_pa = pg.second;
                    if (inv_va != kNoInvalidPage) {
                        tls_hw_pg_inv++;
                        auto vit = l2_by_va_page.find(inv_va);
                        if (vit != l2_by_va_page.end()) {
                            evict_l2_keys(vit->second);
                            l2_by_va_page.erase(vit);
                        }
                        /* Selectively retire chain/L1 entries for this VA page from
                         * the host chain and this vCPU's KVM chain/L1 tables.  This
                         * avoids bumping the global chain epoch on every IC IVAU or
                         * code-page TLBI (which used to evict every hot block). */
                        impl_->p2->invalidate_chain_va_range(inv_va, inv_va + 0x1000ULL);
                        if (hw_chain != nullptr) {
                            auto pit = tls_hw_page_pcs.find(inv_va & ~0xfffULL);
                            if (pit != tls_hw_page_pcs.end()) {
                                for (const uint64_t va : pit->second) {
                                    const uint32_t bidx = static_cast<uint32_t>(
                                        ((va >> 2) ^ (va >> 16)) & kChainBucketMask);
                                    for (uint32_t w = 0; w < 2u; ++w) {
                                        JitChainEntry &e = hw_chain->slots[bidx * 2u + w];
                                        if (__atomic_load_n(&e.key_va, __ATOMIC_RELAXED) == va) {
                                            __atomic_store_n(&e.key_epoch, 0ULL, __ATOMIC_RELEASE);
                                            __atomic_store_n(&e.key_va, kChainInvalidVa,
                                                             __ATOMIC_RELEASE);
                                        }
                                    }
                                    if (hw_l1 != nullptr) {
                                        for (uint32_t w = 0; w < HWMMU_L1_WAYS; ++w) {
                                            HwMmuL1Slot &e = hw_l1[bidx * HWMMU_L1_WAYS + w];
                                            if (__atomic_load_n(&e.key_va, __ATOMIC_RELAXED) == va) {
                                                tls_hw_pg_l1clr++;
                                                __atomic_store_n(&e.key_epoch, 0ULL,
                                                                 __ATOMIC_RELEASE);
                                                __atomic_store_n(&e.key_va, 0ULL,
                                                                 __ATOMIC_RELEASE);
                                            }
                                        }
                                    }
                                    clear_shared_for_pc(va);
                                }
                            }
                        }
                    }
                    if (inv_pa != kNoInvalidPage) {
                        verified_page_hashes.erase(inv_pa);
                        pa_sweep_state.erase(inv_pa);
                        auto pit = l2_by_pa_page.find(inv_pa);
                        if (pit != l2_by_pa_page.end()) {
                            for (const auto &k : pit->second)
                                clear_shared_for_pc(k.va);
                            evict_l2_keys(pit->second);
                            l2_by_pa_page.erase(pit);
                        }
                        if (inv_va == kNoInvalidPage)
                            had_pa_only_inval = true;
                    }
                }
                if (l2_skip_shared) {
                    if (invalid_pages.size() >= 8u) {
                        std::fill(l1.begin(), l1.end(), L1Set{});
                    } else {
                        for (auto &s : l1) {
                            for (unsigned w = 0; w < 4; ++w) {
                                CompactL1Slot &cw = s.way[w];
                                if (cw.entry == nullptr) continue;
                                const uint64_t cw_va_pg = cw.va_mode & ~0xfffULL;
                                const uint64_t cw_pa_pg = cw.pa & ~0xfffULL;
                                for (const auto &pg : invalid_pages) {
                                    if ((pg.first != kNoInvalidPage && cw_va_pg == pg.first) ||
                                        (pg.second != kNoInvalidPage && cw_pa_pg == pg.second)) {
                                        cw.entry = nullptr;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
                if (orphan_evictions >= orphan_reclaim_limit) {
                    impl_->p2->bump_code_epoch();
                    orphan_evictions = 0;
                }
            }
            if (impl_->p2->has_pending_chain_inval_ranges()) {
                std::vector<std::pair<uint64_t, uint64_t>> ranges;
                impl_->p2->take_pending_chain_inval_ranges(&ranges);
                for (const auto &rg : ranges) {
                    const uint64_t lo = rg.first;
                    const uint64_t hi = rg.second;
                    tls_hw_rg_inv++;
                    uint32_t rg_chain_clr = 0, rg_l1_clr = 0;
                    impl_->p2->invalidate_chain_va_range(lo, hi);
                    if (hw_chain != nullptr) {
                        for (const auto &pp : tls_hw_page_pcs) {
                            const uint64_t page_lo = pp.first * 0x1000ULL;
                            if (page_lo + 0x1000ULL <= lo || page_lo >= hi)
                                continue;
                            for (const uint64_t va : pp.second) {
                                if (va < lo || va >= hi)
                                    continue;
                                const uint32_t bidx = static_cast<uint32_t>(
                                    ((va >> 2) ^ (va >> 16)) & kChainBucketMask);
                                for (uint32_t w = 0; w < 2u; ++w) {
                                    JitChainEntry &e = hw_chain->slots[bidx * 2u + w];
                                    if (__atomic_load_n(&e.key_va, __ATOMIC_RELAXED) == va) {
                                        __atomic_store_n(&e.key_epoch, 0ULL, __ATOMIC_RELEASE);
                                        __atomic_store_n(&e.key_va, kChainInvalidVa,
                                                         __ATOMIC_RELEASE);
                                        rg_chain_clr++;
                                    }
                                }
                                if (hw_l1 != nullptr) {
                                    for (uint32_t w = 0; w < HWMMU_L1_WAYS; ++w) {
                                        HwMmuL1Slot &e = hw_l1[bidx * HWMMU_L1_WAYS + w];
                                        if (__atomic_load_n(&e.key_va, __ATOMIC_RELAXED) == va) {
                                            tls_hw_rg_l1clr++;
                                            rg_l1_clr++;
                                            __atomic_store_n(&e.key_epoch, 0ULL,
                                                             __ATOMIC_RELEASE);
                                            __atomic_store_n(&e.key_va, 0ULL,
                                                             __ATOMIC_RELEASE);
                                        }
                                    }
                                }
                                clear_shared_for_pc(va);
                            }
                        }
                    }
                    if (hwmmu_debug_enabled() && tls_hw_rg_inv <= 60)
                        std::fprintf(stderr, "[rgdbg] #%llu lo=%016llx hi=%016llx chain=%u l1=%u\n",
                                     (unsigned long long)tls_hw_rg_inv,
                                     (unsigned long long)lo, (unsigned long long)hi,
                                     rg_chain_clr, rg_l1_clr);
                }
            }
            const uint64_t cur_ic_gen = impl_->p2->ic_verify_gen();
            bool had_ic_verify_bump = false;
            if (cur_ic_gen != last_ic_verify_gen) {
                if (cache_stats_en) impl_->cache_stats.ic_iallu_bumps++;
                last_ic_verify_gen = cur_ic_gen;
                if (!hwmmu_active) {
                    had_ic_verify_bump = true;
                    verified_page_hashes.clear();
                    pa_sweep_state.clear();
                    std::fill(l1.begin(), l1.end(), L1Set{});
                    patch_edge = nullptr;
                } else {
                    /* KVM full-MMU: verify compiled pages eagerly and retire only the
                     * blocks whose code page content actually changed.  Keeping the
                     * chain epoch stable for unchanged pages avoids globally flushing
                     * every hot KVM chain on each guest IC IALLU. */
                    verified_page_hashes.clear();
                    pa_sweep_state.clear();
                    std::fill(l1.begin(), l1.end(), L1Set{});
                    patch_edge = nullptr;
                    std::vector<uint64_t> pa_pages;
                    pa_pages.reserve(l2_by_pa_page.size());
                    for (const auto &kv : l2_by_pa_page) {
                        if (!kv.second.empty())
                            pa_pages.push_back(kv.first);
                    }
                    std::vector<uint64_t> changed_va_pages;
                    for (uint64_t pa_pg : pa_pages) {
                        auto pit = l2_by_pa_page.find(pa_pg);
                        if (pit == l2_by_pa_page.end())
                            continue;
                        auto &vec = pit->second;
                        size_t w = 0;
                        for (size_t i = 0; i < vec.size(); ++i) {
                            const BlockKey &k = vec[i];
                            auto lit = l2.find(k);
                            if (lit == l2.end())
                                continue;
                            if (verify_cached_block(lit->second, k.pa & ~0xfffULL)) {
                                lit->second.verified_ic_gen = cur_ic_gen;
                                vec[w++] = k;
                            } else {
                                l2.erase(lit);
                                orphan_evictions++;
                                changed_va_pages.push_back(k.va & ~0xfffULL);
                            }
                        }
                        vec.resize(w);
                        if (vec.empty())
                            l2_by_pa_page.erase(pit);
                    }
                    if (!changed_va_pages.empty()) {
                        std::sort(changed_va_pages.begin(), changed_va_pages.end());
                        changed_va_pages.erase(
                            std::unique(changed_va_pages.begin(), changed_va_pages.end()),
                            changed_va_pages.end());
                        for (uint64_t vpg : changed_va_pages) {
                            tls_hw_ic_chg++;
                            impl_->p2->invalidate_chain_va_range(vpg, vpg + 0x1000ULL);
                            if (hw_chain != nullptr) {
                                const uint64_t base_pc = vpg;
                                for (uint64_t va = base_pc; va < base_pc + 0x1000ULL; va += 4ULL) {
                                    const uint32_t bidx = static_cast<uint32_t>(
                                        ((va >> 2) ^ (va >> 16)) & kChainBucketMask);
                                    for (uint32_t w = 0; w < 2u; ++w) {
                                        JitChainEntry &e = hw_chain->slots[bidx * 2u + w];
                                        if ((e.key_va & ~0xfffULL) == vpg) {
                                            __atomic_store_n(&e.key_epoch, 0ULL, __ATOMIC_RELEASE);
                                            __atomic_store_n(&e.key_va, kChainInvalidVa, __ATOMIC_RELEASE);
                                        }
                                    }
                                }
                            }
                            if (hw_l1 != nullptr) {
                                const size_t nslots = static_cast<size_t>(kChainBuckets) * HWMMU_L1_WAYS;
                                for (size_t i = 0; i < nslots; ++i) {
                                    HwMmuL1Slot &e = hw_l1[i];
                                    if ((e.key_va & ~0xfffULL) == vpg) {
                                        tls_hw_ic_l1clr++;
                                        __atomic_store_n(&e.key_epoch, 0ULL, __ATOMIC_RELEASE);
                                        __atomic_store_n(&e.key_va, 0ULL, __ATOMIC_RELEASE);
                                    }
                                }
                            }
                            if (hw_shared != nullptr) {
                                auto pit = tls_hw_page_pcs.find(vpg);
                                if (pit != tls_hw_page_pcs.end()) {
                                    for (const uint64_t va : pit->second)
                                        clear_shared_for_pc(va);
                                }
                            }
                        }
                    }
                    if (orphan_evictions >= orphan_reclaim_limit) {
                        impl_->p2->bump_code_epoch();
                        orphan_evictions = 0;
                    }
                }
            }
            const uint64_t cepoch = impl_->p2->code_epoch();
            if (cepoch > reclaimed_epoch)
                patch_edge = nullptr;
            reclaim_stale_epochs(cepoch);
            if (__builtin_expect(cepoch != mc.l1_code_epoch, 0)) {
                std::fill(l1.begin(), l1.end(), L1Set{});
                mc.l1_code_epoch = cepoch;
            }
            static const uint64_t max_live_modules = []() -> uint64_t {
                const char *v = std::getenv("XLT_MAX_LIVE_MODULES");
                if (v != nullptr && v[0] != '\0') {
                    const unsigned long long n = std::strtoull(v, nullptr, 0);
                    if (n >= 256ULL)
                        return static_cast<uint64_t>(n);
                }
                return static_cast<uint64_t>(1u << 19);
            }();
            if (l2.size() >= max_live_modules || impl_->jit->live_modules() >= max_live_modules) {
                /* Safety valve for both M1.22b extra keys and orphan-evicted ORC modules:
                 * bound both l2 entries and live ORC modules so a long userspace run never
                 * grows host memory or symbol tables without bound. One epoch bump reclaims
                 * every module and forces a clean re-key; the next iteration's
                 * reclaim_stale_epochs() clears l1/l2/tier0 and flushes the chain. */
                impl_->p2->bump_code_epoch();
                patch_edge = nullptr;
                continue;
            }

            const uint8_t mode = impl_->p2->mmu_mode();
            const uint64_t space_tok = impl_->p2->chain_space_token(pc, mode);
            const uint64_t tlb_ep =
                __atomic_load_n(&impl_->soft_tlb->tlb_epoch, __ATOMIC_ACQUIRE);
            const uint64_t code_gen =
                __atomic_load_n(&impl_->soft_tlb->code_gen, __ATOMIC_ACQUIRE);
            const bool code_gen_changed = code_gen != chain_last_code_gen;
            const uint64_t p2_ep = impl_->p2->chain_epoch();
            const uint64_t cur_active_ep =
                __atomic_load_n(&impl_->chain_state->active_epoch_mode, __ATOMIC_ACQUIRE);
            if (had_page_invalidation || had_ic_verify_bump || cepoch != chain_last_cepoch ||
                code_gen_changed) {
                /* A TLBI/IC may have changed guest code bytes in place; drop the per-page
                 * SHA-256 digests so the next compile re-hashes and re-keys the persistent
                 * cache instead of loading an object built from the old contents. */
                impl_->jit->invalidate_page_digests();
            }
            if (code_gen_changed) {
                /* code_gen advances on TLBI/IC that hit compiled code pages; those also
                 * advance the affected space token (or a global epoch), so the chain tag
                 * above already retires only the stale entries.  Remember the generation
                 * we consumed so the digest invalidation is not repeated every dispatch. */
                chain_last_code_gen = code_gen;
                patch_edge = nullptr;
            }
            const bool real_chain_inval =
                had_pa_only_inval || had_ic_verify_bump ||
                cepoch != chain_last_cepoch ||
                p2_ep != chain_last_p2_epoch;
            const bool mode_changed = mode != chain_last_mode;
            const bool space_changed = space_tok != chain_last_space;
            /* A helper that published the poison sentinel (CONTEXTIDR/TTBR1
             * inline writes) or an uninitialised active epoch only means the
             * host must re-derive the current epoch from the (already synced)
             * address-space token.  It does NOT mean the global chain
             * generation changed: bumping chain_gen here retired every cached
             * L1/chain entry on each context switch and caused a CM storm. */
            const bool need_epoch_refresh =
                cur_active_ep == 0 || cur_active_ep == kChainForceInvalidEpoch;
            uint64_t active_chain_ep = cur_active_ep;
            if (real_chain_inval) {
                if (had_page_invalidation)
                    impl_->chain_bump_page++;
                if (cepoch != chain_last_cepoch)
                    impl_->chain_bump_cep++;
                if (p2_ep != chain_last_p2_epoch)
                    impl_->chain_bump_tlbep++;
                if (mode_changed)
                    impl_->chain_bump_mode++;
                if (had_ic_verify_bump)
                    impl_->chain_bump_ic++;
                if (cur_active_ep == kChainForceInvalidEpoch)
                    impl_->chain_bump_force++;
                if (cur_active_ep == 0)
                    impl_->chain_bump_zero++;
                chain_gen++;
                if (chain_gen == 0)
                    chain_gen = 1;
                for (auto &g : mc.chain_gen_by_mode)
                    g = chain_gen;
                if (had_pa_only_inval || had_ic_verify_bump || cepoch != chain_last_cepoch) {
                    mc.shared_gen++;
                    if (mc.shared_gen == 0)
                        mc.shared_gen = 1;
                }
                const uint8_t emode = chain_epoch_mode(mode);
                active_chain_ep =
                    encode_chain_epoch(mc.chain_gen_by_mode[emode & 7u], emode, space_tok);
                __atomic_store_n(&impl_->chain_state->active_epoch_mode, active_chain_ep,
                                 __ATOMIC_RELEASE);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                if (__atomic_load_n(&impl_->soft_tlb->code_gen, __ATOMIC_ACQUIRE) != code_gen) {
                    __atomic_store_n(&impl_->chain_state->active_epoch_mode,
                                     kChainForceInvalidEpoch, __ATOMIC_RELEASE);
                    continue;
                }
                impl_->cache_stats.chain_flushes++;
                /* Epoch tags retire stale entries in O(1); clearing the arrays here would
                 * force every hot kernel block through a host round-trip after each IC/TLBI.
                 * Stale entries are skipped by the epoch compare and overwritten by LRU. */
                chain_last_cepoch = cepoch;
                chain_last_tlb_epoch = tlb_ep;
                chain_last_code_gen = code_gen;
                chain_last_p2_epoch = p2_ep;
                chain_last_mode = mode;
                chain_last_space = space_tok;
                patch_edge = nullptr;
            } else if (need_epoch_refresh || mode_changed || space_changed) {
                /* Switching EL0/EL1/GL1 or address space (TTBR0 ASID switch) only selects a
                 * different epoch tag without bumping chain_gen, keeping the other modes' and
                 * the kernel space's JitDirectEdge hot across syscalls/IRQs/context switches. */
                if (mode_changed)
                    impl_->chain_bump_mode++;
                if (space_changed) {
                    impl_->chain_bump_space++;
                    static const bool spstats = []() -> bool {
                        const char *v = std::getenv("XLT_HWMMU_STATS");
                        return v != nullptr && v[0] == '1';
                    }();
                    if (spstats) {
                        uint64_t b = 0, a = 0, bu = 0;
                        uint32_t g = 0;
                        uint16_t ag = 0;
                        impl_->p2->chain_space_debug(pc, &b, &a, &g, &ag, &bu);
                        if (impl_->chain_prev_asid != 0) {
                            if (a != impl_->chain_prev_asid)
                                impl_->chain_space_asid++;
                            if (b != impl_->chain_prev_base)
                                impl_->chain_space_base++;
                            if (static_cast<uint64_t>(ag) != impl_->chain_prev_asid_gen ||
                                static_cast<uint64_t>(g) != impl_->chain_prev_gen)
                                impl_->chain_space_gen++;
                            if (a == impl_->chain_prev_asid && b == impl_->chain_prev_base &&
                                static_cast<uint64_t>(ag) == impl_->chain_prev_asid_gen &&
                                static_cast<uint64_t>(g) == impl_->chain_prev_gen)
                                impl_->chain_space_other++;
                        }
                        impl_->chain_prev_base = b;
                        impl_->chain_prev_asid = a;
                        impl_->chain_prev_gen = g;
                        impl_->chain_prev_asid_gen = ag;
                    }
                }
                if (need_epoch_refresh && !mode_changed && !space_changed)
                    impl_->chain_bump_force++;
                const uint8_t emode = chain_epoch_mode(mode);
                active_chain_ep =
                    encode_chain_epoch(mc.chain_gen_by_mode[emode & 7u], emode, space_tok);
                __atomic_store_n(&impl_->chain_state->active_epoch_mode, active_chain_ep,
                                 __ATOMIC_RELEASE);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                if (__atomic_load_n(&impl_->soft_tlb->code_gen, __ATOMIC_ACQUIRE) != code_gen) {
                    __atomic_store_n(&impl_->chain_state->active_epoch_mode,
                                     kChainForceInvalidEpoch, __ATOMIC_RELEASE);
                    continue;
                }
                chain_last_mode = mode;
                chain_last_space = space_tok;
                patch_edge = nullptr;
            }
            const uint32_t cur_cpu = static_cast<uint32_t>(impl_->p2->cpu_index());
            const BlockKey key{pc, pa, cepoch, cur_code_fp, mode, cur_cpu};
            const bool force_host = (tls_demoted_pcs.count(pc) != 0);
            if (force_host) {
                auto itf = l2.find(key);
                if (itf != l2.end() && itf->second.backend == 5u) l2.erase(itf);
            }
            const uint64_t want_va_mode = CompactL1Slot::make_va_mode(pc, mode);
            const uint32_t want_fp32 = CompactL1Slot::fold_fp32(cur_code_fp);
            const uint32_t want_cpu = cur_cpu & 0x1ffu;
            const uint32_t slot_idx = static_cast<uint32_t>(
                ((pc >> 2) ^ (pc >> 16) ^ (static_cast<uint64_t>(mode) * 0x9e37ULL)) & l1_mask);
            L1Set &set = l1[slot_idx];
            L1Slot *slotp = nullptr;
            bool l1_hit = false;
            for (unsigned w = 0; w < 4; ++w) {
                CompactL1Slot &cw = set.way[w];
                if (cw.entry != nullptr && cw.va_mode == want_va_mode && cw.pa == pa &&
                    cw.code_fp32 == want_fp32 && cw.cpu() == want_cpu) {
                    slotp = &cw;
                    l1_hit = true;
                    break;
                }
            }
            if (force_host) l1_hit = false;
            if (slotp == nullptr) {
                for (unsigned w = 0; w < 4; ++w) {
                    if (set.way[w].entry == nullptr) {
                        slotp = &set.way[w];
                        break;
                    }
                }
            }
            if (slotp == nullptr) {
                const uint8_t nxt = set.rr_next();
                slotp = &set.way[nxt];
                set.set_rr_next(static_cast<uint8_t>((nxt + 1u) & 3u));
            }
            L1Slot &slot = *slotp;
            impl_->cache_stats.lookups++;
            BlockFn fn = nullptr;
            void *fast_fn = nullptr;
            void *pic_fn = nullptr;
            uint64_t insns = 0;
            const bool log_dispatch =
                debug_dispatches < debug_miss_limit && pc >= dbg_pc_start && pc < dbg_pc_end;
            const char *dbg_level = "l1hit";
            uint64_t dbg_compile_ns = 0;
            const bool had_evict = log_dispatch && slot.entry != nullptr && !l1_hit;
            BlockKey evicted_key{};
            if (had_evict) {
                evicted_key.va = slot.va_mode & ~3ULL;
                evicted_key.pa = slot.pa;
                evicted_key.mmu_mode = static_cast<uint8_t>(slot.va_mode & 3u);
                evicted_key.code_epoch = cepoch;
            }
            bool was_miss = false;

            if (l1_hit) {
                impl_->cache_stats.l1_hits++;
                if (hwmmu_debug_enabled() && hwmmu_debug_blk_enabled())
                    std::fprintf(stderr, "[dbg-hit] l1 pc=%016llx fn=%p fast=%p\n",
                                 (unsigned long long)pc, (void *)slot.block_fn(), (void *)slot.fast_ptr());
                if (slot.is_fast_pic()) {
                    fast_fn = slot.fast_ptr();
                    pic_fn = fast_fn;
                    fn = nullptr;
                    insns = slot.insns();
                } else {
                    fn = slot.block_fn();
                    fast_fn = nullptr;
                    pic_fn = nullptr;
                    insns = slot.insns();
                }
                if (tiered && slot.tier() == 0 && slot.backend() != 5u) {
                    auto it = l2.find(key);
                    if (it != l2.end()) {
                        if (async_promote &&
                            impl_->async_promote_pending.load(std::memory_order_relaxed) != 0 &&
                            poll_promotion(key, it->second.fn, it->second.fast_fn,
                                           it->second.pic_fn, it->second.insns, it->second.tier,
                                           active_chain_ep)) {
                            fn = it->second.fn;
                            fast_fn = it->second.fast_fn;
                            pic_fn = it->second.pic_fn;
                            insns = it->second.insns;
                            write_l1_slot(slot, key, fn, fast_fn, pic_fn, insns, it->second.tier,
                                          it->second.backend);
                        } else if (hot_threshold != 0 && ++it->second.exec_count == hot_threshold) {
                            if (async_promote &&
                                submit_async_job(key, pc, pa, cepoch, mode, mmu_now, 2, true)) {
                            } else {
                                uint64_t hot_insns = 0;
                                TranslateOptions hot_opts = make_opts(mmu_now, pa, cepoch, mode, 2);
                                hot_opts.page_splits = nullptr;
                                const Impl::RamMap hot_map = impl_->ram_map_for(pc);
                                BlockFn hot_fn = impl_->jit->get(
                                    pc, hot_map.host, hot_map.base, hot_map.size, &hot_insns,
                                    error, hot_opts, hot_map.index);
                                impl_->translate_ns_value += impl_->jit->timing().translate_ns;
                                impl_->pass_ns_value += impl_->jit->timing().pass_ns;
                                impl_->codegen_ns_value += impl_->jit->timing().codegen_ns;
                                impl_->codegen_obj_ns_value += impl_->jit->timing().codegen_obj_ns;
                                impl_->load_ns_value += impl_->jit->timing().load_ns;
                                impl_->diskput_ns_value += impl_->jit->timing().diskput_ns;
                                impl_->opt_jit_ns_value += impl_->jit->timing().opt_jit_ns;
                                dbg_compile_ns = impl_->jit->timing().translate_ns +
                                                 impl_->jit->timing().opt_jit_ns;
                                if (hot_fn != nullptr) {
                                    it->second.fn = hot_fn;
                                    it->second.fast_fn = nullptr;
                                    it->second.pic_fn = nullptr;
                                    it->second.insns = hot_insns;
                                    it->second.tier = 2;
                                    fn = hot_fn;
                                    fast_fn = nullptr;
                                    pic_fn = nullptr;
                                    insns = hot_insns;
                                    write_l1_slot(slot, key, fn, nullptr, nullptr, insns, 2,
                                                  it->second.backend);
                                    impl_->cache_stats.tier_promotions++;
                                    impl_->cache_stats.live_modules = impl_->jit->live_modules();
                                }
                            }
                        }
                    }
                }
            } else {
                auto it = l2.find(key);
                if (it != l2.end() && it->second.verified_ic_gen != cur_ic_gen) {
                    if (verify_cached_block(it->second, pa & ~0xfffULL)) {
                        it->second.verified_ic_gen = cur_ic_gen;
                    } else {
                        clear_shared_for_pc(pc);
                        l2.erase(it);
                        orphan_evictions++;
                        it = l2.end();
                        if (orphan_evictions >= orphan_reclaim_limit) {
                            impl_->p2->bump_code_epoch();
                            orphan_evictions = 0;
                            patch_edge = nullptr;
                            continue;
                        }
                    }
                }
                if (it != l2.end()) {
                    dbg_level = "l2hit";
                    if (hwmmu_debug_enabled() && hwmmu_debug_blk_enabled())
                        std::fprintf(stderr, "[dbg-hit] l2 pc=%016llx fn=%p fast=%p backend=%u\n",
                                     (unsigned long long)pc, (void *)it->second.fn,
                                     (void *)it->second.fast_fn, (unsigned)it->second.backend);
                    impl_->cache_stats.l2_hits++;
                    if (async_promote && it->second.tier == 0 &&
                        impl_->async_promote_pending.load(std::memory_order_relaxed) != 0) {
                        poll_promotion(key, it->second.fn, it->second.fast_fn, it->second.pic_fn, it->second.insns, it->second.tier,
                                       active_chain_ep);
                    }
                    if (tiered && it->second.tier == 0 && it->second.backend != 5u &&
                        hot_threshold != 0 && ++it->second.exec_count == hot_threshold) {
                        if (async_promote &&
                            submit_async_job(key, pc, pa, cepoch, mode, mmu_now, 2, true)) {
                        } else {
                        uint64_t hot_insns = 0;
                        TranslateOptions hot_opts = make_opts(mmu_now, pa, cepoch, mode, 2);
                        hot_opts.page_splits = nullptr;
                        const Impl::RamMap hot_map = impl_->ram_map_for(pc);
                        BlockFn hot_fn =
                            impl_->jit->get(pc, hot_map.host, hot_map.base, hot_map.size,
                                            &hot_insns, error, hot_opts, hot_map.index);
                        impl_->translate_ns_value += impl_->jit->timing().translate_ns;
                        impl_->opt_jit_ns_value += impl_->jit->timing().opt_jit_ns;
                        dbg_compile_ns =
                            impl_->jit->timing().translate_ns + impl_->jit->timing().opt_jit_ns;
                        if (hot_fn != nullptr) {
                            it->second.fn = hot_fn;
                            it->second.fast_fn = nullptr;
                            it->second.pic_fn = nullptr;
                            it->second.insns = hot_insns;
                            it->second.tier = 2;
                            impl_->cache_stats.tier_promotions++;
                            impl_->cache_stats.live_modules = impl_->jit->live_modules();
                        }
                        }
                    }
                    fn = it->second.fn;
                    fast_fn = it->second.fast_fn;
                    pic_fn = it->second.pic_fn;
                    insns = it->second.insns;
                    write_l1_slot(slot, key, fn, fast_fn, pic_fn, insns, it->second.tier,
                                  it->second.backend);
                } else {
                    bool async_handled = false;
                    if (async_jit) {
                        auto ap = impl_->async_compiles.find(key);
                        if (ap != impl_->async_compiles.end()) {
                            auto st = ap->second;
                            if (!st->done.load(std::memory_order_acquire)) {
                                const int rc = run_tier0_block();
                                if (rc < 0)
                                    return -1;
                                if (rc > 0)
                                    break;
                                continue;
                            }
                            impl_->async_compiles.erase(ap);
                            add_jit_timing(st->timing);
                            dbg_level = "miss";
                            dbg_compile_ns = st->timing.translate_ns + st->timing.opt_jit_ns;
                            BlockFn afn = st->fn;
                            const uint64_t ainsns = st->insns;
                            const uint8_t atier = st->tier;
                            uint64_t aextra[4] = {};
                            const uint8_t aextra_count = st->extra_pa_count;
                            for (unsigned i = 0; i < 4; ++i)
                                aextra[i] = st->extra_pa[i];
                            if (afn == nullptr) {
                                if (error != nullptr && error->empty()) {
                                    *error = st->error.empty()
                                                 ? "cannot translate pc " + hex_value(pc)
                                                 : st->error;
                                }
                                close_stats();
                                return -1;
                            }
                            if (ainsns == 0) {
                                if (error != nullptr)
                                    *error = "empty region at " + hex_value(pc);
                                close_stats();
                                return -1;
                            }
                            if (!sweep_pa_page(pa & ~0xfffULL, cur_ic_gen)) {
                                patch_edge = nullptr;
                                continue;
                            }
                            install_compiled_cb(key, afn, st->fast_fn, st->pic_fn, ainsns, atier, st->backend,
                                                aextra, aextra_count, cur_ic_gen, slot, pa);
                            fn = afn;
                            fast_fn = st->fast_fn;
                            pic_fn = st->pic_fn;
                            insns = ainsns;
                            async_handled = true;
                        }
                    }
                    const uint8_t init_tier = tiered ? 0 : 2;
                    const uint64_t pa_pg = pa & ~0xfffULL;
                    bool pre_shared_hit = false;
                    bool pre_sh_checked = false;
                    uint64_t pre_sh_pg_hash = 0;
                    SharedDirectKey pre_sh_key{};
                    if (!async_handled && !force_host && shared_before_tier0 && shared_direct_en && mmu_now &&
                        soft_tlb_en && mode >= 1u && mode <= 3u && !direct_trace_env) {
                        const bool pre_debug_split =
                            watch_pc != 0 || has_stop_pc ||
                            after_pc != std::numeric_limits<uint64_t>::max() ||
                            (impl_->p2 != nullptr &&
                             (impl_->p2->dump_split_va() != ~0ULL ||
                              impl_->p2->regs_split_lo() != ~0ULL ||
                              impl_->p2->regs_split_hi() != ~0ULL));
                        if (!pre_debug_split) {
                            pre_sh_pg_hash = full_page_hash_cached(pa_pg);
                            if (pre_sh_pg_hash != 0) {
                                pre_sh_key.va = pc;
                                pre_sh_key.pa = pa;
                                pre_sh_key.code_fp = cur_code_fp;
                                pre_sh_key.page_hash = pre_sh_pg_hash;
                                pre_sh_key.mmu_mode = mode;
                                pre_sh_key.flags =
                                    (chain_enabled ? 1u : 0u) | (hwmmu_active ? 2u : 0u);
                                pre_sh_checked = true;
                                SharedDirectEntry se{};
                                if (SharedDirectCodeCache::global().lookup(pre_sh_key, &se) &&
                                    se.fn != nullptr && se.pic_fn != nullptr && se.insns != 0) {
                                    if (!tier0_hits.empty()) {
                                        tier0_hits.erase(key);
                                    }
                                    if (!sweep_pa_page(pa_pg, cur_ic_gen)) {
                                        patch_edge = nullptr;
                                        continue;
                                    }
                                    dbg_level = "miss";
                                    was_miss = true;
                                    impl_->cache_stats.misses++;
                                    if (!seen_vas.insert(pc).second) {
                                        impl_->cache_stats.recompiles++;
                                    }
                                    fn = se.fn;
                                    fast_fn = se.hwmmu_fast_kvm_va != 0
                                                  ? reinterpret_cast<void *>(
                                                        static_cast<uintptr_t>(se.hwmmu_fast_kvm_va))
                                                  : se.fast_fn;
                                    pic_fn = se.pic_fn;
                                    insns = se.insns;
                                    const uint8_t sh_backend =
                                        se.hwmmu_fast_kvm_va != 0 ? 5u : 0u;
                                    impl_->cache_stats.page_splits += se.page_splits;
                                    impl_->cache_stats.shared_direct_hits++;
                                    uint64_t zero_extra[4] = {};
                                    install_compiled_cb(key, fn, fast_fn, pic_fn, insns, init_tier,
                                                        sh_backend, zero_extra, 0u, cur_ic_gen,
                                                        slot, pa, true);
                                    set_comp_kind(pc, static_cast<uint8_t>((se.hwmmu_fast_kvm_va != 0 ? 6u : 7u) | (mode << 4)));
                                    static const bool shdbg = []() -> bool {
                                        const char *v = std::getenv("XLT_HWMMU_SHDBG");
                                        return v != nullptr && v[0] != '0';
                                    }();
                                    if (shdbg && se.hwmmu_fast_kvm_va == 0) {
                                        static int shdbg_n = 0;
                                        if (shdbg_n++ < 40) {
                                            std::string rr;
                                            const bool has_rr = hwmmu_reject_reason_for_pc(pc, &rr);
                                            std::fprintf(stderr,
                                                         "[shdbg] pc=%016llx mode=%u fast=%p rej=%d %s\n",
                                                         (unsigned long long)pc, (unsigned)mode,
                                                         se.fast_fn, (int)has_rr,
                                                         has_rr ? rr.c_str() : "");
                                        }
                                    }
                                    pre_shared_hit = true;
                                    if (hwmmu_debug_enabled())
                                    std::fprintf(stderr, "[dbg-hit] preshared pc=%016llx fn=%p fast=%p\n",
                                                     (unsigned long long)pc, (void *)se.fn, (void *)se.fast_fn);
                                }
                            }
                        }
                    }
                    if (!async_handled && !pre_shared_hit && mmu_now && jit_threshold > 1u &&
                        !(hwmmu_active && mmu_now) &&
                        !has_stop_pc && after_pc == std::numeric_limits<uint64_t>::max()) {
                        if (tier0_hits.size() >= 65536u) {
                            tier0_hits.clear();
                        }
                        uint32_t &hits = tier0_hits[key];
                        hits++;
                        if (hits < jit_threshold) {
                            const int rc = run_tier0_block();
                            if (rc < 0)
                                return -1;
                            if (rc > 0)
                                break;
                            continue;
                        }
                        tier0_hits.erase(key);
                        if (async_jit &&
                            submit_async_job(key, pc, pa, cepoch, mode, mmu_now, 0, false)) {
                            dbg_level = "miss";
                            was_miss = true;
                            impl_->cache_stats.misses++;
                            if (!seen_vas.insert(pc).second) {
                                impl_->cache_stats.recompiles++;
                            }
                            const int rc = run_tier0_block();
                            if (rc < 0)
                                return -1;
                            if (rc > 0)
                                break;
                            continue;
                        }
                    }
                    if (!pre_shared_hit && !async_handled) {
                    dbg_level = "miss";
                    was_miss = true;
                    impl_->cache_stats.misses++;
                    if (!seen_vas.insert(pc).second) {
                        impl_->cache_stats.recompiles++;
                    }
                    uint8_t actual_tier = init_tier;
                    uint8_t actual_backend = 0;
                    uint64_t extra_pa_pages[4] = {};
                    uint8_t extra_pa_count = 0;
                    /* Sweep any stale-content entries on this same PA page (e.g. prologue SMC
                     * where cur_code_fp changed so l2.find(key) missed the old entry). */
                    if (!sweep_pa_page(pa_pg, cur_ic_gen)) {
                        patch_edge = nullptr;
                        continue;
                    }
                    const Impl::RamMap map = impl_->ram_map_for(pc);
                    TranslateOptions opts = make_opts(mmu_now, pa, cepoch, mode, init_tier);
                    const bool debug_split =
                        opts.stop_split_pc != ~0ULL || opts.dump_split_pc != ~0ULL ||
                        opts.regs_split_lo != ~0ULL || opts.regs_split_hi != ~0ULL;
                    const bool can_share_direct =
                        !force_host && shared_direct_en && mmu_now && opts.soft_tlb && mode >= 1u &&
                        mode <= 3u && !debug_split && !direct_trace_env;
                    uint64_t sh_pg_hash = 0;
                    SharedDirectKey sh_key{};
                    bool shared_hit = false;
                    if (can_share_direct) {
                        if (pre_sh_checked) {
                            sh_pg_hash = pre_sh_pg_hash;
                            sh_key = pre_sh_key;
                        } else {
                            sh_pg_hash = full_page_hash_cached(pa_pg);
                            if (sh_pg_hash != 0) {
                                sh_key.va = pc;
                                sh_key.pa = pa;
                                sh_key.code_fp = cur_code_fp;
                                sh_key.page_hash = sh_pg_hash;
                                sh_key.mmu_mode = mode;
                                sh_key.flags =
                                    ((opts.chain_state != nullptr) ? 1u : 0u) |
                                    ((hwmmu_active && (!hwmmu_el0_only || mode == 3u)) ? 2u : 0u);
                                SharedDirectEntry se{};
                                if (SharedDirectCodeCache::global().lookup(sh_key, &se) &&
                                    se.fn != nullptr && se.pic_fn != nullptr && se.insns != 0) {
                                    fn = se.fn;
                                    fast_fn = se.hwmmu_fast_kvm_va != 0
                                                  ? reinterpret_cast<void *>(
                                                        static_cast<uintptr_t>(se.hwmmu_fast_kvm_va))
                                                  : se.fast_fn;
                                    pic_fn = se.pic_fn;
                                    insns = se.insns;
                                    actual_tier = init_tier;
                                    actual_backend = se.hwmmu_fast_kvm_va != 0 ? 5u : 0u;
                                    impl_->cache_stats.page_splits += se.page_splits;
                                    impl_->cache_stats.shared_direct_hits++;
                                    shared_hit = true;
                                    if (hwmmu_debug_enabled())
                                    std::fprintf(stderr, "[dbg-hit] shared pc=%016llx fn=%p kvm=%llx\n",
                                                     (unsigned long long)pc, (void *)se.fn,
                                                     (unsigned long long)se.hwmmu_fast_kvm_va);
                                }
                            }
                        }
                    }
                    bool hw_attempted = false;
                    uint64_t hwmmu_compiled_kvm_va = 0;
                    if (!shared_hit) {
                        if (hwmmu_debug_enabled() && hwmmu_debug_blk_enabled())
                            std::fprintf(stderr, "[dbg-compile] pc=%016llx mmu=%d mode=%u hwact=%d\n",
                                         (unsigned long long)pc, (int)mmu_now, (unsigned)mode, (int)hwmmu_active);
                        opts.out_tier = &actual_tier;
                        opts.out_backend = &actual_backend;
                        opts.out_fast_code = &fast_fn;
                        opts.out_pic_code = &pic_fn;
                        opts.out_extra_pages = extra_pa_pages;
                        opts.out_extra_page_count = &extra_pa_count;
                        static const uint64_t hwmmu_compile_cap = []() -> uint64_t {
                            const char *v = std::getenv("XLT_HWMMU_COMPILE_CAP");
                            return (v != nullptr && *v) ? std::strtoull(v, nullptr, 10) : ~0ULL;
                        }();
                        static std::atomic<uint64_t> hwmmu_compile_seq{0};
                        if (hwmmu_debug_enabled() && mmu_now) {
                            static int dbg_hw_n = 0;
                            if (dbg_hw_n++ < 50)
                                std::fprintf(stderr, "[dbg-hw] pc=%016llx hwact=%d mmu=%d mode=%u el0only=%d split=%d trace=%d\n",
                                             (unsigned long long)pc, (int)hwmmu_active, (int)mmu_now,
                                             (unsigned)mode, (int)hwmmu_el0_only, (int)debug_split,
                                             (int)direct_trace_env);
                        }
                        if (!force_host && hwmmu_active && mmu_now && mode >= 1u && mode <= 3u &&
                            (!hwmmu_el0_only || mode == 3u) && !debug_split && !direct_trace_env) {
                            const uint64_t seq = hwmmu_compile_seq.fetch_add(1, std::memory_order_relaxed);
                            if (seq < hwmmu_compile_cap) {
                                opts.hw_mmu = true;
                                hw_attempted = true;
                                opts.hwmmu_vm = vc.hwmmu_vcpu->vm().get();
                                opts.out_hwmmu_fast_kvm_va = &hwmmu_compiled_kvm_va;
                            }
                        }
                        const uint64_t ps_before = impl_->cache_stats.page_splits;
                        fn = impl_->jit->get(pc, map.host, map.base, map.size, &insns, error, opts,
                                             map.index);
                        impl_->translate_ns_value += impl_->jit->timing().translate_ns;
                        impl_->pass_ns_value += impl_->jit->timing().pass_ns;
                        impl_->codegen_ns_value += impl_->jit->timing().codegen_ns;
                        impl_->codegen_obj_ns_value += impl_->jit->timing().codegen_obj_ns;
                        impl_->load_ns_value += impl_->jit->timing().load_ns;
                        impl_->diskput_ns_value += impl_->jit->timing().diskput_ns;
                        impl_->opt_jit_ns_value += impl_->jit->timing().opt_jit_ns;
                        dbg_compile_ns =
                            impl_->jit->timing().translate_ns + impl_->jit->timing().opt_jit_ns;
                        if (fn == nullptr) {
                            if (error != nullptr && error->empty()) {
                                *error = "cannot translate pc " + hex_value(pc);
                            }
                            close_stats();
                            return -1;
                        }
                        if (insns == 0) {
                            if (error != nullptr) {
                                *error = "empty region at " + hex_value(pc);
                            }
                            close_stats();
                            return -1;
                        }
                        if (can_share_direct && sh_pg_hash != 0 &&
                            (actual_backend == 0u || actual_backend == 5u) && pic_fn != nullptr) {
                            SharedDirectEntry se_in{};
                            se_in.fn = fn;
                            se_in.pic_fn = pic_fn;
                            se_in.fast_fn = fast_fn;
                            se_in.hwmmu_fast_kvm_va =
                                (actual_backend == 5u) ? hwmmu_compiled_kvm_va : 0ULL;
                            se_in.insns = insns;
                            se_in.page_splits = impl_->cache_stats.page_splits - ps_before;
                            const SharedDirectEntry winner =
                                SharedDirectCodeCache::global().insert_or_get(sh_key, se_in);
                            fn = winner.fn;
                            pic_fn = winner.pic_fn;
                            fast_fn = winner.hwmmu_fast_kvm_va != 0
                                          ? reinterpret_cast<void *>(
                                                static_cast<uintptr_t>(winner.hwmmu_fast_kvm_va))
                                          : winner.fast_fn;
                            insns = winner.insns;
                        }
                    }
                    install_compiled_cb(key, fn, fast_fn, pic_fn, insns, actual_tier, actual_backend,
                                        extra_pa_pages, extra_pa_count, cur_ic_gen, slot, pa,
                                        shared_hit);
                    const uint8_t kk =
                        shared_hit ? 6u : (actual_backend == 5u ? 5u : (hw_attempted ? 1u : 3u));
                    set_comp_kind(pc, static_cast<uint8_t>(kk | (mode << 4)));
                    if (actual_backend == 5u && hwmmu_debug_enabled()) {
                        static thread_local unsigned dbg_b5_n = 0;
                        if (dbg_b5_n++ < 24u) {
                            uint32_t w = 0;
                            (void)impl_->p2->read_phys_u32(pa, &w);
                            std::fprintf(stderr,
                                         "[dbg-b5] pc=%016llx mode=%u w=%08x shared=%d hw=%d rej=%d\n",
                                         (unsigned long long)pc, (unsigned)mode, w,
                                         (int)shared_hit, (int)hw_attempted,
                                         (int)hwmmu_reject_reason_for_pc(pc, nullptr));
                        }
                    }
                    }
                }
            }
            if (cache_stats_en) {
                const uint8_t b = slot.backend();
                if (b == 0u) impl_->cache_stats.exec_direct++;
                else if (b == 1u || b == 2u) impl_->cache_stats.exec_vecld_fb++;
                else impl_->cache_stats.exec_other_fb++;
            }
            const bool exec_in_kvm =
                hwmmu_active && hwmmu_enter_va != 0 && slot.backend() == 5u && fast_fn != nullptr &&
                mmu_now && mode >= 1u && mode <= 3u && (!hwmmu_el0_only || mode == 3u);
            if (tls_cm_pending_nx == pc) {
                if (exec_in_kvm && active_chain_ep == tls_cm_pending_ep) tls_cm_after_ek++;
                else tls_cm_after_nk++;
                tls_cm_pending_nx = ~0ULL;
            }
            if (tls_xnext != 0) {
                if (tls_xnext == pc) {
                    const unsigned xb = slot.backend() < 8u ? slot.backend() : 7u;
                    tls_xcls_b[xb]++;
                    if (was_miss) tls_xcls_m[xb]++;
                    if (xb == 0u) {
                        std::string xrs;
                        if (tls_demoted_pcs.count(pc))
                            tls_x_b0dem++;
                        else if (xlt::hwmmu_reject_reason_for_pc(pc, &xrs))
                            tls_x_b0rec++;
                        else
                            tls_x_b0other++;
                    }
                }
                tls_xnext = 0;
            }
            if (chain_enabled && hwmmu_active && hw_chain != nullptr && hw_l1 != nullptr) {
                const uint32_t chain_idx = static_cast<uint32_t>(
                    ((pc >> 2) ^ (pc >> 16)) & kChainBucketMask);
                const uint32_t l1_idx = chain_idx;
                JitChainEntry *hways = &hw_chain->slots[chain_idx * 2u];
                HwMmuL1Slot *l1set = &hw_l1[l1_idx * HWMMU_L1_WAYS];
                if (exec_in_kvm) {
                    tls_hw_ins++;
                    tls_ep_touch(active_chain_ep);
                    const uint64_t kvm_va = reinterpret_cast<uint64_t>(fast_fn);
                    const BlockFn tagged = encode_chain_fast_fn(fast_fn);
                    uint32_t wsel = 0u;
                    if (hways[0].key_va == pc && hways[0].key_epoch == active_chain_ep) wsel = 0u;
                    else if (hways[1].key_va == pc && hways[1].key_epoch == active_chain_ep) wsel = 1u;
                    else if (hways[0].key_epoch == 0) wsel = 0u;
                    else if (hways[1].key_epoch == 0) wsel = 1u;
                    else if (tls_ep_rank(hways[0].key_epoch) == kEpMissingRank) wsel = 0u;
                    else if (tls_ep_rank(hways[1].key_epoch) == kEpMissingRank) wsel = 1u;
                    else {
                        const uint32_t r0 = tls_ep_rank(hways[0].key_epoch);
                        const uint32_t r1 = tls_ep_rank(hways[1].key_epoch);
                        if (r0 != r1) {
                            wsel = r0 > r1 ? 0u : 1u;
                        } else {
                            /* Same epoch: rotate between ways instead of always evicting way 0. */
                            wsel = hw_chain_rr[chain_idx] & 1u;
                            hw_chain_rr[chain_idx] = static_cast<uint8_t>((wsel + 1u) & 1u);
                        }
                    }
                    hways[wsel].key_va = pc;
                    hways[wsel].fn = tagged;
                    hways[wsel].insns = insns;
                    hways[wsel].key_epoch = active_chain_ep;

                    /* Also populate 8-way Ring-3 HwMmuL1 (preserve entries for OTHER epochs/ASIDs!). */
                    int l1w = -1;
                    for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w) {
                        if (l1set[w].key_va == pc && l1set[w].key_epoch == active_chain_ep) {
                            l1w = w;
                            break;
                        }
                    }
                    if (l1w < 0) {
                        for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w) {
                            if (l1set[w].key_epoch == 0) {
                                l1w = w;
                                break;
                            }
                        }
                    }
                    if (l1w < 0) {
                        /* Prefer evicting entries of epochs no longer recently active. */
                        uint32_t best_rank = 0;
                        for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w) {
                            const uint32_t rk = tls_ep_rank(l1set[w].key_epoch);
                            if (rk > best_rank) best_rank = rk;
                        }
                        const uint32_t start = hw_l1_rr[l1_idx] & (HWMMU_L1_WAYS - 1u);
                        for (int k = 0; k < static_cast<int>(HWMMU_L1_WAYS); ++k) {
                            const int w = static_cast<int>((start + static_cast<uint32_t>(k)) &
                                                           (HWMMU_L1_WAYS - 1u));
                            if (tls_ep_rank(l1set[w].key_epoch) == best_rank) {
                                l1w = w;
                                break;
                            }
                        }
                        hw_l1_rr[l1_idx] = static_cast<uint8_t>((start + 1u) & (HWMMU_L1_WAYS - 1u));
                        if (l1set[l1w].key_epoch != 0ULL)
                            tls_hw_evict++;
                    }
                    l1set[l1w].key_va = pc;
                    l1set[l1w].kvm_fast_va = kvm_va;
                    l1set[l1w].insns = insns;
                    l1set[l1w].key_epoch = active_chain_ep;
                    if (hw_shared != nullptr) {
                        const uint32_t sh_idx = static_cast<uint32_t>(
                            ((pc >> 2) ^ (pc >> 16)) & HWMMU_SHARED_SET_MASK);
                        HwMmuSharedSlot *sset =
                            &hw_shared[sh_idx * HWMMU_SHARED_WAYS];
                        const uint64_t sep = shared_epoch_for(mode);
                        int sw = -1;
                        int why = 0;
                        for (int w = 0; w < static_cast<int>(HWMMU_SHARED_WAYS); ++w) {
                            if (sset[w].key_va == pc && sset[w].key_epoch == sep) {
                                sw = w;
                                why = 1;
                                break;
                            }
                        }
                        if (sw < 0) {
                            for (int w = 0; w < static_cast<int>(HWMMU_SHARED_WAYS); ++w) {
                                if (sset[w].key_epoch == 0) {
                                    sw = w;
                                    why = 2;
                                    break;
                                }
                            }
                        }
                        if (sw < 0) {
                            /* Reuse the slot already holding this PC (stale epoch). */
                            for (int w = 0; w < static_cast<int>(HWMMU_SHARED_WAYS); ++w) {
                                if (sset[w].key_va == pc) {
                                    sw = w;
                                    why = 3;
                                    break;
                                }
                            }
                        }
                        if (sw < 0) {
                            sw = hw_shared_rr[sh_idx] & (HWMMU_SHARED_WAYS - 1u);
                            hw_shared_rr[sh_idx] = static_cast<uint8_t>(
                                (sw + 1) & (HWMMU_SHARED_WAYS - 1u));
                            why = 4;
                        }
                        sset[sw].key_va = pc;
                        sset[sw].key_epoch = sep;
                        if (mode < 4u) tls_sh_ins[mode]++;
                        if (why == 1) tls_sh_exact++;
                        else if (why == 2) tls_sh_empty++;
                        else if (why == 3) tls_sh_stale++;
                        else tls_sh_rr++;
                        sset[sw].packed =
                            ((((pa & ~0xfffULL) >> 12) & HWMMU_SHARED_PA_PAGE_MASK) |
                             ((static_cast<uint64_t>(insns) & HWMMU_SHARED_INSN_MASK) << 40));
                        sset[sw].kvm_fast_va = kvm_va;
                    }
                    if (tls_ins_pairs.size() < 4000000u)
                        tls_ins_pairs.insert(pc ^ (active_chain_ep * 0x9e3779b97f4a7c15ULL));
                    if (hw_ctrl != nullptr) {
                        const uint64_t bidx = (pc >> 12) & 8191ULL;
                        hw_ctrl->code_page_bloom[bidx >> 6] |= 1ULL << (bidx & 63ULL);
                    }
                    if (tls_hw_index_owner != static_cast<const void *>(hw_chain)) {
                        tls_hw_page_pcs.clear();
                        tls_hw_pc_recorded.clear();
                        tls_hw_index_owner = static_cast<const void *>(hw_chain);
                    }
                    if (tls_hw_pc_recorded.insert(pc).second)
                        tls_hw_page_pcs[pc >> 12].push_back(pc);
                } else {
                    if (hways[0].key_va == pc && hways[0].key_epoch == active_chain_ep)
                        hways[0].key_epoch = 0;
                    if (hways[1].key_va == pc && hways[1].key_epoch == active_chain_ep)
                        hways[1].key_epoch = 0;
                    for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w) {
                        if (l1set[w].key_va == pc && l1set[w].key_epoch == active_chain_ep)
                            l1set[w].key_epoch = 0;
                    }
                    clear_shared_for_pc(pc);
                    tls_hw_nonkvm_clr++;
                }
            }
            if (tls_dbg_hot_pc != 0 && pc == tls_dbg_hot_pc && tls_dbg_hot_n < 24u) {
                ++tls_dbg_hot_n;
                const uint32_t hidx = static_cast<uint32_t>(((pc >> 2) ^ (pc >> 16)) & kChainBucketMask);
                uint64_t sdb=0, sda=0; uint32_t sdg=0; uint16_t sdag=0; uint64_t sdbu=0;
                impl_->p2->chain_space_debug(pc, &sdb, &sda, &sdg, &sdag, &sdbu);
                uint64_t hb=0, ha=0; uint32_t hg=0; uint16_t hag=0; uint64_t hbu=0;
                impl_->p2->chain_space_debug(0xfffffe0000000000ULL, &hb, &ha, &hg, &hag, &hbu);
                std::fprintf(stderr, "[dbg-hot-disp] pc=%llx ep=%llx mode=%u exec=%d ch=%d bumps=%llu space=%llx/%llx/%u/%u hi=%llx/%llx/%u/%u l1w=%llx/%llx/%llx/%llx\n",
                             (unsigned long long)pc, (unsigned long long)active_chain_ep, (unsigned)mode,
                             (int)exec_in_kvm, (int)chain_enabled, (unsigned long long)sdbu,
                             (unsigned long long)sdb, (unsigned long long)sda, sdg, (unsigned)sdag,
                             (unsigned long long)hb, (unsigned long long)ha, hg, (unsigned)hag,
                             (unsigned long long)(hw_l1 ? hw_l1[hidx*4+0].key_epoch : 0),
                             (unsigned long long)(hw_l1 ? hw_l1[hidx*4+1].key_epoch : 0),
                             (unsigned long long)(hw_l1 ? hw_l1[hidx*4+2].key_epoch : 0),
                             (unsigned long long)(hw_l1 ? hw_l1[hidx*4+3].key_epoch : 0));
                if (hw_l1) {
                    for (int w = 0; w < 4; ++w)
                        std::fprintf(stderr, "[dbg-hot-way] w=%d va=%llx ep=%llx kva=%llx\n", w,
                                     (unsigned long long)hw_l1[hidx*4+w].key_va,
                                     (unsigned long long)hw_l1[hidx*4+w].key_epoch,
                                     (unsigned long long)hw_l1[hidx*4+w].kvm_fast_va);
                }
            }
            if (chain_enabled && !exec_in_kvm) {
                const uint32_t chain_idx =
                    static_cast<uint32_t>(((pc >> 2) ^ (pc >> 16)) & kChainBucketMask);
                JitChainEntry *ways = &impl_->chain_state->slots[chain_idx * 2u];
                JitChainEntry *ce_p = nullptr;
                uint32_t way_sel = 0u;
                if (ways[0].key_va == pc && ways[0].key_epoch == active_chain_ep)
                    way_sel = 0u;
                else if (ways[1].key_va == pc && ways[1].key_epoch == active_chain_ep)
                    way_sel = 1u;
                else if (ways[0].key_epoch != active_chain_ep)
                    way_sel = 0u;
                else if (ways[1].key_epoch != active_chain_ep)
                    way_sel = 1u;
                else
                    way_sel = 0u;
                ce_p = &ways[way_sel];
                JitChainEntry &ce = *ce_p;
                const BlockFn slot_fn =
                    (fast_fn != nullptr && chain_fast_merge_en) ? encode_chain_fast_fn(fast_fn) : fn;
                if (__atomic_load_n(&ce.key_va, __ATOMIC_ACQUIRE) != pc ||
                    __atomic_load_n(&ce.key_epoch, __ATOMIC_ACQUIRE) != active_chain_ep ||
                    ce.fn != slot_fn) {
                    __atomic_store_n(&ce.key_va, pc, __ATOMIC_RELAXED);
                    __atomic_store_n(&ce.fn, slot_fn, __ATOMIC_RELAXED);
                    __atomic_store_n(&ce.insns, insns, __ATOMIC_RELAXED);
                    __atomic_store_n(&ce.key_epoch, active_chain_ep, __ATOMIC_RELEASE);
                    impl_->p2->note_host_chain_va(pc);
                }
                if (patch_edge != nullptr) {
                    BlockFn edge_fn = fn;
                    if (edge_fn == nullptr) {
                        auto it = l2.find(key);
                        if (it != l2.end())
                            edge_fn = it->second.fn;
                    }
                    if (edge_fn != nullptr && patch_edge->expected_va == pc) {
                        __atomic_store_n(&patch_edge->fn, edge_fn, __ATOMIC_RELAXED);
                        __atomic_store_n(&patch_edge->insns, insns, __ATOMIC_RELAXED);
                        __atomic_store_n(&patch_edge->key_epoch, active_chain_ep,
                                         __ATOMIC_RELEASE);
                        if (impl_->chain_state->direct_edges != nullptr)
                            impl_->chain_state->direct_edges->add(patch_edge);
                    }
                    patch_edge = nullptr;
                }
            } else {
                patch_edge = nullptr;
            }
            if (log_dispatch) {
                if (had_evict) {
                    std::fprintf(
                        stats_fp,
                        "XLTDBG #%llu va=%016llx pa=%016llx mmu_mode=%u code_epoch=%llu "
                        "level=%s compile_ns=%llu block_insns=%llu slot_idx=%u "
                        "evicted_key=(va=%016llx,pa=%016llx,mode=%u,epoch=%llu)\n",
                        static_cast<unsigned long long>(debug_dispatches),
                        static_cast<unsigned long long>(pc), static_cast<unsigned long long>(pa),
                        static_cast<unsigned>(mode), static_cast<unsigned long long>(cepoch),
                        dbg_level, static_cast<unsigned long long>(dbg_compile_ns),
                        static_cast<unsigned long long>(insns), slot_idx,
                        static_cast<unsigned long long>(evicted_key.va),
                        static_cast<unsigned long long>(evicted_key.pa),
                        static_cast<unsigned>(evicted_key.mmu_mode),
                        static_cast<unsigned long long>(evicted_key.code_epoch));
                } else {
                    std::fprintf(
                        stats_fp,
                        "XLTDBG #%llu va=%016llx pa=%016llx mmu_mode=%u code_epoch=%llu "
                        "level=%s compile_ns=%llu block_insns=%llu slot_idx=%u\n",
                        static_cast<unsigned long long>(debug_dispatches),
                        static_cast<unsigned long long>(pc), static_cast<unsigned long long>(pa),
                        static_cast<unsigned>(mode), static_cast<unsigned long long>(cepoch),
                        dbg_level, static_cast<unsigned long long>(dbg_compile_ns),
                        static_cast<unsigned long long>(insns), slot_idx);
                }
                std::fflush(stats_fp);
                debug_dispatches++;
            }
            if (stats_interval_ns != 0 && (was_miss || (impl_->dispatch_count & 63ULL) == 0)) {
                const uint64_t now = now_ns();
                if (now - last_stats_ns >= stats_interval_ns) {
                    emit_cache_stats_line(pc, now);
                    last_stats_ns = now;
                }
            }

            uint64_t b_init = 0;
            if (chain_enabled) {
                /* Occasionally step budget by -1 so even-length call/return cycles do not
                 * phase-lock on a single block while keeping 87.5% BPU alignment. */
                uint64_t b = (chain_budget > 1 && (impl_->dispatch_count & 7ULL) == 7ULL)
                                 ? (chain_budget - 1ULL)
                                 : chain_budget;
                if (max_instructions != 0) {
                    const uint64_t rem = max_instructions > impl_->stats.instructions_executed
                                             ? (max_instructions - impl_->stats.instructions_executed)
                                             : 0ULL;
                    b = rem < 1024ULL ? 0ULL : std::min<uint64_t>(b, rem / 256ULL);
                }
                b_init = b;
                impl_->chain_state->budget = b;
            } else {
                impl_->chain_state->budget = 0;
            }
            impl_->last_pc = pc;
            const uint64_t cinsns_before = impl_->chain_state->chained_insns;
            impl_->chain_state->pending_patch_edge = nullptr;
            const bool use_fast_hooks =
                fast_hooks_base && (*fh.kernel_anchor != 0 || pc < 0xfffffe0000000000ULL);
            uint64_t watch_before = 0;
            uint64_t prof_t_call = 0;
            if (__builtin_expect(use_fast_hooks, 1)) {
                *fh.cur_pc = pc;
                *fh.block_pc_hint = pc;
                *fh.exit_reason = JitExitReason::kNormal;
                crash_diag_note_block(pc);
            } else {
                impl_->p2->note_block_pc(pc);
                crash_diag_note_block(pc);
                impl_->p2->clear_exit_reason();
                watch_arm_check(pc);
                watch_before = impl_->p2->watch_reg() >= 0 ? regs->x[impl_->p2->watch_reg()] : 0;
                prof_t_call = disp_prof ? now_ns() : 0;
                if (disp_prof && prof_loop_ts != 0)
                    prof_pre += prof_t_call - prof_loop_ts;
                if (pa_log_hits < pa_log_limit && pa_log_match(pc)) {
                    pa_log_hits++;
                    pa_logged = true;
                    impl_->p2->log_translation(pc);
                }
                if (watch_pc != 0 && pc == watch_pc && watch_hits < watch_limit) {
                    ++watch_hits;
                    dump_gprs("WATCH", pc, impl_->last_pc, regs);
                }
                /* XLT_INSN_TRACE_PC_OFF: the per-instruction trace lives in the interpreter
                 * (step_one), so a window block is executed there instead of through the JIT
                 * block.  A 64-instruction chunk keeps the cost bounded and re-enters this
                 * dispatcher at the next pc, where the window check runs again. */
                if (impl_->p2->insn_trace_window(pc) || impl_->p2->regs_trace_window(pc) ||
                    impl_->p2->force_interp_for_dump()) {
                    uint64_t step_cap = 64ULL;
                    if (max_instructions != 0) {
                        const uint64_t rem = max_instructions > impl_->stats.instructions_executed
                                                 ? (max_instructions - impl_->stats.instructions_executed)
                                                 : 0ULL;
                        if (rem == 0) {
                            if (error != nullptr) {
                                *error = "instruction limit exceeded at " + hex_value(pc);
                            }
                            close_stats();
                            return -1;
                        }
                        step_cap = std::min<uint64_t>(step_cap, rem);
                    }
                    regs->pc = pc;
                    uint64_t stepped = 0;
                    if (impl_->p2->step_block(step_cap, &stepped, error) != 0) {
                        close_stats();
                        return -1;
                    }
                    impl_->stats.instructions_executed += stepped;
                    impl_->stats.blocks_executed++;
                    pc = regs->pc;
                    patch_edge = nullptr;
                    continue;
                }
            }
            uint64_t next = 0;
            uint64_t hops_done = 0;
            uint64_t cinsns_done = 0;
            JitDirectEdge *returned_patch_edge = nullptr;
            uint64_t hw_slab_exit_ep = 0;
            uint32_t hw_dm_exit = 0;
            const uint64_t lf_tt1 = g_lprof_en ? now_ns() : 0;
            if (exec_in_kvm) {
                impl_->p2->sync_remote_invalidations();
                impl_->p2->sync_hwmmu_state();
                {
                    auto epoch_for = [&](uint8_t m, uint64_t va) -> uint64_t {
                        const uint8_t em = chain_epoch_mode(m);
                        return encode_chain_epoch(mc.chain_gen_by_mode[em & 7u], em,
                                                  impl_->p2->chain_space_token(va, m));
                    };
                    KvmVcpuCtrl *hctl = vc.hwmmu_vcpu->ctrl();
                    hctl->chain_epochs[0] = epoch_for(1u, 0ULL);
                    hctl->chain_epochs[1] = epoch_for(1u, 0xfffffe0000000000ULL);
                    hctl->chain_epochs[2] = epoch_for(3u, 0ULL);
                    hctl->chain_epochs[3] = epoch_for(3u, 0xfffffe0000000000ULL);
                    hctl->shared_epochs[0] = shared_epoch_for(0u);
                    hctl->shared_epochs[1] = shared_epoch_for(1u);
                    hctl->shared_epochs[2] = shared_epoch_for(2u);
                    hctl->shared_epochs[3] = shared_epoch_for(3u);
                    hctl->active_shared_epoch = shared_epoch_for(mode);
                    hw_chain->active_epoch_mode = epoch_for(mode, 0ULL);
                    hw_chain->active_epoch_mode_high =
                        epoch_for(mode, 0xfffffe0000000000ULL);
                    hctl->deferred_tlbi_seq = 0;
                }
                *vc.hwmmu_vcpu->regs_ptr() = *regs;
                uint64_t hw_b_init = 0;
                if (chain_enabled) {
                    hw_b_init = hwmmu_chain_budget;
                    if (max_instructions != 0) {
                        const uint64_t rem =
                            max_instructions > impl_->stats.instructions_executed
                                ? (max_instructions - impl_->stats.instructions_executed)
                                : 0ULL;
                        hw_b_init = rem < 1024ULL ? 0ULL : std::min<uint64_t>(hw_b_init, rem / 256ULL);
                    }
                }
                hw_chain->budget = hw_b_init;
                vc.hwmmu_vcpu->ctrl()->dbg_exit_cause = 0u;
                const uint64_t hw_cinsns_before = hw_chain->chained_insns;
                const uint64_t lf_tt2 = g_lprof_en ? now_ns() : 0;
                static const bool ic_sync_immediate_env = []() -> bool {
                    const char *v = std::getenv("XLT_HWMMU_IC_SYNC");
                    return v != nullptr && v[0] != '\0' && v[0] != '0';
                }();
                {
                    KvmVcpuCtrl *hctl = vc.hwmmu_vcpu->ctrl();
                    hctl->ic_sync_immediate = ic_sync_immediate_env ? 1u : 0u;
                    __atomic_store_n(&hctl->remote_active, 1u, __ATOMIC_SEQ_CST);
                    impl_->p2->sync_remote_invalidations();
                }
                const uint64_t hw_t0 = now_ns();
                const uint64_t hw_exit = vc.hwmmu_vcpu->run_ring3(
                    hwmmu_enter_va, reinterpret_cast<uint64_t>(fast_fn), error);
                const uint64_t hw_t1 = now_ns();
                __atomic_store_n(&vc.hwmmu_vcpu->ctrl()->remote_active, 0u, __ATOMIC_SEQ_CST);
                const uint64_t lf_tt3 = hw_t1;
                hw_slab_exit_ep = hw_chain->active_epoch_mode;
                hw_dm_exit = vc.hwmmu_vcpu->ctrl()->dirty_sysreg_mask;
                *regs = *vc.hwmmu_vcpu->regs_ptr();
                const uint64_t hw_b_after = hw_chain->budget;
                hops_done = (hw_b_init > hw_b_after) ? (hw_b_init - hw_b_after) : 0ULL;
                hw_chain->chained_hops += hops_done;
                cinsns_done = hw_chain->chained_insns - hw_cinsns_before;
                tls_kvm_ns += hw_t1 - hw_t0;
                tls_kvm_calls++;
                tls_kvm_insns += cinsns_done;
                {
                    if (__builtin_expect(g_lprof_en, 0)) {
                        static thread_local uint64_t lf_calls = 0, lf_kvm = 0, lf_insns = 0;
                        static thread_local uint64_t lf_norm = 0, lf_cm = 0, lf_cold = 0;
                        static thread_local uint64_t lf_pkvm = 0, lf_pinsns = 0;
                        static thread_local uint64_t lf_pnorm = 0, lf_pcm = 0, lf_pcold = 0;
                        static thread_local uint64_t lf_wall = 0;
                        static thread_local uint64_t lf_int80 = 0, lf_pf = 0, lf_loop = 0;
                        static thread_local uint64_t lf_last_i80 = 0, lf_last_pf = 0, lf_last_loop = 0;
                        static thread_local uint64_t lf_pint80 = 0, lf_ppf = 0, lf_ploop = 0;
                        static thread_local uint64_t lf_icnt = 0, lf_pcnt = 0, lf_picnt = 0, lf_ppcnt = 0;
                        static thread_local uint64_t lf_last_ic = 0, lf_last_pc = 0;
                        static thread_local uint64_t lf_rst[6] = {0,0,0,0,0,0}, lf_prst[6] = {0,0,0,0,0,0};
                        static thread_local uint64_t lf_last_rst[6] = {0,0,0,0,0,0};
                        static thread_local uint64_t lf_tlbi[8] = {0,0,0,0,0,0,0,0}, lf_ptlbi[8] = {0,0,0,0,0,0,0,0};
                        static thread_local uint64_t lf_last_tlbi[8] = {0,0,0,0,0,0,0,0};
                        static thread_local uint64_t lf_lastop = 0;
                        static thread_local uint64_t lf_cause[5] = {0,0,0,0,0};
                        static thread_local uint64_t lf_pcause[5] = {0,0,0,0,0};
                        KvmVcpuCtrl *lctrl = vc.hwmmu_vcpu->ctrl();
                        static thread_local uint64_t lf_cg = 0, lf_pcg = 0, lf_last_cg = 0;
                        static thread_local uint64_t lf_kr = 0, lf_ke = 0, lf_ki = 0, lf_pkr = 0, lf_pke = 0, lf_pki = 0, lf_lkr = 0, lf_lke = 0, lf_lki = 0;
                        static thread_local uint64_t lf_r3 = 0, lf_pr3 = 0, lf_lr3 = 0;
                        lf_kr += lctrl->stat_kvm_runs - lf_lkr; lf_lkr = lctrl->stat_kvm_runs;
                        lf_ke += lctrl->stat_kvm_eintr - lf_lke; lf_lke = lctrl->stat_kvm_eintr;
                        lf_ki += lctrl->stat_kvm_intr - lf_lki; lf_lki = lctrl->stat_kvm_intr;
                        lf_r3 += lctrl->stat_mon_ring3_tsc - lf_lr3; lf_lr3 = lctrl->stat_mon_ring3_tsc;
                        {
                            const uint64_t cg_now = impl_->codegen_ns_value;
                            lf_cg += cg_now - lf_last_cg;
                            lf_last_cg = cg_now;
                        }
                        lf_calls++;
                        lf_kvm += hw_t1 - hw_t0;
                        lf_insns += cinsns_done;
                        lf_int80 += lctrl->dbg_int80_tsc - lf_last_i80;
                        lf_last_i80 = lctrl->dbg_int80_tsc;
                        lf_pf += lctrl->dbg_pf_tsc - lf_last_pf;
                        lf_last_pf = lctrl->dbg_pf_tsc;
                        lf_loop += lctrl->dbg_loop_tsc - lf_last_loop;
                        lf_last_loop = lctrl->dbg_loop_tsc;
                        lf_icnt += lctrl->dbg_int80_cnt - lf_last_ic;
                        lf_last_ic = lctrl->dbg_int80_cnt;
                        lf_pcnt += lctrl->dbg_pf_cnt - lf_last_pc;
                        lf_last_pc = lctrl->dbg_pf_cnt;
                        for (int ri = 0; ri < 6; ++ri) {
                            lf_rst[ri] += lctrl->dbg_rst_src[ri] - lf_last_rst[ri];
                            lf_last_rst[ri] = lctrl->dbg_rst_src[ri];
                        }
                        for (int ti = 0; ti < 8; ++ti) {
                            lf_tlbi[ti] += lctrl->dbg_tlbi_ops[ti] - lf_last_tlbi[ti];
                            lf_last_tlbi[ti] = lctrl->dbg_tlbi_ops[ti];
                        }
                        lf_lastop = lctrl->dbg_tlbi_ops[3];
                        if (hw_exit == HWMMU_EXIT_CHAIN_MISS) lf_cm++;
                        else if (hw_exit == HWMMU_EXIT_COLD_ABORT) lf_cold++;
                        else {
                            lf_norm++;
                            if (lctrl->dbg_exit_cause < 5u) lf_cause[lctrl->dbg_exit_cause]++;
                        }
                        if ((lf_calls % 50000ULL) == 0ULL) {
                            const uint64_t pn = now_ns();
                            if (lf_wall != 0) {
                                const double dt = (double)(pn - lf_wall) / 1e9;
                                const double tscs = lctrl->tsc_per_sec != 0 ? (double)lctrl->tsc_per_sec : 2.0e9;
                                std::fprintf(stderr,
                                    "[hwmmu-lprof vcpu=%u] calls=%llu dt=%.2fs kvm=%.1f%% pre=%.1f%% prep=%.1f%% post=%.1f%% tail=%.1f%% cg=%.1f%% entries/s=%.0f insns/s=%.1fM norm=%llu(c=%llu/%llu/%llu/%llu/%llu) cm=%llu cold=%llu i80=%.1f%% pf=%.1f%% loop=%.1f%% icnt=%llu pcnt=%llu rst=%llu/%llu/%llu/%llu/%llu tlbi=%llu/%llu/%llu/%llu hq=%llu ic=%llu va=%llu asid=%llu op=%llx kr=%llu ke=%llu ki=%llu r3=%.1f%%\n",
                                    vc.hwmmu_vcpu->slot_id(), (unsigned long long)lf_calls, dt,
                                    100.0 * (double)(lf_kvm - lf_pkvm) / 1e9 / dt,
                                    100.0 * (double)tls_lf_pre / 1e9 / dt,
                                    100.0 * (double)tls_lf_prep / 1e9 / dt,
                                    100.0 * (double)tls_lf_post / 1e9 / dt,
                                    100.0 * (double)tls_lf_tail / 1e9 / dt,
                                    100.0 * (double)(lf_cg - lf_pcg) / 1e9 / dt,
                                    50000.0 / dt,
                                    (double)(lf_insns - lf_pinsns) / 1e6 / dt,
                                    (unsigned long long)(lf_norm - lf_pnorm),
                                    (unsigned long long)(lf_cause[0] - lf_pcause[0]),
                                    (unsigned long long)(lf_cause[1] - lf_pcause[1]),
                                    (unsigned long long)(lf_cause[2] - lf_pcause[2]),
                                    (unsigned long long)(lf_cause[3] - lf_pcause[3]),
                                    (unsigned long long)(lf_cause[4] - lf_pcause[4]),
                                    (unsigned long long)(lf_cm - lf_pcm),
                                    (unsigned long long)(lf_cold - lf_pcold),
                                    100.0 * (double)(lf_int80 - lf_pint80) / tscs / dt,
                                    100.0 * (double)(lf_pf - lf_ppf) / tscs / dt,
                                    100.0 * (double)(lf_loop - lf_ploop) / tscs / dt,
                                    (unsigned long long)(lf_icnt - lf_picnt),
                                    (unsigned long long)(lf_pcnt - lf_ppcnt),
                                    (unsigned long long)(lf_rst[0] - lf_prst[0]),
                                    (unsigned long long)(lf_rst[1] - lf_prst[1]),
                                    (unsigned long long)(lf_rst[2] - lf_prst[2]),
                                    (unsigned long long)(lf_rst[3] - lf_prst[3]),
                                    (unsigned long long)(lf_rst[4] - lf_prst[4]),
                                    (unsigned long long)(lf_tlbi[0] - lf_ptlbi[0]),
                                    (unsigned long long)(lf_tlbi[1] - lf_ptlbi[1]),
                                    (unsigned long long)(lf_tlbi[2] - lf_ptlbi[2]),
                                    (unsigned long long)(lf_tlbi[3] - lf_ptlbi[3]),
                                    (unsigned long long)(lf_tlbi[4] - lf_ptlbi[4]),
                                    (unsigned long long)(lf_tlbi[5] - lf_ptlbi[5]),
                                    (unsigned long long)(lf_tlbi[6] - lf_ptlbi[6]),
                                    (unsigned long long)(lf_tlbi[7] - lf_ptlbi[7]),
                                    (unsigned long long)lf_lastop,
                                    (unsigned long long)(lf_kr - lf_pkr),
                                    (unsigned long long)(lf_ke - lf_pke),
                                    (unsigned long long)(lf_ki - lf_pki),
                                    100.0 * (double)(lf_r3 - lf_pr3) / tscs / dt);
                                const KvmVcpuCtrl *shc = vc.hwmmu_vcpu->ctrl();
                                uint64_t sh_occ = 0, sh_cur = 0;
                                if (hw_shared != nullptr) {
                                    const uint64_t aep = shc->active_shared_epoch;
                                    const uint64_t s0 = shc->shared_epochs[0], s1 = shc->shared_epochs[1],
                                                   s2 = shc->shared_epochs[2], s3 = shc->shared_epochs[3];
                                    for (int ei = 0; ei < 5; ++ei) tls_sh_ep[ei] = 0;
                                    for (uint32_t si = 0; si < HWMMU_SHARED_SETS * HWMMU_SHARED_WAYS; ++si) {
                                        const uint64_t kv = __atomic_load_n(&hw_shared[si].key_va, __ATOMIC_RELAXED);
                                        if (kv != 0) {
                                            sh_occ++;
                                            const uint64_t ke = hw_shared[si].key_epoch;
                                            if (ke == s0) tls_sh_ep[0]++;
                                            else if (ke == s1) tls_sh_ep[1]++;
                                            else if (ke == s2) tls_sh_ep[2]++;
                                            else if (ke == s3) tls_sh_ep[3]++;
                                            else tls_sh_ep[4]++;
                                            if (hw_shared[si].key_epoch == aep) sh_cur++;
                                        }
                                    }
                                }
                                std::fprintf(stderr,
                                    "[hwmmu-lprof-sh vcpu=%u] l1miss=%llu taghit=%llu att=%llu ok=%llu fn=%llu walk=%llu exec=%llu pa=%llu ep=%llu l1=%llu occ=%llu cur=%llu ek=%llu nk=%llu l2=%zu sg=%llu cg=%llu ase=%llx se=%llx/%llx/%llx/%llx b=%llu/%llu/%llu/%llu/%llu/%llu/%llu\n",
                                    vc.hwmmu_vcpu->slot_id(),
                                    (unsigned long long)shc->dbg_sh_l1miss,
                                    (unsigned long long)shc->dbg_sh_taghit,
                                    (unsigned long long)shc->dbg_sh_attempts,
                                    (unsigned long long)shc->dbg_sh_ok,
                                    (unsigned long long)shc->dbg_sh_fail_fn,
                                    (unsigned long long)shc->dbg_sh_fail_walk,
                                    (unsigned long long)shc->dbg_sh_fail_exec,
                                    (unsigned long long)shc->dbg_sh_fail_pa,
                                    (unsigned long long)shc->dbg_sh_fail_epoch,
                                    (unsigned long long)shc->dbg_sh_fail_l1,
                                    (unsigned long long)sh_occ, (unsigned long long)sh_cur,
                                    (unsigned long long)tls_cm_after_ek, (unsigned long long)tls_cm_after_nk,
                                    mc.l2.size(),
                                    (unsigned long long)mc.shared_gen, (unsigned long long)mc.chain_gen,
                                    (unsigned long long)shc->active_shared_epoch,
                                    (unsigned long long)shc->shared_epochs[0],
                                    (unsigned long long)shc->shared_epochs[1],
                                    (unsigned long long)shc->shared_epochs[2],
                                    (unsigned long long)shc->shared_epochs[3],
                                    (unsigned long long)impl_->chain_bump_page,
                                    (unsigned long long)impl_->chain_bump_cep,
                                    (unsigned long long)impl_->chain_bump_tlbep,
                                    (unsigned long long)impl_->chain_bump_mode,
                                    (unsigned long long)impl_->chain_bump_ic,
                                    (unsigned long long)impl_->chain_bump_force,
                                    (unsigned long long)impl_->chain_bump_zero);
                                std::fprintf(stderr,
                                    "[hwmmu-lprof-shd vcpu=%u] cm_abs=%llu cm_exact=%llu cm_olive=%llu cm_stale=%llu sh_ins=%llu/%llu/%llu/%llu sh_why=%llu/%llu/%llu/%llu ep=%llu/%llu/%llu/%llu/%llu\n",
                                    vc.hwmmu_vcpu->slot_id(),
                                    (unsigned long long)tls_cm_abs, (unsigned long long)tls_cm_exact,
                                    (unsigned long long)tls_cm_otherep, (unsigned long long)tls_cm_stale,
                                    (unsigned long long)tls_sh_ins[0], (unsigned long long)tls_sh_ins[1],
                                    (unsigned long long)tls_sh_ins[2], (unsigned long long)tls_sh_ins[3],
                                    (unsigned long long)tls_sh_exact, (unsigned long long)tls_sh_empty,
                                    (unsigned long long)tls_sh_stale, (unsigned long long)tls_sh_rr,
                                    (unsigned long long)tls_sh_ep[0], (unsigned long long)tls_sh_ep[1],
                                    (unsigned long long)tls_sh_ep[2], (unsigned long long)tls_sh_ep[3],
                                    (unsigned long long)tls_sh_ep[4]);
                                tls_lf_pre = tls_lf_prep = tls_lf_post = tls_lf_tail = 0;
                                lf_pcg = lf_cg;
                            }
                            lf_wall = pn;
                            lf_pkvm = lf_kvm; lf_pinsns = lf_insns;
                            lf_pnorm = lf_norm; lf_pcm = lf_cm; lf_pcold = lf_cold;
                            for (int ci = 0; ci < 5; ++ci) lf_pcause[ci] = lf_cause[ci];
                            lf_pint80 = lf_int80; lf_ppf = lf_pf; lf_ploop = lf_loop;
                            lf_picnt = lf_icnt; lf_ppcnt = lf_pcnt;
                            lf_pkr = lf_kr; lf_pke = lf_ke; lf_pki = lf_ki;
                            lf_pr3 = lf_r3;
                            for (int ri = 0; ri < 6; ++ri) lf_prst[ri] = lf_rst[ri];
                            for (int ti = 0; ti < 8; ++ti) lf_ptlbi[ti] = lf_tlbi[ti];
                        }
                    }
                }
                KvmVcpuCtrl *hctrl = vc.hwmmu_vcpu->ctrl();
                if (__builtin_expect(hctrl->dirty_sysreg_mask != 0u || hctrl->excl_valid != 0u, 0)) {
                    const uint32_t dm = hctrl->dirty_sysreg_mask;
                    hctrl->dirty_sysreg_mask = 0u;
                    tls_hw_dirty_ev++;
                    if (dm & 1u) impl_->p2->sysreg_write(0xde82u, hctrl->tpidr_el0);
                    if (dm & 2u) impl_->p2->sysreg_write(0xde83u, hctrl->tpidrro_el0);
                    if (dm & 4u) impl_->p2->sysreg_write(0xc684u, hctrl->tpidr_el1);
                    if (dm & 8u) impl_->p2->sysreg_write(0xda20u, hctrl->cached_fpcr);
                    if (dm & 131072u) impl_->p2->sysreg_write(0xda21u, hctrl->cached_fpsr);
                    if (dm & 128u) impl_->p2->sysreg_write(0xc681u, hctrl->contextidr_el1);
                    if (dm & 256u) impl_->p2->sysreg_write(0xc101u, hctrl->ttbr1_el1);
                    if (dm & 512u) impl_->p2->sysreg_write(0xf78du, hctrl->gxf_regs[0]);
                    if (dm & 1024u) impl_->p2->sysreg_write(0xf78eu, hctrl->gxf_regs[6]);
                    if (dm & 2048u) impl_->p2->sysreg_write(0xf788u, hctrl->gxf_regs[7]);
                    if (dm & 65536u) impl_->p2->sysreg_write(0xf798u, hctrl->gxf_regs[5]);
                    if (dm & 4096u) {
                        const uint32_t nic = hctrl->pending_ic_count < HWMMU_MAX_PENDING_IC
                                                 ? hctrl->pending_ic_count
                                                 : HWMMU_MAX_PENDING_IC;
                        tls_hw_ic_ops += nic + (hctrl->pending_ic_overflow ? 1u : 0u);
                        for (uint32_t i = 0; i < nic; ++i)
                            impl_->p2->ic_ivau_at(hctrl->pending_ic_vas[i],
                                                  hctrl->pending_ic_pas[i]);
                        if (hctrl->pending_ic_overflow) impl_->p2->ic_iallu_broadcast();
                        hctrl->pending_ic_count = 0;
                        hctrl->pending_ic_overflow = 0;
                        std::memset(hctrl->ic_poison_bloom, 0, sizeof(hctrl->ic_poison_bloom));
                    }
                    if (dm & 16u) {
                        static const bool no_import = std::getenv("XLT_HWMMU_NO_IMPORT") != nullptr;
                        if (no_import) impl_->p2->set_hwmmu_pstate(hctrl->pstate);
                        else impl_->p2->import_hwmmu_state(hctrl);
                    }
                    if (hctrl->excl_valid != 0u) {
                        impl_->p2->import_hwmmu_excl(hctrl->excl_addr, hctrl->excl_size,
                                                     hctrl->excl_val);
                        hctrl->excl_valid = 0u;
                    } else if (dm & 32u) {
                        xlt_excl_clrex();
                    }
                    if (dm & 64u) impl_->p2->apply_hwmmu_timer_cval(hctrl->cntv_cval_el0);
                    if (dm & 8192u) impl_->p2->set_hwmmu_event_flag(hctrl->event_flag != 0u);
                    if (dm & 32768u) impl_->p2->set_hwmmu_par_el1(hctrl->par_el1);
                    if (dm & 16384u) {
                        const uint32_t n = hctrl->pending_tlbi_count < HWMMU_MAX_PENDING_TLBI
                                               ? hctrl->pending_tlbi_count
                                               : HWMMU_MAX_PENDING_TLBI;
                        tls_hw_tlbi_ops += n + (hctrl->pending_tlbi_overflow ? 1u : 0u);
                        const uint8_t *hw_slab_base =
                            reinterpret_cast<const uint8_t *>(hctrl) - HWMMU_OFF_CTRL;
                        const uint64_t *raw_q = reinterpret_cast<const uint64_t *>(
                            hw_slab_base + HWMMU_OFF_PENDING_TLBI);
                        const uint64_t *op_q = raw_q + HWMMU_MAX_PENDING_TLBI;
                        if (hctrl->pending_tlbi_overflow) {
                            tls_hw_tlbi_ovf++;
                            if (hctrl->pending_tlbi_overflow > tls_hw_tlbi_ovf_max)
                                tls_hw_tlbi_ovf_max = hctrl->pending_tlbi_overflow;
                        }
                        for (uint32_t i = 0; i < n; ++i)
                            impl_->p2->tlbi_op_operand(
                                static_cast<uint32_t>(raw_q[i]), op_q[i]);
                        if (hctrl->pending_tlbi_overflow)
                            impl_->p2->tlbi_op_operand(0xd5088300u, 0u);
                        hctrl->pending_tlbi_count = 0;
                        hctrl->pending_tlbi_overflow = 0;
                    }
                }
                if (impl_->p2->take_remote_bcast_pending())
                    impl_->p2->wait_remote_shadow_acks();
                impl_->p2->sync_hwmmu_active_sp();
                /* M9.2 Zero-Ping-Pong Adaptive Demotion:
                 * On Haswell/Xeon, a KVM_RUN round-trip costs ~3.5-5K cycles (IBPB + L1D flush).
                 * If a block consistently exits KVM with 0 chained hops (e.g., 6-insn wrapper
                 * before SHA256/AES/SVC/LDXR/MMIO polling), demote it to Host SoftTLB after 16
                 * consecutive 0-hop exits (or 4 MMIO aborts) so ping-pong loops run at 0 VM-Exits! */
                static thread_local std::unique_ptr<uint8_t[]> tls_hw_zstreak_storage;
                if (!tls_hw_zstreak_storage) tls_hw_zstreak_storage = std::make_unique<uint8_t[]>(kChainBuckets);
                uint8_t *const tls_hw_zstreak = tls_hw_zstreak_storage.get();
                static thread_local uint64_t tls_hw_demotes = 0;
                static const uint32_t hwmmu_demote_max = []() -> uint32_t {
                    const char *v = std::getenv("XLT_HWMMU_DEMOTE_MAX");
                    if (v != nullptr && v[0] != '\0')
                        return static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
                    return 0u;
                }();
                const uint32_t zidx =
                    static_cast<uint32_t>(((pc >> 2) ^ (pc >> 16)) & kChainBucketMask);
                if (hops_done > 0ULL) {
                    tls_hw_zstreak[zidx] = 0u;
                } else if (hw_exit == HWMMU_EXIT_COLD_ABORT) {
                    const uint8_t inc =
                        (hw_exit == HWMMU_EXIT_COLD_ABORT &&
                         hctrl->fault_kind == HWMMU_FAULT_PF_MMIO)
                            ? 16u
                            : 1u;
                    uint8_t cur_z = tls_hw_zstreak[zidx];
                    cur_z = static_cast<uint8_t>(cur_z + inc);
                    if (hwmmu_demote_max != 0u && cur_z >= hwmmu_demote_max) {
                        tls_hw_zstreak[zidx] = 0u;
                        auto dit = l2.find(key);
                        if (dit != l2.end() && dit->second.backend == 5u) {
                            TranslateOptions dopts =
                                make_opts(mmu_now, pa, cepoch, mode, dit->second.tier);
                            dopts.hw_mmu = false;
                            uint8_t d_tier = dit->second.tier;
                            uint8_t d_backend = 0u;
                            void *d_fast = nullptr;
                            void *d_pic = nullptr;
                            uint64_t d_insns = 0;
                            dopts.out_tier = &d_tier;
                            dopts.out_backend = &d_backend;
                            dopts.out_fast_code = &d_fast;
                            dopts.out_pic_code = &d_pic;
                            std::string derr;
                            const Impl::RamMap dmap = impl_->ram_map_for(pc);
                            BlockFn dfn = impl_->jit->get(pc, dmap.host, dmap.base, dmap.size,
                                                          &d_insns, &derr, dopts, dmap.index);
                            if (dfn != nullptr && d_insns != 0 && d_backend != 5u) {
                                dit->second.fn = dfn;
                                dit->second.fast_fn = d_fast;
                                dit->second.pic_fn = d_pic;
                                dit->second.insns = d_insns;
                                dit->second.tier = d_tier;
                                dit->second.backend = d_backend;
                                write_l1_slot(slot, key, dfn, d_fast, d_pic, d_insns, d_tier,
                                              d_backend);
                                if (hw_chain != nullptr && hw_l1 != nullptr) {
                                    const uint32_t cidx = static_cast<uint32_t>(
                                        ((pc >> 2) ^ (pc >> 16)) &
                                        kChainBucketMask);
                                    const uint32_t l1cidx = cidx;
                                    JitChainEntry *hways = &hw_chain->slots[cidx * 2u];
                                    if (hways[0].key_va == pc && hways[0].key_epoch == active_chain_ep)
                                        hways[0].key_epoch = 0;
                                    if (hways[1].key_va == pc && hways[1].key_epoch == active_chain_ep)
                                        hways[1].key_epoch = 0;
                                    HwMmuL1Slot *l1set = &hw_l1[l1cidx * HWMMU_L1_WAYS];
                                    for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w) {
                                        if (l1set[w].key_va == pc &&
                                            l1set[w].key_epoch == active_chain_ep)
                                            l1set[w].key_epoch = 0;
                                    }
                                    clear_shared_for_pc(pc);
                                }
                                tls_hw_demotes++;
                                tls_demoted_pcs.insert(pc);
                            }
                        }
                    } else {
                        tls_hw_zstreak[zidx] = cur_z;
                    }
                }
                if (g_lprof_en) {
                    const uint64_t lf_tt4 = now_ns();
                    tls_lf_pre += lf_tt1 - lf_tt0;
                    tls_lf_prep += lf_tt2 - lf_tt1;
                    tls_lf_post += lf_tt4 - lf_tt3;
                    if (tls_lf_prev_t4 != 0) tls_lf_tail += lf_tt0 - tls_lf_prev_t4;
                    tls_lf_prev_t4 = lf_tt4;
                }
                static const bool hwmmu_stats_en = []() -> bool {
                    const char *v = std::getenv("XLT_HWMMU_STATS");
                    return v != nullptr && v[0] != '\0' && v[0] != '0';
                }();
                if (__builtin_expect(hwmmu_stats_en, 0)) {
                    static thread_local uint64_t tls_calls = 0, tls_aborts = 0, tls_hops = 0;
                    static thread_local uint64_t tls_b0 = 0, tls_in_l1 = 0, tls_not_l1 = 0;
                    static thread_local uint64_t tls_direct = 0, tls_cmiss = 0;
                    static thread_local uint64_t tls_cm_epmis = 0, tls_cm_epmatch = 0, tls_cm_slabzero = 0;
                    static thread_local uint64_t tls_cm_found = 0, tls_cm_found_zero = 0, tls_cm_notfound = 0;
                    static thread_local std::unordered_set<uint64_t> tls_cm_abs_pairs;
                    static thread_local std::unordered_set<uint64_t> tls_cm_abs_vas;
                    static thread_local uint64_t tls_cm_known = 0, tls_cm_known_rep = 0;
                    static thread_local std::unordered_set<uint64_t> tls_cm_known_pairs;
                    static thread_local uint64_t tls_l1_stale = 0, tls_l1_absent = 0;
                    static thread_local uint64_t tls_abort_kind[8] = {};
                    static thread_local std::unordered_set<uint64_t> tls_cm_vas_probe;
                    static thread_local std::unordered_set<uint64_t> tls_cm_pairs_probe;
                    static thread_local std::unordered_set<uint64_t> tls_cm_vapas_probe;
                    static thread_local uint64_t tls_cm_range_ev[16] = {};
                    static thread_local uint64_t tls_cm_range_va[16] = {};
                    static thread_local std::unordered_map<uint64_t, uint64_t> tls_notl1_hist;
                    static thread_local std::unordered_map<uint64_t, uint64_t> tls_notl1_cm_hist;
                    static thread_local std::unordered_map<std::string, uint64_t> tls_rejexit_hist;
                    static thread_local std::unordered_map<std::string, uint64_t> tls_rejexit_cm_hist;
                    static thread_local std::unordered_map<uint32_t, uint64_t> tls_direct_word_hist;
                    static thread_local std::unordered_map<uint32_t, uint64_t> tls_cold_word_hist;
                    static thread_local std::unordered_map<uint64_t, uint64_t> tls_cold_va_hist;
                    static thread_local std::unordered_map<uint64_t, uint64_t> tls_k15_hist;
                    static thread_local uint64_t tls_dir_cause[5] = {};
                    tls_calls++;
                    tls_hops += hops_done;
                    if (hw_exit == HWMMU_EXIT_COLD_ABORT) {
                        tls_aborts++;
                        if (hctrl->fault_kind < 8u) tls_abort_kind[hctrl->fault_kind]++;
                        {
                            const uint64_t fk = (hctrl->fault_kind < 8u) ? hctrl->fault_kind : 7u;
                            tls_cold_va_hist[(fk << 60) | (hctrl->fault_va >> 16)]++;
                        }
                        if (hctrl->exit_next_pc != 0u) {
                            uint64_t cwpa = 0;
                            uint32_t cwfsc = 0, cword = 0;
                            if (impl_->p2->mmu_translate_fetch(hctrl->exit_next_pc, &cwpa, &cwfsc))
                                (void)impl_->p2->read_phys_u32(cwpa, &cword);
                            tls_cold_word_hist[cword]++;
                        }
                    } else if (hw_b_after == 0) {
                        tls_b0++;
                    } else {
                        const bool is_cm = (hw_exit == HWMMU_EXIT_CHAIN_MISS);
                        if (is_cm) {
                            tls_cmiss++;
                            if (hw_shared != nullptr && hctrl->exit_next_pc != 0u) {
                                const uint64_t nxv = hctrl->exit_next_pc;
                                const uint32_t idx = static_cast<uint32_t>(((nxv >> 2) ^ (nxv >> 16)) & HWMMU_SHARED_SET_MASK);
                                const HwMmuSharedSlot *sset = &hw_shared[idx * HWMMU_SHARED_WAYS];
                                int cat = 0;
                                for (uint32_t wi = 0; wi < HWMMU_SHARED_WAYS; ++wi) {
                                    if (sset[wi].key_va == nxv) {
                                        if (sset[wi].key_epoch == hctrl->active_shared_epoch) cat = 1;
                                        else if (sset[wi].key_epoch == hctrl->shared_epochs[1] ||
                                                 sset[wi].key_epoch == hctrl->shared_epochs[3]) cat = 2;
                                        else cat = 3;
                                    }
                                }
                                if (cat == 0) tls_cm_abs++;
                                else if (cat == 1) tls_cm_exact++;
                                else if (cat == 2) tls_cm_otherep++;
                                else tls_cm_stale++;
                            }
                            if (hw_slab_exit_ep == 0) tls_cm_slabzero++;
                            else if (hw_slab_exit_ep == active_chain_ep) tls_cm_epmatch++;
                            else tls_cm_epmis++;
                        } else {
                            tls_direct++;
                            if (hctrl->dbg_exit_cause < 5u) tls_dir_cause[hctrl->dbg_exit_cause]++;
                        }
                        if (!is_cm && hctrl->exit_next_pc != 0u) {
                            uint64_t dwpa = 0;
                            uint32_t dwfsc = 0, dword = 0;
                            if (impl_->p2->mmu_translate_fetch(hctrl->exit_next_pc - 4, &dwpa, &dwfsc))
                                (void)impl_->p2->read_phys_u32(dwpa, &dword);
                            tls_direct_word_hist[dword]++;
                        }
                        if (is_cm && tls_dbg_hot_pc == 0 && tls_cmiss > 200000u) {
                            tls_dbg_hot_pc = hctrl->exit_next_pc;
                            std::fprintf(stderr, "[dbg-hot-set] nx=%llx curpc=%llx ep=%llx mode=%u\n",
                                         (unsigned long long)tls_dbg_hot_pc,
                                         (unsigned long long)pc,
                                         (unsigned long long)active_chain_ep, (unsigned)mode);
                        } else if (is_cm && hctrl->exit_next_pc == tls_dbg_hot_pc && tls_dbg_hot_n < 40u) {
                            ++tls_dbg_hot_n;
                            const uint32_t hci = static_cast<uint32_t>(((hctrl->exit_next_pc >> 2) ^ (hctrl->exit_next_pc >> 16)) & kChainBucketMask);
                            std::fprintf(stderr, "[dbg-hot-exit] nx=%llx ep=%llx curpc=%llx mode=%u ch0=%llx/%llx ch1=%llx/%llx\n",
                                         (unsigned long long)hctrl->exit_next_pc,
                                         (unsigned long long)active_chain_ep,
                                         (unsigned long long)pc, (unsigned)mode,
                                         (unsigned long long)(hw_chain ? hw_chain->slots[hci*2].key_va : 0),
                                         (unsigned long long)(hw_chain ? hw_chain->slots[hci*2].key_epoch : 0),
                                         (unsigned long long)(hw_chain ? hw_chain->slots[hci*2+1].key_va : 0),
                                         (unsigned long long)(hw_chain ? hw_chain->slots[hci*2+1].key_epoch : 0));
                            std::fprintf(stderr, "[dbg-hot-cause] rci=%d hpi=%d hpoi=%d hic=%d cep=%llu/%llu p2=%llu/%llu cur=%llx force=%d cg=%llu mchg=%d schg=%d gen=%llu\n",
                                         (int)real_chain_inval, (int)had_page_invalidation,
                                         (int)had_pa_only_inval, (int)had_ic_verify_bump,
                                         (unsigned long long)cepoch, (unsigned long long)chain_last_cepoch,
                                         (unsigned long long)p2_ep, (unsigned long long)chain_last_p2_epoch,
                                         (unsigned long long)cur_active_ep,
                                         (int)(cur_active_ep == kChainForceInvalidEpoch),
                                         (unsigned long long)chain_gen, (int)mode_changed,
                                         (int)space_changed, (unsigned long long)mc.chain_gen_by_mode[chain_epoch_mode(mode) & 7u]);
                        }
                        auto &rej_hist = is_cm ? tls_rejexit_cm_hist : tls_rejexit_hist;
                        auto &nl1_hist = is_cm ? tls_notl1_cm_hist : tls_notl1_hist;
                        const uint64_t nx = hctrl->exit_next_pc;
                        tls_xnext = nx;
                        const uint32_t cidx = static_cast<uint32_t>(
                            ((nx >> 2) ^ (nx >> 16)) & kChainBucketMask);
                        bool found = false;
                        if (hw_l1 != nullptr) {
                            for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w) {
                                if (hw_l1[cidx * HWMMU_L1_WAYS + w].key_va == nx &&
                                    hw_l1[cidx * HWMMU_L1_WAYS + w].key_epoch == active_chain_ep) {
                                    found = true;
                                    break;
                                }
                            }
                        }
                        if (found) {
                            tls_in_l1++;
                            if (is_cm) {
                                tls_cm_found++;
                                uint64_t kva = 0;
                                if (hw_l1 != nullptr) {
                                    for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w)
                                        if (hw_l1[cidx * HWMMU_L1_WAYS + w].key_va == nx &&
                                            hw_l1[cidx * HWMMU_L1_WAYS + w].key_epoch == active_chain_ep)
                                            kva = hw_l1[cidx * HWMMU_L1_WAYS + w].kvm_fast_va;
                                }
                                if (kva == 0) tls_cm_found_zero++;
                                static thread_local unsigned cmfdbg = 0;
                                if (cmfdbg < 12u) {
                                    ++cmfdbg;
                                    const JitChainEntry *hs = hw_chain->slots + cidx * 2u;
                                    std::fprintf(stderr,
                                        "[dbg-cmf] vcpu=%u nx=%llx ep=%llx slabep=%llx kva=%llx pc=%llx mode=%u ch=%llx/%llx,%llx/%llx l1arr=%lu/%lu\n",
                                        vc.hwmmu_vcpu->slot_id(),
                                        (unsigned long long)nx, (unsigned long long)active_chain_ep,
                                        (unsigned long long)hw_slab_exit_ep, (unsigned long long)kva,
                                        (unsigned long long)pc, (unsigned)mode,
                                        (unsigned long long)hs[0].key_va, (unsigned long long)hs[0].key_epoch,
                                        (unsigned long long)hs[1].key_va, (unsigned long long)hs[1].key_epoch,
                                        0UL, 0UL);
                                }
                            }
                            static thread_local unsigned l1dbg_n = 0;
                            if (l1dbg_n < 20u &&
                                hwmmu_l1dbg_enabled()) {
                                ++l1dbg_n;
                                const JitChainEntry *hs = &hw_chain->slots[cidx * 2u];
                                const HwMmuL1Slot *l1e = nullptr;
                                for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w)
                                    if (hw_l1[cidx * HWMMU_L1_WAYS + w].key_va == nx &&
                                        hw_l1[cidx * HWMMU_L1_WAYS + w].key_epoch == active_chain_ep)
                                        l1e = &hw_l1[cidx * HWMMU_L1_WAYS + w];
                                uint32_t other_idx = 0;
                                bool other = false;
                                for (uint32_t b = 0; b < kChainBuckets; ++b) {
                                    if (b == cidx) continue;
                                    for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w) {
                                        if (hw_l1[b * HWMMU_L1_WAYS + w].key_va == nx &&
                                            hw_l1[b * HWMMU_L1_WAYS + w].key_epoch == active_chain_ep) {
                                            other = true; other_idx = b; break;
                                        }
                                    }
                                    if (other) break;
                                }
                                std::fprintf(stderr,
                                    "[dbg-l1] vcpu=%u nx=%llx ep=%llx kvm_ep=%llx hw_l1=%p raw=%p cidx=%u s0=%llx/%llx/%llx s1=%llx/%llx/%llx l1idx=%u l1va=%llx l1kva=%llx other=%d/%u mode=%u\n",
                                    vc.hwmmu_vcpu->slot_id(),
                                    (unsigned long long)nx,
                                    (unsigned long long)active_chain_ep,
                                    (unsigned long long)hw_chain->active_epoch_mode,
                                    (void *)hw_l1,
                                    (void *)vc.hwmmu_vcpu->compact_l1_raw(),
                                    cidx,
                                    (unsigned long long)hs[0].key_va, (unsigned long long)hs[0].key_epoch,
                                    (unsigned long long)(uintptr_t)hs[0].fn,
                                    (unsigned long long)hs[1].key_va, (unsigned long long)hs[1].key_epoch,
                                    (unsigned long long)(uintptr_t)hs[1].fn,
                                    l1e ? static_cast<unsigned>((l1e - hw_l1) / 4u) : 0u,
                                    l1e ? (unsigned long long)l1e->key_va : 0ULL,
                                    l1e ? (unsigned long long)l1e->kvm_fast_va : 0ULL,
                                    (int)other, other_idx, (unsigned)mode);
                            }
                        }
                        else {
                            tls_not_l1++;
                            if (is_cm) {
                            tls_cm_notfound++;
                            tls_cm_pending_nx = hctrl->exit_next_pc;
                            tls_cm_pending_ep = active_chain_ep;
                            {
                                const uint64_t pv = nx >> 12;
                                uint64_t ppa = 0;
                                uint32_t pfsc = 0;
                                const bool pok = impl_->p2->mmu_translate_fetch(nx, &ppa, &pfsc);
                                const uint64_t pp = pok ? (ppa >> 12) : 0xffffffffULL;
                                if (tls_cm_vas_probe.size() < 5000000u) tls_cm_vas_probe.insert(pv);
                                if (tls_cm_pairs_probe.size() < 8000000u)
                                    tls_cm_pairs_probe.insert((pv * 0x9e3779b97f4a7c15ULL) ^ active_chain_ep);
                                if (tls_cm_vapas_probe.size() < 5000000u)
                                    tls_cm_vapas_probe.insert((pv * 0x9e3779b97f4a7c15ULL) ^ pp);
                                const uint64_t rb = (nx >> 28) & 15u;
                                tls_cm_range_ev[rb]++;
                            }
                                if (tls_cm_abs_pairs.size() < 4000000u)
                                    tls_cm_abs_pairs.insert(
                                        nx ^ (active_chain_ep * 0x9e3779b97f4a7c15ULL));
                                if (tls_cm_abs_vas.size() < 2000000u)
                                    tls_cm_abs_vas.insert(nx);
                            }
                            bool stale = false;
                            if (hw_l1 != nullptr) {
                                for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w) {
                                    if (hw_l1[cidx * HWMMU_L1_WAYS + w].key_va == nx &&
                                        hw_l1[cidx * HWMMU_L1_WAYS + w].key_epoch != 0ULL &&
                                        hw_l1[cidx * HWMMU_L1_WAYS + w].key_epoch != active_chain_ep) {
                                        stale = true;
                                        break;
                                    }
                                }
                            }
                            if (stale) tls_l1_stale++;
                            else tls_l1_absent++;
                            if (tls_calls >= 350000ULL && tls_calls <= 500000ULL)
                                nl1_hist[nx]++;
                            std::string rreason;
                            if (tls_demoted_pcs.count(nx))
                                rej_hist["(demoted-block)"]++;
                            else if (hwmmu_reject_reason_for_pc(nx, &rreason))
                                rej_hist[rreason]++;
                            else {
                                char kb[32];
                                const int ck = get_comp_kind(nx);
                                std::snprintf(kb, sizeof(kb), "(unknown-k%d-m%d)", ck & 15, ck >> 4);
                                rej_hist[kb]++;
                                if (ck >= 0) {
                                    const uint8_t tmode = static_cast<uint8_t>(ck >> 4);
                                    if (tmode >= 1u && tmode <= 3u && hw_l1 != nullptr) {
                                        const uint8_t em2 = chain_epoch_mode(tmode);
                                        const uint64_t exp = encode_chain_epoch(
                                            mc.chain_gen_by_mode[em2 & 7u], em2,
                                            impl_->p2->chain_space_token(nx, tmode));
                                        bool ehit = false, eoth = false;
                                        for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w) {
                                            const HwMmuL1Slot &e = hw_l1[cidx * HWMMU_L1_WAYS + static_cast<uint32_t>(w)];
                                            if (e.key_va == nx && e.key_epoch != 0ULL) {
                                                if (e.key_epoch == exp) ehit = true;
                                                else eoth = true;
                                            }
                                        }
                                        if (ehit) tls_cm_exp_hit++;
                                        else if (eoth) tls_cm_exp_other++;
                                        else tls_cm_exp_abs++;
                                        if ((ck & 15) == 6 &&
                                            tls_ins_pairs.count(nx ^ (exp * 0x9e3779b97f4a7c15ULL)))
                                            tls_cm_exp_rep++;
                                    }
                                    tls_cm_known++;
                                    if (!tls_cm_known_pairs.insert(nx ^ (active_chain_ep * 0x9e3779b97f4a7c15ULL)).second)
                                        tls_cm_known_rep++;
                                }
                                if (ck < 0) {
                                    if (tls_k15_hist.size() < 200000u) tls_k15_hist[nx]++;
                                    static thread_local std::unordered_set<uint64_t> k15_seen;
                                    if (k15_seen.size() < 24u && k15_seen.insert(nx).second) {
                                        k15_watch_add(nx);
                                        uint64_t tpa = 0; uint32_t tw = 0; uint32_t tfsc = 0;
                                        const bool tok = impl_->p2->mmu_translate_fetch(nx, &tpa, &tfsc);
                                        if (tok) (void)impl_->p2->read_phys_u32(tpa, &tw);
                                        std::string rr2;
                                        const bool rr = hwmmu_reject_reason_for_pc(nx, &rr2);
                                        std::fprintf(stderr, "[dbg-k15] vcpu=%u nx=%llx mode=%u tok=%d tpa=%llx tw=%08x fsc=%x rr=%d %s\n",
                                            vc.hwmmu_vcpu->slot_id(), (unsigned long long)nx, (unsigned)mode,
                                            (int)tok, (unsigned long long)tpa, tw, tfsc, (int)rr, rr ? rr2.c_str() : "");
                                    }
                                }
                                if ((ck & 15) == 6) {
                                    static thread_local uint64_t k6_total = 0, k6_same = 0, k6_other = 0, k6_abs = 0;
                                    static thread_local std::unordered_map<uint64_t, uint64_t> k6_pcs;
                                    static thread_local std::unordered_set<uint64_t> k6_det;
                                    k6_total++;
                                    int n_same = 0, n_other = 0;
                                    uint64_t oth_ep = 0;
                                    uint32_t oth_b = 0;
                                    if (hw_l1 != nullptr) {
                                        for (uint32_t b = 0; b < kChainBuckets; ++b) {
                                            for (int w = 0; w < static_cast<int>(HWMMU_L1_WAYS); ++w) {
                                                const HwMmuL1Slot &e = hw_l1[b * HWMMU_L1_WAYS + static_cast<uint32_t>(w)];
                                                if (e.key_va == nx && e.key_epoch != 0) {
                                                    if (e.key_epoch == active_chain_ep) n_same++;
                                                    else { n_other++; oth_ep = e.key_epoch; oth_b = b; }
                                                }
                                            }
                                        }
                                    }
                                    if (n_same) k6_same++;
                                    else if (n_other) k6_other++;
                                    else k6_abs++;
                                    k6_pcs[nx]++;
                                    if (k6_det.size() < 24u && k6_det.insert(nx).second) {
                                        const uint32_t wi = static_cast<uint32_t>(((nx >> 2) ^ (nx >> 16)) & kChainBucketMask);
                                        std::fprintf(stderr, "[dbg-k6det] nx=%llx mode=%u ep=%llx same=%d other=%d oth_ep=%llx oth_b=%u widx=%u slot_ep=%llx/%llx pop=%llu popep=%llx\n",
                                            (unsigned long long)nx, (unsigned)mode,
                                            (unsigned long long)active_chain_ep, n_same, n_other,
                                            (unsigned long long)oth_ep, oth_b, wi,
                                            (unsigned long long)(hw_chain ? hw_chain->slots[wi*2].key_epoch : 0),
                                            (unsigned long long)(hw_chain ? hw_chain->slots[wi*2+1].key_epoch : 0),
                                            0ULL, 0ULL);
                                    }
                                    if (k6_total % 20000ULL == 0ULL) {
                                        std::vector<std::pair<uint64_t,uint64_t>> kv(k6_pcs.begin(), k6_pcs.end());
                                        std::sort(kv.begin(), kv.end(), [](const auto&a,const auto&b){return a.second>b.second;});
                                        std::fprintf(stderr, "[dbg-k6 vcpu=%u] total=%llu same=%llu other=%llu absent=%llu uniq=%zu page=%llu cep=%llu tlbep=%llu ic=%llu force=%llu zero=%llu top:\n",
                                            vc.hwmmu_vcpu->slot_id(), (unsigned long long)k6_total,
                                            (unsigned long long)k6_same, (unsigned long long)k6_other,
                                            (unsigned long long)k6_abs, kv.size(),
                                            (unsigned long long)impl_->chain_bump_page,
                                            (unsigned long long)impl_->chain_bump_cep,
                                            (unsigned long long)impl_->chain_bump_tlbep,
                                            (unsigned long long)impl_->chain_bump_ic,
                                            (unsigned long long)impl_->chain_bump_force,
                                            (unsigned long long)impl_->chain_bump_zero);
                                        for (size_t i = 0; i < kv.size() && i < 8; ++i)
                                            std::fprintf(stderr, " %llx:%llu", (unsigned long long)kv[i].first, (unsigned long long)kv[i].second);
                                        std::fprintf(stderr, "\n");
                                    }
                                }
                                if ((ck & 15) == 5) {
                                    static thread_local unsigned dbg_u5_n = 0;
                                    if (dbg_u5_n++ < 16u) {
                                        uint64_t tpa = 0;
                                        uint32_t tfsc = 0, w = 0;
                                        if (impl_->p2->mmu_translate_fetch(nx, &tpa, &tfsc))
                                            (void)impl_->p2->read_phys_u32(tpa, &w);
                                        std::fprintf(stderr,
                                                     "[dbg-u5] nx=%016llx ck=%d curmode=%u cw=%08x ep=%llx\n",
                                                     (unsigned long long)nx, ck, (unsigned)mode, w,
                                                     (unsigned long long)active_chain_ep);
                                    }
                                }
                            }
                        }
                    }
                    if (tls_calls == 100000ULL || tls_calls == 200000ULL ||
                        tls_calls == 400000ULL || tls_calls == 800000ULL ||
                        tls_calls == 1500000ULL) {
                        {
                            const uint64_t rb = (tls_xnext >> 28) & 15u;
                            tls_cm_range_va[rb] = tls_cm_vas_probe.size();
                            std::fprintf(stderr,
                                "[cm-pairs vcpu=%u] calls=%llu va_pages=%zu va_ep_pairs=%zu va_pa_pairs=%zu ratio_ep=%.2f ratio_pa=%.2f range_ev=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu\n",
                                vc.hwmmu_vcpu->slot_id(), (unsigned long long)tls_calls,
                                tls_cm_vas_probe.size(), tls_cm_pairs_probe.size(),
                                tls_cm_vapas_probe.size(),
                                tls_cm_vas_probe.empty() ? 0.0 : (double)tls_cm_pairs_probe.size() / (double)tls_cm_vas_probe.size(),
                                tls_cm_vas_probe.empty() ? 0.0 : (double)tls_cm_vapas_probe.size() / (double)tls_cm_vas_probe.size(),
                                (unsigned long long)tls_cm_range_ev[0], (unsigned long long)tls_cm_range_ev[1],
                                (unsigned long long)tls_cm_range_ev[2], (unsigned long long)tls_cm_range_ev[3],
                                (unsigned long long)tls_cm_range_ev[4], (unsigned long long)tls_cm_range_ev[5],
                                (unsigned long long)tls_cm_range_ev[6], (unsigned long long)tls_cm_range_ev[7]);
                        }
                        std::vector<std::pair<uint64_t, std::string>> rv;
                        for (const auto &kv : tls_rejexit_hist)
                            rv.emplace_back(kv.second, kv.first);
                        std::sort(rv.begin(), rv.end(),
                                  [](const auto &a, const auto &b) { return a.first > b.first; });
                        std::fprintf(stderr,
                                     "=== hwmmu-exit-reason hist vcpu=%u at calls=%llu (unique=%zu) ===\n",
                                     vc.hwmmu_vcpu->slot_id(),
                                     (unsigned long long)tls_calls, rv.size());
                        for (size_t i = 0; i < rv.size() && i < 30u; ++i)
                            std::fprintf(stderr, "  %7llu  %s\n",
                                         (unsigned long long)rv[i].first, rv[i].second.c_str());
                        std::vector<std::pair<uint64_t, std::string>> rvc;
                        for (const auto &kv : tls_rejexit_cm_hist)
                            rvc.emplace_back(kv.second, kv.first);
                        std::sort(rvc.begin(), rvc.end(),
                                  [](const auto &a, const auto &b) { return a.first > b.first; });
                        std::fprintf(stderr,
                                     "--- CM chain-miss hist vcpu=%u (unique=%zu) ---\n",
                                     vc.hwmmu_vcpu->slot_id(), rvc.size());
                        for (size_t i = 0; i < rvc.size() && i < 25u; ++i)
                            std::fprintf(stderr, "  %7llu  %s\n",
                                         (unsigned long long)rvc[i].first, rvc[i].second.c_str());
                        std::vector<std::pair<uint64_t, uint32_t>> dwv;
                        for (const auto &kv : tls_direct_word_hist)
                            dwv.emplace_back(kv.second, kv.first);
                        std::sort(dwv.begin(), dwv.end(),
                                  [](const auto &a, const auto &b) { return a.first > b.first; });
                        std::fprintf(stderr, "--- NORMAL-exit last-word hist vcpu=%u (unique=%zu) ---\n",
                                     vc.hwmmu_vcpu->slot_id(), dwv.size());
                        for (size_t i = 0; i < dwv.size() && i < 15u; ++i)
                            std::fprintf(stderr, "  %7llu  word=0x%08x\n",
                                         (unsigned long long)dwv[i].first, dwv[i].second);
                        std::vector<std::pair<uint64_t, uint32_t>> cwv;
                        for (const auto &kv : tls_cold_word_hist)
                            cwv.emplace_back(kv.second, kv.first);
                        std::sort(cwv.begin(), cwv.end(),
                                  [](const auto &a, const auto &b) { return a.first > b.first; });
                        std::fprintf(stderr, "--- COLD-abort word hist vcpu=%u (unique=%zu) ---\n",
                                     vc.hwmmu_vcpu->slot_id(), cwv.size());
                        for (size_t i = 0; i < cwv.size() && i < 20u; ++i)
                            std::fprintf(stderr, "  %7llu  word=0x%08x\n",
                                         (unsigned long long)cwv[i].first, cwv[i].second);
                        {
                            std::vector<std::pair<uint64_t, uint64_t>> cvv;
                            for (const auto &kv : tls_cold_va_hist)
                                cvv.emplace_back(kv.second, kv.first);
                            std::sort(cvv.begin(), cvv.end(),
                                      [](const auto &a, const auto &b) { return a.first > b.first; });
                            std::fprintf(stderr, "--- COLD-abort fault pages (kind,va>>16) vcpu=%u (unique=%zu) ---\n",
                                         vc.hwmmu_vcpu->slot_id(), cvv.size());
                            for (size_t i = 0; i < cvv.size() && i < 24u; ++i) {
                                const uint64_t fk = cvv[i].second >> 60;
                                const uint64_t pg = (cvv[i].second & 0x0fffffffffffffffULL) << 16;
                                uint64_t p_pa = 0; uint32_t p_fsc = 0;
                                const bool pok = (fk >= 1u && fk <= 6u) ? impl_->p2->mmu_translate_fetch(pg, &p_pa, &p_fsc) : false;
                                std::fprintf(stderr, "  %7llu  kind=%llu page=0x%llx pa=%s%llx\n",
                                             (unsigned long long)cvv[i].first, (unsigned long long)fk,
                                             (unsigned long long)pg, pok ? "0x" : "?",
                                             (unsigned long long)(pok ? p_pa : 0ULL));
                            }
                            std::vector<std::pair<uint64_t, uint64_t>> k15v;
                            uint64_t k15_sum = 0;
                            for (const auto &kv : tls_k15_hist) {
                                k15v.emplace_back(kv.second, kv.first);
                                k15_sum += kv.second;
                            }
                            std::sort(k15v.begin(), k15v.end(),
                                      [](const auto &a, const auto &b) { return a.first > b.first; });
                            std::fprintf(stderr, "--- CM unknown-k15 targets vcpu=%u (events=%llu unique=%zu) ---\n",
                                         vc.hwmmu_vcpu->slot_id(), (unsigned long long)k15_sum, k15v.size());
                            for (size_t i = 0; i < k15v.size() && i < 15u; ++i)
                                std::fprintf(stderr, "  %7llu  pc=0x%016llx\n",
                                             (unsigned long long)k15v[i].first,
                                             (unsigned long long)k15v[i].second);
                        }
                        std::fprintf(stderr, "--- NORMAL direct cause [none,bud0,irq,loop,nonchain]=%llu/%llu/%llu/%llu/%llu ---\n",
                                     (unsigned long long)tls_dir_cause[0],
                                     (unsigned long long)tls_dir_cause[1],
                                     (unsigned long long)tls_dir_cause[2],
                                     (unsigned long long)tls_dir_cause[3],
                                     (unsigned long long)tls_dir_cause[4]);
                    }
                    if (tls_calls == 500000ULL && vc.hwmmu_vcpu->slot_id() == 0u) {
                        std::vector<std::pair<uint64_t, uint64_t>> topc(tls_notl1_cm_hist.begin(),
                                                                        tls_notl1_cm_hist.end());
                        std::sort(topc.begin(), topc.end(),
                                  [](const auto &a, const auto &b) { return a.second > b.second; });
                        std::fprintf(stderr, "=== TOP 15 CM notL1 targets (unique=%zu) ===\n", topc.size());
                        for (size_t i = 0; i < topc.size() && i < 15u; ++i) {
                            uint64_t tpa = 0;
                            uint32_t tfsc = 0, word = 0;
                            if (impl_->p2->mmu_translate_fetch(topc[i].first, &tpa, &tfsc))
                                (void)impl_->p2->read_phys_u32(tpa, &word);
                            std::fprintf(stderr, "  #%2zu cnt=%7llu pc=0x%016llx word=0x%08x\n", i,
                                         (unsigned long long)topc[i].second,
                                         (unsigned long long)topc[i].first, word);
                        }
                        std::vector<std::pair<uint64_t, uint64_t>> top(tls_notl1_hist.begin(),
                                                                       tls_notl1_hist.end());
                        std::sort(top.begin(), top.end(),
                                  [](const auto &a, const auto &b) { return a.second > b.second; });
                        size_t used = 0;
                        if (hw_l1 != nullptr) {
                            uint8_t *p8 = reinterpret_cast<uint8_t *>(hw_l1);
                            const size_t n8 = sizeof(HwMmuL1Slot) * static_cast<size_t>(kChainBuckets) * HWMMU_L1_WAYS;
                            for (size_t i = 8; i < n8; i += 32) {
                                uint64_t ep = 0;
                                std::memcpy(&ep, p8 + i, 8);
                                if (ep != 0) used++;
                            }
                        }
                        std::fprintf(stderr, "=== TOP 25 notL1 targets (unique=%zu l1_used=%zu/32768) ===\n",
                                     top.size(), used);
                        size_t uniq_epochs = 0;
                        (void)uniq_epochs;
                        for (size_t i = 0; i < top.size() && i < 25u; ++i) {
                            uint64_t tpa = 0;
                            uint32_t tfsc = 0, word = 0;
                            if (impl_->p2->mmu_translate_fetch(top[i].first, &tpa, &tfsc)) {
                                (void)impl_->p2->read_phys_u32(tpa, &word);
                            }
                            std::fprintf(stderr, "  #%2zu cnt=%7llu pc=0x%016llx word=0x%08x\n", i,
                                         (unsigned long long)top[i].second,
                                         (unsigned long long)top[i].first, word);
                        }
                    }
                    if ((tls_calls % 50000ULL) == 0ULL) {
                        {
                            uint64_t host_ctr = 0;
                            const bool hok = impl_->p2->sysreg_read(0xdf02u, &host_ctr);
                            std::fprintf(stderr,
                                         "[hwmmu-ctr vcpu=%u] last=%llu host=%llu(%d) diff=%lld tsc_base=%llu tsc_per_sec=%llu cntv_hz=%llu dbg=[%llu,%llu,%llu,%llu,%llu]\n",
                                         vc.hwmmu_vcpu->slot_id(),
                                         (unsigned long long)hctrl->cntvct_last_ticks,
                                         (unsigned long long)host_ctr, hok ? 1 : 0,
                                         (long long)(host_ctr - hctrl->cntvct_last_ticks),
                                         (unsigned long long)hctrl->tsc_base,
                                         (unsigned long long)hctrl->tsc_per_sec,
                                         (unsigned long long)hctrl->cntvct_hz,
                                         (unsigned long long)hctrl->stat_fatal_dbg0,
                                         (unsigned long long)hctrl->stat_fatal_dbg1,
                                         (unsigned long long)hctrl->stat_fatal_dbg2,
                                         (unsigned long long)hctrl->stat_fatal_dbg3,
                                         (unsigned long long)hctrl->stat_fatal_dbg4);
                        }
                        static thread_local uint64_t pf_wall = 0, pf_kvm = 0, pf_calls = 0,
                                                     pf_insns = 0, pf_vec = 0, pf_hops = 0, pf_vec_tsc = 0;
                        const uint64_t pf_now = now_ns();
                        const double pf_dt = pf_wall != 0 ? (double)(pf_now - pf_wall) / 1e9 : 0.0;
                        const double pf_vec_cpu =
                            (pf_dt > 0.0 && hctrl->tsc_per_sec != 0)
                                ? (double)(hctrl->stat_vec_tsc - pf_vec_tsc) /
                                      (double)hctrl->tsc_per_sec / pf_dt
                                : 0.0;
                        if (pf_dt > 0.0) {
                            std::fprintf(
                                stderr,
                                "[hwmmu-prof vcpu=%u] dt=%.2fs kvm=%.1f%% entries/s=%.0f "
                                "hops/s=%.0f insns/s=%.2fM vec/s=%.0f vec_cpu=%.1f%%\n",
                                vc.hwmmu_vcpu->slot_id(), pf_dt,
                                100.0 * (double)(tls_kvm_ns - pf_kvm) / 1e9 / pf_dt,
                                (double)(tls_kvm_calls - pf_calls) / pf_dt,
                                (double)(tls_hops - pf_hops) / pf_dt,
                                (double)(tls_kvm_insns - pf_insns) / 1e6 / pf_dt,
                                (double)(hctrl->stat_vec_calls - pf_vec) / pf_dt,
                                100.0 * pf_vec_cpu);
                        }
                        pf_wall = pf_now;
                        pf_kvm = tls_kvm_ns;
                        pf_calls = tls_kvm_calls;
                        pf_insns = tls_kvm_insns;
                        pf_vec = hctrl->stat_vec_calls;
                        pf_hops = tls_hops;
                        pf_vec_tsc = hctrl->stat_vec_tsc;
                        std::fprintf(
                            stderr,
                            "[hwmmu-live vcpu=%u] calls=%llu aborts=%llu (mmio=%llu abt=%llu "
                            "ro=%llu wp=%llu gp=%llu) b0=%llu dir=%llu cm=%llu inL1=%llu notL1=%llu dem=%llu avg_hops=%.2f "
                            "cgen=%llu mode=%u pc=0x%llx next=0x%llx pf=%llu 4k=%llu 2m=%llu pcid=%llu epm=%llu/%llu/%llu cmf=%llu/%llu/%llu inv=%llu rst=%llu absU=%zu/%zu kn=%llu/%llu/%zu aft=%llu/%llu exp=%llu/%llu/%llu rep=%llu\n",
                            vc.hwmmu_vcpu->slot_id(), (unsigned long long)tls_calls,
                            (unsigned long long)tls_aborts,
                            (unsigned long long)tls_abort_kind[HWMMU_FAULT_PF_MMIO],
                            (unsigned long long)tls_abort_kind[HWMMU_FAULT_PF_ABORT],
                            (unsigned long long)tls_abort_kind[HWMMU_FAULT_PF_RO_RAM],
                            (unsigned long long)tls_abort_kind[HWMMU_FAULT_PF_EXCL_WP],
                            (unsigned long long)tls_abort_kind[HWMMU_FAULT_GP_TBI],
                            (unsigned long long)tls_b0, (unsigned long long)tls_direct,
                            (unsigned long long)tls_cmiss, (unsigned long long)tls_in_l1,
                            (unsigned long long)tls_not_l1, (unsigned long long)tls_hw_demotes,
                            static_cast<double>(tls_hops) / 50000.0,
                            (unsigned long long)chain_gen, (unsigned)mode,
                            (unsigned long long)pc,
                            (unsigned long long)hctrl->exit_next_pc,
                            (unsigned long long)hctrl->stat_pf_total,
                            (unsigned long long)hctrl->stat_pf_filled_4k,
                            (unsigned long long)hctrl->stat_pf_filled_2m,
                            (unsigned long long)hctrl->stat_pcid_switches,
                            (unsigned long long)tls_cm_epmis,
                            (unsigned long long)tls_cm_epmatch,
                            (unsigned long long)tls_cm_slabzero,
                            (unsigned long long)tls_cm_found,
                            (unsigned long long)tls_cm_found_zero,
                            (unsigned long long)tls_cm_notfound,
                            (unsigned long long)hctrl->stat_invpcid_ops,
                            (unsigned long long)hctrl->stat_pool_resets,
                            tls_cm_abs_pairs.size(), tls_cm_abs_vas.size(),
                            (unsigned long long)tls_cm_known, (unsigned long long)tls_cm_known_rep,
                            tls_cm_known_pairs.size(),
                            (unsigned long long)tls_cm_after_ek, (unsigned long long)tls_cm_after_nk,
                            (unsigned long long)tls_cm_exp_hit, (unsigned long long)tls_cm_exp_other,
                            (unsigned long long)tls_cm_exp_abs, (unsigned long long)tls_cm_exp_rep);
                        std::fprintf(stderr,
                                     "[hwmmu-irq vcpu=%u] ext=0x%x p2ps=0x%x ctrlps=0x%x seq=%llu mode=%u p2mode=%u\n",
                                     vc.hwmmu_vcpu->slot_id(),
                                     (unsigned)impl_->p2->hwmmu_dbg_ext(),
                                     (unsigned)impl_->p2->pstate(),
                                     (unsigned)hctrl->pstate,
                                     (unsigned long long)impl_->p2->hwmmu_dbg_irq_seq(),
                                     (unsigned)mode, (unsigned)impl_->p2->mmu_mode());
                        {
                            const JitChainState *hcs = hw_chain;
                            std::fprintf(stderr,
                                         "[hwmmu-cmk vcpu=%u] untag=%llu l1miss=%llu slotok=%llu l1ok=%llu l1zero=%llu lastR9=%llx lastRAX=%llx\n",
                                         vc.hwmmu_vcpu->slot_id(),
                                         hcs ? (unsigned long long)hcs->chain_miss_kind[0] : 0ULL,
                                         hcs ? (unsigned long long)hcs->chain_miss_kind[1] : 0ULL,
                                         hcs ? (unsigned long long)hcs->chain_miss_kind[2] : 0ULL,
                                         hcs ? (unsigned long long)hcs->chain_miss_kind[3] : 0ULL,
                                         hcs ? (unsigned long long)hcs->chain_miss_kind[4] : 0ULL,
                                         hcs ? (unsigned long long)hcs->chain_miss_kind[5] : 0ULL,
                                         hcs ? (unsigned long long)hcs->chain_miss_kind[6] : 0ULL);
                        }
                        std::fprintf(stderr,
                                     "[hwmmu-l1cls vcpu=%u] stale=%llu absent=%llu "
                                     "cbump(page=%llu cep=%llu tlbep=%llu mode=%llu space=%llu asidc=%llu basec=%llu genc=%llu othc=%llu ic=%llu force=%llu zero=%llu top=%llu flush=%llu tp=%llu)\n",
                                     vc.hwmmu_vcpu->slot_id(),
                                     (unsigned long long)tls_l1_stale,
                                     (unsigned long long)tls_l1_absent,
                                     (unsigned long long)impl_->chain_bump_page,
                                     (unsigned long long)impl_->chain_bump_cep,
                                     (unsigned long long)impl_->chain_bump_tlbep,
                                     (unsigned long long)impl_->chain_bump_mode,
                                     (unsigned long long)impl_->chain_bump_space,
                                     (unsigned long long)impl_->chain_space_asid,
                                     (unsigned long long)impl_->chain_space_base,
                                     (unsigned long long)impl_->chain_space_gen,
                                     (unsigned long long)impl_->chain_space_other,
                                     (unsigned long long)impl_->chain_bump_ic,
                                     (unsigned long long)impl_->chain_bump_force,
                                     (unsigned long long)impl_->chain_bump_zero,
                                     (unsigned long long)impl_->chain_bump_top,
                                     (unsigned long long)impl_->cache_stats.chain_flushes,
                                     (unsigned long long)impl_->cache_stats.tier_promotions);
                        std::fprintf(stderr,
                                     "[hwmmu-l1dbg vcpu=%u] ins=%llu evict=%llu nonkv=%llu pg_inv=%llu pg_clr=%llu rg_inv=%llu rg_clr=%llu ic_chg=%llu ic_clr=%llu dirtyev=%llu icops=%llu tlbiops=%llu ovf=%llu ovfmax=%llu\n",
                                     vc.hwmmu_vcpu->slot_id(),
                                     (unsigned long long)tls_hw_ins,
                                     (unsigned long long)tls_hw_evict,
                                     (unsigned long long)tls_hw_nonkvm_clr,
                                     (unsigned long long)tls_hw_pg_inv,
                                     (unsigned long long)tls_hw_pg_l1clr,
                                     (unsigned long long)tls_hw_rg_inv,
                                     (unsigned long long)tls_hw_rg_l1clr,
                                     (unsigned long long)tls_hw_ic_chg,
                                     (unsigned long long)tls_hw_ic_l1clr,
                                     (unsigned long long)tls_hw_dirty_ev,
                                    (unsigned long long)tls_hw_ic_ops,
                                    (unsigned long long)tls_hw_tlbi_ops,
                                     (unsigned long long)tls_hw_tlbi_ovf,
                                     (unsigned long long)tls_hw_tlbi_ovf_max);
                        std::fprintf(stderr,
                                     "[hwmmu-exits vcpu=%u] normal=%llu/%llu/%llu/%llu "
                                     "cold=%llu/%llu/%llu/%llu other=%llu\n",
                                     vc.hwmmu_vcpu->slot_id(),
                                     (unsigned long long)hctrl->stat_exit_normal_mode[0],
                                     (unsigned long long)hctrl->stat_exit_normal_mode[1],
                                     (unsigned long long)hctrl->stat_exit_normal_mode[2],
                                     (unsigned long long)hctrl->stat_exit_normal_mode[3],
                                     (unsigned long long)hctrl->stat_exit_cold_mode[0],
                                     (unsigned long long)hctrl->stat_exit_cold_mode[1],
                                     (unsigned long long)hctrl->stat_exit_cold_mode[2],
                                     (unsigned long long)hctrl->stat_exit_cold_mode[3],
                                     (unsigned long long)hctrl->stat_exit_other);
                        std::fprintf(
                            stderr,
                            "[hwmmu-prof2 vcpu=%u] kvm_ms=%llu entries=%llu kvm_insns=%llu "
                            "vec=%llu\n",
                            vc.hwmmu_vcpu->slot_id(),
                            (unsigned long long)(tls_kvm_ns / 1000000ULL),
                            (unsigned long long)tls_kvm_calls,
                            (unsigned long long)tls_kvm_insns,
                            (unsigned long long)hctrl->stat_vec_calls);
                        tls_epoch_seen[mode & 3u].insert(active_chain_ep);
                        std::fprintf(stderr,
                                     "[hwmmu-xcls vcpu=%u] b0=%llu b1=%llu b2=%llu b3=%llu "
                                     "b4=%llu b5=%llu miss0=%llu miss5=%llu rec=%llu dem=%llu oth=%llu epochs=%zu/%zu/%zu/%zu\n",
                                     vc.hwmmu_vcpu->slot_id(),
                                     (unsigned long long)tls_xcls_b[0],
                                     (unsigned long long)tls_xcls_b[1],
                                     (unsigned long long)tls_xcls_b[2],
                                     (unsigned long long)tls_xcls_b[3],
                                     (unsigned long long)tls_xcls_b[4],
                                     (unsigned long long)tls_xcls_b[5],
                                     (unsigned long long)tls_xcls_m[0],
                                     (unsigned long long)tls_xcls_m[5],
                                     (unsigned long long)tls_x_b0rec,
                                     (unsigned long long)tls_x_b0dem,
                                     (unsigned long long)tls_x_b0other,
                                     tls_epoch_seen[0].size(), tls_epoch_seen[1].size(),
                                     tls_epoch_seen[2].size(), tls_epoch_seen[3].size());
                        {
                            uint64_t fc[32];
                            unsigned order[32];
                            for (unsigned i = 0; i < 32; ++i) {
                                fc[i] = hctrl->stat_vec_family[i];
                                order[i] = i;
                            }
                            for (unsigned i = 0; i < 8; ++i) {
                                unsigned best = i;
                                for (unsigned j = i + 1; j < 32; ++j)
                                    if (fc[order[j]] > fc[order[best]]) best = j;
                                unsigned t = order[i];
                                order[i] = order[best];
                                order[best] = t;
                            }
                            std::fprintf(stderr, "[hwmmu-vecfam vcpu=%u]",
                                         vc.hwmmu_vcpu->slot_id());
                            for (unsigned i = 0; i < 8 && fc[order[i]] != 0; ++i)
                                std::fprintf(stderr, " f%u=%llu", order[i],
                                             (unsigned long long)fc[order[i]]);
                            std::fprintf(stderr, "\n");
                        }
                        tls_hops = 0;
                    }
                }
                if (hw_exit == HWMMU_EXIT_COLD_ABORT) {
                    impl_->stats.blocks_executed += 1ULL + hops_done;
                    impl_->cache_stats.chained_hops += hops_done;
                    impl_->stats.instructions_executed += cinsns_done;
                    {
                        /* Hot COLD_ABORT site (MMIO polling loop, GIC wrapper, ...):
                         * demote the faulting PC to a host backend block so loops run
                         * without a KVM round trip per access. */
                        const uint64_t fault_pc = hctrl->exit_next_pc;
                        const uint32_t dbi = static_cast<uint32_t>(
                            ((fault_pc >> 2) ^ (fault_pc >> 14)) & 16383u);
                        if (tls_cold_fp_pc[dbi] != fault_pc) {
                            tls_cold_fp_pc[dbi] = fault_pc;
                            tls_cold_fp_cnt[dbi] = 0;
                        }
                        if (tls_cold_fp_cnt[dbi] < 60000u) ++tls_cold_fp_cnt[dbi];
                        static const uint32_t demote_cold_thr = []() -> uint32_t {
                            const char *v = std::getenv("XLT_HWMMU_DEMOTE_COLD");
                            if (v == nullptr || v[0] == '\0' || v[0] == '0') return 0u;
                            return static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
                        }();
                        const uint16_t thr = static_cast<uint16_t>(
                            (hctrl->fault_kind == HWMMU_FAULT_PF_MMIO)
                                ? demote_cold_thr
                                : (demote_cold_thr ? demote_cold_thr + 1u : 0u));
                        if (demote_cold_thr != 0u && tls_cold_fp_cnt[dbi] >= thr &&
                            (fault_pc & 3ULL) == 0 && tls_demoted_pcs.size() < 16384u) {
                            /* Demote the whole KVM block that contains fault_pc: the
                             * block is entered at its start PC and re-executes the
                             * faulting instruction every iteration, so demoting only
                             * the interior PC would never take effect. */
                            uint64_t blk_pc = fault_pc;
                            auto vit = l2_by_va_page.find(fault_pc & ~0xfffULL);
                            if (vit != l2_by_va_page.end()) {
                                uint64_t best = 0;
                                bool have = false;
                                for (const BlockKey &k : vit->second) {
                                    if (k.va <= fault_pc && k.va >= (fault_pc & ~0xfffULL) &&
                                        k.cpu == cur_cpu && k.mmu_mode == mode &&
                                        (!have || k.va > best)) {
                                        best = k.va;
                                        have = true;
                                    }
                                }
                                if (have) blk_pc = best;
                            }
                            tls_demoted_pcs.insert(blk_pc);
                            if (hw_chain != nullptr && hw_l1 != nullptr) {
                                const uint32_t cidx = static_cast<uint32_t>(
                                    ((blk_pc >> 2) ^ (blk_pc >> 16)) & kChainBucketMask);
                                for (unsigned w = 0; w < 2; ++w) {
                                    JitChainEntry &ce = hw_chain->slots[cidx * 2 + w];
                                    if (ce.key_va == blk_pc)
                                        __atomic_store_n(&ce.key_epoch, 0ULL,
                                                         __ATOMIC_RELEASE);
                                }
                                HwMmuL1Slot *l1s = &hw_l1[cidx * HWMMU_L1_WAYS];
                                for (unsigned w = 0; w < HWMMU_L1_WAYS; ++w) {
                                    if (l1s[w].key_va == blk_pc)
                                        __atomic_store_n(&l1s[w].key_epoch, 0ULL,
                                                         __ATOMIC_RELEASE);
                                }
                                if (hw_shared != nullptr) {
                                    const uint32_t sh_cidx = static_cast<uint32_t>(
                                        ((blk_pc >> 2) ^ (blk_pc >> 16)) &
                                        HWMMU_SHARED_SET_MASK);
                                    HwMmuSharedSlot *ss =
                                        &hw_shared[sh_cidx * HWMMU_SHARED_WAYS];
                                    for (unsigned w = 0; w < HWMMU_SHARED_WAYS; ++w) {
                                        if (ss[w].key_va == blk_pc)
                                            __atomic_store_n(&ss[w].key_epoch, 0ULL,
                                                             __ATOMIC_RELEASE);
                                    }
                                }
                            }
                            tls_cold_fp_cnt[dbi] = 0;
                        }
                    }
                    regs->pc = hctrl->exit_next_pc;
                    if (impl_->p2->step_one(error) != 0) {
                        close_stats();
                        return -1;
                    }
                    if (hctrl->fault_kind == HWMMU_FAULT_PF_EXCL_WP) {
                        if (__atomic_load_n(&xlt_excl_active, __ATOMIC_ACQUIRE) == 0u)
                            vc.hwmmu_vcpu->vm()->clear_excl_wp_pages();
                        vc.hwmmu_vcpu->queue_tlbi_va(hctrl->fault_va, 12u, 0, true);
                    }
                    impl_->stats.instructions_executed++;
                    impl_->cache_stats.p2_steps++;
                    impl_->dispatch_count++;
                    if (regs->halted != 0)
                        break;
                    pc = regs->pc;
                    patch_edge = nullptr;
                    continue;
                }
                if (hw_exit != HWMMU_EXIT_NORMAL && hw_exit != HWMMU_EXIT_CHAIN_MISS) {
                    std::fprintf(stderr,
                                 "xlt-hwmmu FATAL vcpu=%u exit=%llu kind=%u vec=%llu rip=0x%llx "
                                 "cr2=0x%llx err=0x%llx guest_pc=0x%llx dbg=%llx,%llx,%llx,%llx,%llx\n",
                                 vc.hwmmu_vcpu->slot_id(), (unsigned long long)hw_exit,
                                 hctrl->fault_kind, (unsigned long long)hctrl->stat_last_vec,
                                 (unsigned long long)hctrl->stat_last_rip,
                                 (unsigned long long)hctrl->stat_last_cr2,
                                 (unsigned long long)hctrl->stat_last_err,
                                 (unsigned long long)pc,
                                 (unsigned long long)hctrl->stat_fatal_dbg0,
                                 (unsigned long long)hctrl->stat_fatal_dbg1,
                                 (unsigned long long)hctrl->stat_fatal_dbg2,
                                 (unsigned long long)hctrl->stat_fatal_dbg3,
                                 (unsigned long long)hctrl->stat_fatal_dbg4);
                    if (error != nullptr && error->empty())
                        *error = "xlt-hwmmu fatal KVM Ring-0/Ring-3 trap";
                    {
                        uint64_t dipc = 0, dioff = 0, dboff = 0, dbpc = 0;
                        if (direct_jit_hwmmu_debug_lookup(hctrl->stat_last_rip, &dipc, &dioff,
                                                          &dboff, &dbpc)) {
                            std::fprintf(stderr,
                                         "xlt-hwmmu DBG insn_pc=0x%llx off=0x%llx block_off=0x%llx "
                                         "block_pc=0x%llx rel=0x%llx\n",
                                         (unsigned long long)dipc, (unsigned long long)dioff,
                                         (unsigned long long)dboff, (unsigned long long)dbpc,
                                         (unsigned long long)(hctrl->stat_last_rip -
                                                              HWMMU_JIT_VA_BASE));
                            void *ab = nullptr;
                            size_t asz = 0;
                            if (direct_jit_primary_arena(&ab, &asz) && ab != nullptr) {
                                const uint64_t rel = hctrl->stat_last_rip - HWMMU_JIT_VA_BASE;
                                const uint8_t *p = static_cast<const uint8_t *>(ab) + rel;
                                std::fprintf(stderr, "xlt-hwmmu DBG bytes:");
                                for (int bi = -16; bi < 16; ++bi)
                                    std::fprintf(stderr, " %02x", static_cast<unsigned>(p[bi]));
                                std::fprintf(stderr, "\n");
                            }
                        } else {
                            std::fprintf(stderr, "xlt-hwmmu DBG no-mark for rip=0x%llx\n",
                                         (unsigned long long)hctrl->stat_last_rip);
                        }
                    }
                    close_stats();
                    return -1;
                }
                next = hctrl->exit_next_pc;
            } else {
                next = (pic_fn != nullptr && mmu_now && mode >= 1u && mode <= 3u)
                           ? ((fast_fn != nullptr && fast_enter_tbl[mode] != nullptr)
                                  ? fast_enter_tbl[mode](
                                        regs, &impl_->soft_tlb->tables[mode - 1u][0], fast_fn)
                                  : reinterpret_cast<DirectPicFn>(pic_fn)(
                                        regs, &impl_->soft_tlb->tables[mode - 1u][0]))
                           : fn(regs, regs->sp, regs->x[0], regs->x[1], regs->x[2], regs->x[3]);
                const uint64_t b_after = impl_->chain_state->budget;
                hops_done = (b_init > b_after) ? (b_init - b_after) : 0ULL;
                impl_->chain_state->chained_hops += hops_done;
                returned_patch_edge = impl_->chain_state->pending_patch_edge;
                impl_->chain_state->pending_patch_edge = nullptr;
                cinsns_done = impl_->chain_state->chained_insns - cinsns_before;
            }
            if (__builtin_expect(!use_fast_hooks, 0))
                watch_block(pc, watch_before, true);
            const uint64_t prof_t_post = disp_prof ? now_ns() : 0;
            if (disp_prof)
                prof_call += prof_t_post - prof_t_call;
            impl_->lost_pc.note(pc, next);
            if (g_hvc_failed) {
                g_hvc_failed = false;
                if (error != nullptr) {
                    *error = g_hvc_error;
                }
                return -1;
            }
            impl_->stats.blocks_executed += 1ULL + hops_done;
            impl_->cache_stats.chained_hops += hops_done;
            if (sampling_enabled)
                sampling_jit(pc, insns + cinsns_done);
            const JitExitReason reason =
                __builtin_expect(use_fast_hooks, 1) ? *fh.exit_reason : impl_->p2->exit_reason();
            if (reason == JitExitReason::kSyncFault) {
                impl_->stats.instructions_executed += cinsns_done;
                impl_->p2->commit_pending_fault();
                impl_->cache_stats.sync_faults++;
                impl_->dispatch_count++;
                pc = regs->pc;
                patch_edge = nullptr;
                continue;
            }
            if (reason == JitExitReason::kStepInP2) {
                impl_->stats.instructions_executed += cinsns_done;
                impl_->p2->clear_exit_reason();
                regs->pc = next;
                if (impl_->p2->step_one(error) != 0) {
                    return -1;
                }
                impl_->stats.instructions_executed++;
                impl_->cache_stats.p2_steps++;
                impl_->dispatch_count++;
                if (regs->halted != 0) {
                    break;
                }
                pc = regs->pc;
                patch_edge = nullptr;
                continue;
            }
            impl_->stats.instructions_executed += insns + cinsns_done;
            if (max_instructions != 0 && impl_->stats.instructions_executed > max_instructions) {
                if (error != nullptr) {
                    *error = "instruction limit exceeded at " + hex_value(pc);
                }
                return -1;
            }
            if (regs->halted != 0) {
                break;
            }
            if (next == 0) {
                /* The engine lost the guest thread. Preserve the state on stderr,
                 * stop the guest cleanly and count it; do not hand back a bare -1. */
                impl_->report_lost_pc("lost_successor", pc, next, regs);
                regs->pc = pc;
                regs->halted = 1;
                regs->exit_code = kDiagHaltExitCode;
                if (halt_diag())
                    std::fprintf(stderr, "xlt: HALT-SET-2 pc=%016llx exit=%d\n",
                                 (unsigned long long)regs->pc, (int)regs->exit_code);
                diag_halted = true;
                break;
            }
            if (br_trace && next < 0x10000ULL) {
                dump_gprs("BRTRACE", next, pc, regs);
            }
            impl_->dispatch_count++;
            pc = next;
            regs->pc = pc;
            patch_edge = returned_patch_edge;
            (void)trace;
            if (disp_prof) {
                const uint64_t t = now_ns();
                prof_post += t - prof_t_post;
                prof_loop_ts = t;
            }
        }
        if (disp_prof) {
            std::fprintf(stderr,
                         "XLTPROF dispatches=%llu pre_ms=%.2f call_ms=%.2f post_ms=%.2f "
                         "promotes=%llu hops=%llu l1hits=%llu misses=%llu tier0=%llu p2steps=%llu\n",
                         (unsigned long long)impl_->dispatch_count, prof_pre / 1e6, prof_call / 1e6,
                         prof_post / 1e6,
                         (unsigned long long)impl_->cache_stats.tier_promotions,
                         (unsigned long long)impl_->cache_stats.chained_hops,
                         (unsigned long long)impl_->cache_stats.l1_hits,
                         (unsigned long long)impl_->cache_stats.misses,
                         (unsigned long long)impl_->cache_stats.tier0_blocks,
                         (unsigned long long)impl_->cache_stats.p2_steps);
        }

        /* A CPU_OFF executed inside a block halts the vCPU; report the slice reason the
         * caller keys on, not a plain halt. */
        if (regs->halted != 0 && slice_reason != nullptr && impl_->p2->take_off_request()) {
            *slice_reason = kSliceOff;
        }
        reclaim_stale_epochs(impl_->p2->code_epoch());
        impl_->cache_stats.modules_reclaimed = impl_->jit->reclaimed_modules();
        impl_->cache_stats.live_modules = impl_->jit->live_modules();
        /* The Inline SoftTLB state is created with the first vCPU; a slice that runs before
         * any vCPU was added (or an engine driven through the C ABI only) must not fault
         * while reporting statistics. */
        if (impl_->soft_tlb != nullptr) {
            impl_->cache_stats.softtlb_hits = impl_->soft_tlb->tlb_hits;
            impl_->cache_stats.softtlb_misses = impl_->soft_tlb->tlb_misses;
            impl_->cache_stats.softtlb_fills = impl_->soft_tlb->tlb_fills;
            impl_->cache_stats.softtlb_flushes = impl_->soft_tlb->tlb_flushes;
        }
        impl_->cache_stats.ptw_walks = impl_->p2->ptw_walks();
        impl_->jit->flush_disk_cache();
        impl_->cache_stats.disk_cache_hits = impl_->jit->disk_cache_hits();
        impl_->cache_stats.disk_cache_writes = impl_->jit->disk_cache_writes();
        impl_->cache_stats.chain_misses = impl_->chain_state->chain_misses;
        const uint64_t end_ns = now_ns();
        impl_->wall_ns_value = end_ns - begin;
        /* Sliced vCPU runs end thousands of times per boot; only the top-level run (no slice
         * reason) and the atexit hook print a final line. */
        if ((cache_stats_en || stats_interval_ns != 0 || diag_halted) && slice_reason == nullptr) {
            emit_cache_stats_line(pc, end_ns, true);
        }
        close_stats();
        if (stats != nullptr) {
            *stats = impl_->stats;
        }
        return 0;
    }

    bool prev_mmu = impl_->p2->mmu_on();
    bool legacy_diag_halted = false;
    while (regs->halted == 0) {
        /* XLT_DUMP_AT_PC: check at the dispatch (pre-block), so the dump shows the block's
         * entry state; the block split (dump_split_pc) makes a mid-block pc a boundary. */
        impl_->p2->note_dump_pc(pc);
        if (slice_reason != nullptr && impl_->p2->take_off_request()) {
            *slice_reason = kSliceOff;
            break;
        }
        if (slice_reason != nullptr && impl_->stats.instructions_executed >= impl_->slice_end) {
            *slice_reason = kSliceBudget;
            break;
        }
        if (impl_->vcpus[vcpu_index]->kick_pending.exchange(0, std::memory_order_relaxed) != 0) {
            pc = regs->pc;
            continue;
        }
        if (has_stop_before && pc == stop_before_pc) {
            dump_gprs("STOP-BEFORE", pc, impl_->last_pc, regs);
            regs->pc = pc;
            regs->halted = 1;
            regs->exit_code = kDiagHaltExitCode;
            legacy_diag_halted = true;
            break;
        }
        if (halt_requested() || (has_stop_pc && pc == stop_pc)) {
            if (has_stop_pc && pc == stop_pc)
                impl_->report_lost_pc("stop_pc", pc, 0, regs);
            regs->pc = pc;
            regs->halted = 1;
            regs->exit_code = kDiagHaltExitCode;
            if (halt_diag())
                std::fprintf(stderr, "xlt: HALT-SET-L1 pc=%016llx exit=%d\n",
                             (unsigned long long)regs->pc, (int)regs->exit_code);
            legacy_diag_halted = true;
            break;
        }
        if (!after_hit && after_pc != std::numeric_limits<uint64_t>::max() && pc == after_pc) {
            impl_->p2->activate();
            after_hit = true;
        }
        if (impl_->p2->enabled()) {
            uint64_t executed = 0;
            if (impl_->p2->run(max_instructions, &executed, error) != 0) {
                close_stats();
                return -1;
            }
            impl_->stats.instructions_executed += executed;
            if (regs->halted != 0) {
                if (regs->exit_code == kDiagHaltExitCode)
                    legacy_diag_halted = true;
                break;
            }
            pc = regs->pc;
            continue;
        }
        if (!executable_pc(pc, &impl_->host)) {
            if (error != nullptr) {
                *error = "bad PC " + hex_value(pc);
            }
            return -1;
        }
        const bool mmu_now = impl_->p2->mmu_on();
        prev_mmu = mmu_now;
        DCacheEntry &slot = dc[(pc ^ (pc >> 12)) & 0x1fffu];
        if (slot.pc != pc || slot.fn == nullptr || slot.mmu != mmu_now ||
            slot.gen != cur_dc_gen) {
            uint64_t insns = 0;
            const uint64_t t0 = now_ns();
            const BlockFn fn = get(pc, &insns, error);
            const uint64_t t1 = now_ns();
            impl_->translate_ns_value += impl_->jit->timing().translate_ns;
            impl_->opt_jit_ns_value += impl_->jit->timing().opt_jit_ns;
            if (fn == nullptr) {
                if (error != nullptr && error->empty()) {
                    *error = "cannot translate pc " + hex_value(pc);
                }
                return -1;
            }
            if (insns == 0) {
                if (error != nullptr) {
                    *error = "empty region at " + hex_value(pc);
                }
                return -1;
            }
            if (sampling_enabled)
                sampling_jit(pc, insns);
            slot.pc = pc;
            slot.fn = fn;
            slot.mmu = mmu_now;
            slot.insns = insns;
            slot.gen = cur_dc_gen;
            impl_->stats.blocks_translated++;
            impl_->stats.instructions_translated += insns;
            if (trace) {
                (void)t0;
                (void)t1;
            }
        }

        const BlockFn fn = slot.fn;
        const uint64_t insns = slot.insns;
        impl_->p2->note_block_pc(pc);
        crash_diag_note_block(pc);
        impl_->p2->clear_exit_reason();
        if (impl_->p2->insn_trace_window(pc) || impl_->p2->regs_trace_window(pc)) {
            uint64_t step_cap = 64ULL;
            if (max_instructions != 0) {
                const uint64_t rem = max_instructions > impl_->stats.instructions_executed
                                         ? (max_instructions - impl_->stats.instructions_executed)
                                         : 0ULL;
                if (rem == 0) {
                    if (error != nullptr) {
                        *error = "instruction limit exceeded at " + hex_value(pc);
                    }
                    return -1;
                }
                step_cap = std::min<uint64_t>(step_cap, rem);
            }
            regs->pc = pc;
            uint64_t stepped = 0;
            if (impl_->p2->step_block(step_cap, &stepped, error) != 0) {
                return -1;
            }
            impl_->stats.instructions_executed += stepped;
            impl_->stats.blocks_executed++;
            continue;
        }
        const uint64_t next = fn(regs, regs->sp, regs->x[0], regs->x[1], regs->x[2], regs->x[3]);
        if (g_hvc_failed) {
            /* The block called xlt_hvc() and the engine could not implement the hypercall. */
            g_hvc_failed = false;
            if (error != nullptr) {
                *error = g_hvc_error;
            }
            return -1;
        }
        if (pa_log_hits < pa_log_limit && pa_log_match(pc)) {
            pa_log_hits++;
            pa_logged = true;
            impl_->p2->log_translation(pc);
        }
        impl_->p2->note_dispatch(pc, next);
        impl_->lost_pc.note(pc, next);
        if (impl_->p2->exit_reason() == JitExitReason::kSyncFault) {
            impl_->p2->commit_pending_fault();
            impl_->cache_stats.sync_faults++;
            impl_->dispatch_count++;
            pc = regs->pc;
            continue;
        }
        impl_->stats.blocks_executed++;
        impl_->stats.instructions_executed += insns;
        if (max_instructions != 0 && impl_->stats.instructions_executed > max_instructions) {
            if (error != nullptr) {
                *error = "instruction limit exceeded at " + hex_value(pc);
            }
            return -1;
        }
        if (regs->halted != 0) {
            break;
        }
        if (next == 0) {
            impl_->report_lost_pc("lost_successor", pc, next, regs);
            regs->pc = pc;
            regs->halted = 1;
            regs->exit_code = kDiagHaltExitCode;
            if (halt_diag())
                std::fprintf(stderr, "xlt: HALT-SET-L2 pc=%016llx exit=%d\n",
                             (unsigned long long)regs->pc, (int)regs->exit_code);
            legacy_diag_halted = true;
            break;
        }
        if (br_trace && next < 0x10000ULL) {
            dump_gprs("BRTRACE", next, pc, regs);
        }
        impl_->dispatch_count++;
        pc = next;
        regs->pc = pc;
    }

    if (regs->halted != 0 && slice_reason != nullptr && impl_->p2->take_off_request()) {
        *slice_reason = kSliceOff;
    }
    impl_->cache_stats.ptw_walks = impl_->p2->ptw_walks();
    const uint64_t end_ns = now_ns();
    impl_->wall_ns_value = end_ns - begin;
    if ((cache_stats_en || stats_interval_ns != 0 || legacy_diag_halted) &&
        slice_reason == nullptr) {
        emit_cache_stats_line(pc, end_ns, true);
    }
    close_stats();
    if (stats != nullptr) {
        *stats = impl_->stats;
    }
    return 0;
}

int LibXlt::run(CpuRegs *regs, uint64_t max_instructions, bool trace, Stats *stats,
                std::string *error)
{
    return run_impl(0, regs, max_instructions, trace, stats, error, nullptr);
}

int LibXlt::add_vcpu(CpuRegs *regs)
{
    if (regs == nullptr) {
        return -1;
    }
    auto vc = std::make_unique<Impl::Vcpu>();
    vc->regs = regs;
    /* M1.5c: the first registered vCPU is the boot CPU and starts powered on. */
    vc->on = impl_->vcpus.empty();
    impl_->vcpus.push_back(std::move(vc));
    return static_cast<int>(impl_->vcpus.size() - 1);
}

void LibXlt::set_vcpu_index(unsigned index, unsigned count)
{
    impl_->vcpu_identity_override = true;
    impl_->vcpu_identity_index = index;
    impl_->vcpu_identity_count = count == 0 ? 1 : count;
    /* Re-apply to engines that already exist; later-created ones pick the override up at
     * creation time (run_impl, reset_vcpu, inject_sgi). */
    for (std::size_t i = 0; i < impl_->vcpus.size(); i++) {
        Impl::Vcpu &vc = *impl_->vcpus[i];
        if (vc.p2 != nullptr) {
            vc.p2->set_cpu(impl_->logical_vcpu_index(i), impl_->logical_vcpu_count());
        }
    }
}

void LibXlt::set_mpidr_affinity(uint64_t affinity)
{
    impl_->mpidr_affinity_override = true;
    impl_->mpidr_affinity = affinity & 0xffffffull;
    for (std::size_t i = 0; i < impl_->vcpus.size(); i++) {
        Impl::Vcpu &vc = *impl_->vcpus[i];
        if (vc.p2 != nullptr) {
            vc.p2->set_mpidr_affinity(impl_->mpidr_affinity);
        }
    }
}

void LibXlt::clear_mpidr_affinity()
{
    impl_->mpidr_affinity_override = false;
    impl_->mpidr_affinity = 0;
    for (std::size_t i = 0; i < impl_->vcpus.size(); i++) {
        Impl::Vcpu &vc = *impl_->vcpus[i];
        if (vc.p2 != nullptr) {
            vc.p2->clear_mpidr_affinity();
        }
    }
}

std::size_t LibXlt::vcpu_count() const
{
    return impl_->vcpus.size();
}

int LibXlt::reset_vcpu(std::size_t index)
{
    if (index >= impl_->vcpus.size()) {
        return -1;
    }
    Impl::Vcpu &vc = *impl_->vcpus[index];
    if (vc.p2 == nullptr) {
        if (impl_->soft_tlb == nullptr) {
            impl_->soft_tlb = std::make_unique<JitTlbState>();
        }
        if (impl_->chain_state == nullptr) {
            impl_->chain_state = std::make_unique<JitChainState>();
            impl_->chain_state->active_epoch_mode = 1;
            impl_->direct_edges = std::make_unique<JitDirectEdgeRegistry>();
            impl_->chain_state->direct_edges = impl_->direct_edges.get();
        }
        vc.p2 = std::make_unique<P2Engine>(&impl_->host, vc.regs, impl_->soft_tlb.get());
        vc.p2->set_chain_state(impl_->chain_state.get());
        if (impl_->host_id_regs_valid)
            vc.p2->set_id_regs(impl_->host_id_regs, 16);
        vc.p2->set_cpu(impl_->logical_vcpu_index(index), impl_->logical_vcpu_count());
        impl_->apply_mpidr_affinity(vc.p2.get());
        vc.p2->set_slice_mode(true);
        if (impl_->kernel_entry_pc != 0)
            vc.p2->set_kernel_entry(impl_->kernel_entry_pc);
    }
    vc.p2->reset_for_cpu_on();
    vc.regs->halted = 0;
    vc.regs->exit_code = 0;
    vc.regs->nzcv = 0;
    return 0;
}

int LibXlt::stop_vcpu(std::size_t index)
{
    if (index >= impl_->vcpus.size()) {
        return -1;
    }
    Impl::Vcpu &vc = *impl_->vcpus[index];
    if (vc.p2 != nullptr) {
        vc.p2->request_off();
    }
    return 0;
}

void LibXlt::request_halt()
{
    impl_->halt_requested.store(1, std::memory_order_relaxed);
    for (auto &vc : impl_->vcpus) {
        if (vc->p2 != nullptr) {
            vc->p2->request_halt();
        }
    }
}

bool LibXlt::halt_requested() const
{
    if (impl_->halt_requested.load(std::memory_order_relaxed) != 0) {
        return true;
    }
    for (const auto &vc : impl_->vcpus) {
        if (vc->p2 != nullptr && vc->p2->halt_requested()) {
            return true;
        }
    }
    /* Standalone CLI / tests: the legacy process-wide flag (SIGTERM, SIGINT). */
    return xlt::halt_requested();
}

void LibXlt::kick(std::size_t index)
{
    if (index >= impl_->vcpus.size()) {
        return;
    }
    Impl::Vcpu &vc = *impl_->vcpus[index];
    vc.kick_pending.store(1, std::memory_order_relaxed);
    /* A kick wakes a vCPU parked on WFI/WFE; it never sets the halted flag, so a guest that
     * was kicked by its host keeps running. */
    if (vc.p2 != nullptr) {
        vc.p2->clear_wfi_stall();
    }
}

void LibXlt::inject_sgi(std::size_t index, unsigned intid)
{
    if (index >= impl_->vcpus.size()) {
        return;
    }
    Impl::Vcpu &vc = *impl_->vcpus[index];
    if (vc.p2 == nullptr) {
        if (impl_->soft_tlb == nullptr) {
            impl_->soft_tlb = std::make_unique<JitTlbState>();
        }
        if (impl_->chain_state == nullptr) {
            impl_->chain_state = std::make_unique<JitChainState>();
            impl_->chain_state->active_epoch_mode = 1;
            impl_->direct_edges = std::make_unique<JitDirectEdgeRegistry>();
            impl_->chain_state->direct_edges = impl_->direct_edges.get();
        }
        vc.p2 = std::make_unique<P2Engine>(&impl_->host, vc.regs, impl_->soft_tlb.get());
        vc.p2->set_chain_state(impl_->chain_state.get());
        if (impl_->host_id_regs_valid)
            vc.p2->set_id_regs(impl_->host_id_regs, 16);
        vc.p2->set_cpu(impl_->logical_vcpu_index(index), impl_->logical_vcpu_count());
        impl_->apply_mpidr_affinity(vc.p2.get());
        vc.p2->make_current();
    }
    vc.p2->inject_sgi(intid);
}

void LibXlt::set_irq_level(bool fiq, bool level)
{
    /* Target this engine, not whatever engine happens to be current on the calling host
     * thread: QEMU injects a line from its own (BQL) thread while the vCPU thread runs. */
    if (impl_->p2 != nullptr) {
        impl_->p2->set_irq_level(fiq, level);
        return;
    }
    /* M1.32bk: QEMU's accel gives every guest vCPU its own LibXlt with one local vCPU.
     * "Current vCPU" (impl_->p2) is only bound once a slice has run through this object;
     * a GIC sink callback that fires before that (a vCPU whose thread has not started
     * yet, e.g. the second AP core while vCPU0 rings the GICv2m doorbell) used to fall
     * back to the calling thread's *current* engine -- i.e. the engine of the vCPU that
     * IS running.  vCPU1's idle line=0 update then cleared vCPU0's ext_irq_line and the
     * MSI was lost.  Latch the level on the single owned vCPU and target its engine. */
    if (impl_->vcpus.size() == 1) {
        Impl::Vcpu &vc = *impl_->vcpus[0];
        if (fiq)
            vc.pending_fiq_level = level ? 1 : 0;
        else
            vc.pending_irq_level = level ? 1 : 0;
        if (vc.p2 != nullptr)
            vc.p2->set_irq_level(fiq, level);
        return;
    }
    p2_set_irq_level(fiq, level);
}

void LibXlt::last_pcs_dump()
{
    xlt_last_pcs_dump();
}

void LibXlt::set_id_regs(const uint64_t *regs, unsigned n)
{
    if (regs == nullptr || n != 16)
        return;
    for (unsigned i = 0; i < 16; i++)
        impl_->host_id_regs[i] = regs[i];
    impl_->host_id_regs_valid = true;
    if (impl_->p2 != nullptr)
        impl_->p2->set_id_regs(impl_->host_id_regs, 16);
    for (auto &vc : impl_->vcpus) {
        if (vc != nullptr && vc->p2 != nullptr)
            vc->p2->set_id_regs(impl_->host_id_regs, 16);
    }
}

void LibXlt::set_irq_all(unsigned intid, bool level)
{
    for (auto &vc : impl_->vcpus) {
        if (vc->p2 != nullptr) {
            vc->p2->set_irq(intid, level);
        }
    }
    if (impl_->vcpus.empty()) {
        p2_set_irq(intid, level);
    }
}

int LibXlt::run_vcpu(std::size_t index, uint64_t budget, int *reason, std::string *error)
{
    /* M1.5c: make this engine's cooperative PSCI hooks current (the p2 hook table is
     * process-wide like the SGI router; the engine being run owns the answer). A host that
     * installed HostOps::psci_cpu_on keeps precedence inside P2Engine. */
    p2_set_psci_hooks(&Impl::psci_cpu_on_hook, &Impl::psci_affinity_hook, impl_.get());
    if (impl_->vcpus.size() > 1) {
        /* The distributor is one piece of hardware: replay cpu0's GICD_* programming into
         * every other vCPU's register copy so the secondary cores see the same groups,
         * enables, priorities and SPI routing as the boot CPU. */
        p2_set_gic_mirror(
            +[](unsigned cpu, uint64_t addr, unsigned size, uint32_t value, void *opaque) {
                auto *impl = static_cast<LibXlt::Impl *>(opaque);
                for (std::size_t i = 0; i < impl->vcpus.size(); i++) {
                    if (i == cpu || impl->vcpus[i]->p2 == nullptr)
                        continue;
                    impl->vcpus[i]->p2->mirror_gic_write(addr, size, value);
                }
            },
            impl_.get());
        /* Route cross-CPU SGIs into the target vCPU's redistributor. */
        p2_set_sgi_router(
            +[](unsigned cpu, unsigned intid, void *opaque) {
                auto *impl = static_cast<LibXlt::Impl *>(opaque);
                if (cpu < impl->vcpus.size() && impl->vcpus[cpu]->p2 != nullptr) {
                    impl->vcpus[cpu]->p2->inject_sgi(intid);
                }
            },
            impl_.get());
    }
    if (reason != nullptr) {
        *reason = kSliceHalted;
    }
    CpuRegs *regs = index < impl_->vcpus.size() ? impl_->vcpus[index]->regs : nullptr;
    if (hwmmu_wfi_stats_enabled()) {
        const unsigned cid = impl_->logical_vcpu_index(index);
        const bool is_sep = (cid >= 8u);
        const uint64_t insns_before = impl_->stats.instructions_executed;
        hwmmu_audit_slice_enter(cid, is_sep);
        const int rc = run_impl(index, regs, budget, false, nullptr, error, reason);
        const uint64_t insns_delta = impl_->stats.instructions_executed - insns_before;
        hwmmu_audit_slice_exit(cid, is_sep, reason != nullptr ? *reason : kSliceHalted,
                               insns_delta);
        return rc;
    }
    return run_impl(index, regs, budget, false, nullptr, error, reason);
}

void LibXlt::set_kernel_entry(uint64_t pc)
{
    if (pc < 0xfffffe0000000000ull) {
        return;
    }
    impl_->kernel_entry_pc = pc;
    for (auto &vc : impl_->vcpus) {
        if (vc->p2 != nullptr) {
            vc->p2->set_kernel_entry(pc);
        }
    }
}

uint64_t LibXlt::kernel_anchor() const
{
    for (const auto &vc : impl_->vcpus) {
        if (vc->p2 != nullptr) {
            const uint64_t a = vc->p2->kernel_anchor();
            if (a != 0) {
                return a;
            }
        }
    }
    return 0;
}

bool LibXlt::sysreg_read(std::size_t vcpu, uint32_t reg, uint64_t *value) const
{
    if (vcpu >= impl_->vcpus.size() || impl_->vcpus[vcpu]->p2 == nullptr || value == nullptr)
        return false;
    return impl_->vcpus[vcpu]->p2->sysreg_read(reg, value);
}

bool LibXlt::read_guest_bytes(std::size_t vcpu, uint64_t va, uint8_t *buf, unsigned n) const
{
    if (vcpu >= impl_->vcpus.size() || impl_->vcpus[vcpu]->p2 == nullptr ||
        (buf == nullptr && n != 0))
        return false;
    return impl_->vcpus[vcpu]->p2->read_guest_bytes(va, buf, n);
}

bool LibXlt::read_guest_cstring(std::size_t vcpu, uint64_t va, std::string *out,
                                unsigned max) const
{
    if (out == nullptr || vcpu >= impl_->vcpus.size() || impl_->vcpus[vcpu]->p2 == nullptr)
        return false;
    out->clear();
    const unsigned limit = max > 0 ? max : 256;
    for (unsigned i = 0; i + 1 < limit; ++i) {
        uint8_t c = 0;
        if (!impl_->vcpus[vcpu]->p2->read_guest_bytes(va + i, &c, 1))
            return false;
        if (c == 0)
            return true;
        out->push_back(static_cast<char>(c));
    }
    return true;
}

const Stats &LibXlt::stats() const
{
    return impl_->stats;
}

const CodeCacheStats &LibXlt::cache_stats() const
{
    return impl_->cache_stats;
}

uint64_t LibXlt::wall_ns() const
{
    return impl_->wall_ns_value;
}

uint64_t LibXlt::translate_ns() const
{
    return impl_->translate_ns_value;
}

uint64_t LibXlt::opt_jit_ns() const
{
    return impl_->opt_jit_ns_value;
}

uint64_t LibXlt::dispatches() const
{
    return impl_->dispatch_count;
}

} // namespace xlt
