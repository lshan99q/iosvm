// SPDX-License-Identifier: MIT
#include "exclusive.h"

#include <atomic>

extern "C" {
/* Low 32 bits of xlt_excl_line_mask: non-zero while any vCPU has a reservation armed.  The
 * line mask itself only uses bits 0..31 (128-byte granule offsets within a 4 KiB page), so the
 * two exported words are the same storage and stay coherent without any global lock. */
uint64_t xlt_excl_line_mask = 0;
extern uint32_t xlt_excl_active __attribute__((alias("xlt_excl_line_mask")));
}

namespace xlt
{
namespace
{

/* Function-local fallback used by unit tests and by any host-side call outside a vCPU slice. */
ExclusiveMonitor &fallback_monitor()
{
    static ExclusiveMonitor monitor;
    return monitor;
}

/* Multithreaded accel: every vCPU arms/disarms its own monitor.  LDXR/STXR/CLREX are frequent
 * in userland (atomics in locks/objc), so the global bookkeeping below is lock-free:
 *  - g_line_refs[32] + xlt_excl_line_mask (128-byte granule offsets within a 4 KiB page)
 *  - g_armed_granules[8] + g_armed_overflow (exact physical 128B granules for lock-free
 *    filtering in xlt_excl_invalidate so non-matching stores never take g_engines_mutex). */
constexpr unsigned kWatchSlots = 8u;
std::atomic<uint32_t> g_line_refs[32] = {};
std::atomic<uint64_t> g_armed_granules[kWatchSlots] = {};
std::atomic<uint32_t> g_armed_overflow{0};

uint64_t granule_base(uint64_t addr)
{
    return addr & ~(ExclusiveMonitor::kGranule - 1);
}

int8_t note_armed_meta(uint64_t addr, uint32_t size, int8_t hint, uint8_t *out_g0,
                       uint8_t *out_g1)
{
    const uint64_t base0 = granule_base(addr);
    const uint64_t base1 = granule_base(addr + (size > 0 ? size - 1 : 0));
    const uint8_t g0 = static_cast<uint8_t>((base0 >> 7) & 31u);
    const uint8_t g1 = static_cast<uint8_t>((base1 >> 7) & 31u);
    *out_g0 = g0;
    *out_g1 = g1;
    const uint64_t watch_val = (base0 == base1) ? (base0 | 1ULL) : ~0ULL;

    int8_t slot = -1;
    if (hint >= 0 && static_cast<unsigned>(hint) < kWatchSlots) {
        uint64_t expected = 0ULL;
        if (g_armed_granules[hint].compare_exchange_strong(expected, watch_val,
                                                           std::memory_order_acq_rel,
                                                           std::memory_order_relaxed))
            slot = hint;
    }
    for (unsigned i = 0; i < kWatchSlots; ++i) {
        if (static_cast<int8_t>(i) == hint)
            continue;
        uint64_t expected = 0ULL;
        if (g_armed_granules[i].compare_exchange_strong(expected, watch_val,
                                                        std::memory_order_acq_rel,
                                                        std::memory_order_relaxed)) {
            slot = static_cast<int8_t>(i);
            break;
        }
    }
    if (slot < 0)
        g_armed_overflow.fetch_add(1u, std::memory_order_acq_rel);

    if (g_line_refs[g0].fetch_add(1u, std::memory_order_acq_rel) == 0u)
        __atomic_fetch_or(&xlt_excl_line_mask, 1ULL << g0, __ATOMIC_RELEASE);
    if (g1 != g0 && g_line_refs[g1].fetch_add(1u, std::memory_order_acq_rel) == 0u)
        __atomic_fetch_or(&xlt_excl_line_mask, 1ULL << g1, __ATOMIC_RELEASE);
    /* Dekker publish: ensure g_armed_granules and xlt_excl_line_mask are globally visible
     * before the reserving vCPU reads/uses the exclusive value. */
    std::atomic_thread_fence(std::memory_order_seq_cst);
    return slot;
}

void note_disarmed_meta(uint8_t g0, uint8_t g1, int8_t slot)
{
    if (slot >= 0 && static_cast<unsigned>(slot) < kWatchSlots) {
        g_armed_granules[slot].store(0ULL, std::memory_order_release);
    } else {
        const uint32_t ov = g_armed_overflow.load(std::memory_order_relaxed);
        if (ov > 0u)
            g_armed_overflow.fetch_sub(1u, std::memory_order_acq_rel);
    }
    if (g_line_refs[g0].fetch_sub(1u, std::memory_order_acq_rel) == 1u)
        __atomic_fetch_and(&xlt_excl_line_mask, ~(1ULL << g0), __ATOMIC_RELEASE);
    if (g1 != g0 && g_line_refs[g1].fetch_sub(1u, std::memory_order_acq_rel) == 1u)
        __atomic_fetch_and(&xlt_excl_line_mask, ~(1ULL << g1), __ATOMIC_RELEASE);
}

bool overlaps(uint64_t a, uint64_t a_size, uint64_t b, uint64_t b_size)
{
    return a < b + b_size && b < a + a_size;
}

} // namespace

void ExclusiveMonitor::lock() const
{
    while (lock_.test_and_set(std::memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        asm volatile("yield" ::: "memory");
#endif
    }
}

void ExclusiveMonitor::unlock() const
{
    lock_.clear(std::memory_order_release);
}

void ExclusiveMonitor::clear()
{
    lock();
    clear_locked();
    unlock();
}

void ExclusiveMonitor::clear_locked()
{
    if (valid_)
        note_disarmed_meta(armed_g0_, armed_g1_, watch_slot_);
    valid_ = false;
    has_val_ = false;
    addr_ = 0;
    size_ = 0;
    val_lo_ = 0;
    val_hi_ = 0;
    armed_g0_ = 0;
    armed_g1_ = 0;
    watch_slot_ = -1;
}

void ExclusiveMonitor::reserve_locked(uint64_t addr, uint32_t size)
{
    if (size == 0)
        return;
    if (valid_)
        clear_locked();
    watch_slot_ = note_armed_meta(addr, size, watch_hint_, &armed_g0_, &armed_g1_);
    valid_ = true;
    has_val_ = false;
    addr_ = addr;
    size_ = size;
    val_lo_ = 0;
    val_hi_ = 0;
}

void ExclusiveMonitor::reserve(uint64_t addr, uint32_t size)
{
    lock();
    reserve_locked(addr, size);
    unlock();
}

void ExclusiveMonitor::reserve_val(uint64_t addr, uint32_t size, uint64_t val_lo, uint64_t val_hi)
{
    lock();
    reserve_locked(addr, size);
    if (size != 0) {
        has_val_ = true;
        val_lo_ = val_lo;
        val_hi_ = val_hi;
    }
    unlock();
}

bool ExclusiveMonitor::contains_locked(uint64_t addr, uint32_t size) const
{
    if (!valid_ || size == 0)
        return false;
    /* Hardware only matches inside one monitor block; crossing a granule boundary fails. */
    if (granule_base(addr) != granule_base(addr_) ||
        granule_base(addr + size - 1) != granule_base(addr_))
        return false;
    return addr >= addr_ && static_cast<uint64_t>(addr) + size <= addr_ + size_;
}

bool ExclusiveMonitor::claim(uint64_t addr, uint32_t size)
{
    lock();
    const bool ok = claim_locked(addr, size);
    unlock();
    return ok;
}

bool ExclusiveMonitor::claim_locked(uint64_t addr, uint32_t size)
{
    const bool ok = contains_locked(addr, size);
    /* An exclusive store consumes the reservation whether it succeeds or fails. */
    clear_locked();
    return ok;
}

bool ExclusiveMonitor::claim_pair(uint64_t addr, uint32_t size)
{
    lock();
    bool ok;
    if (size == 0 || size > (UINT32_MAX / 2)) {
        ok = claim_locked(addr, size);
    } else {
        ok = contains_locked(addr, size * 2);
        clear_locked();
    }
    unlock();
    return ok;
}

bool ExclusiveMonitor::claim_val(uint64_t addr, uint32_t size, bool pair, uint64_t *val_lo_out,
                                 uint64_t *val_hi_out, bool *has_val_out)
{
    lock();
    bool ok = false;
    if (pair) {
        if (size != 0 && size <= (UINT32_MAX / 2))
            ok = contains_locked(addr, size * 2);
    } else {
        ok = contains_locked(addr, size);
    }
    const bool has_v = has_val_ && ok && addr == addr_ &&
                       size_ == (pair ? size * 2 : size);
    const uint64_t vlo = val_lo_;
    const uint64_t vhi = val_hi_;
    clear_locked();
    unlock();
    if (val_lo_out != nullptr)
        *val_lo_out = vlo;
    if (val_hi_out != nullptr)
        *val_hi_out = vhi;
    if (has_val_out != nullptr)
        *has_val_out = has_v;
    return ok;
}

void ExclusiveMonitor::invalidate(uint64_t addr, uint32_t size)
{
    lock();
    invalidate_locked(addr, size);
    unlock();
}

void ExclusiveMonitor::invalidate_locked(uint64_t addr, uint32_t size)
{
    if (!valid_ || size == 0)
        return;
    /* Same monitor block or a real overlap: either way the reservation is gone. */
    if (granule_base(addr) == granule_base(addr_) || overlaps(addr, size, addr_, size_))
        clear_locked();
}

ExclusiveMonitor &current_exclusive_monitor()
{
    ExclusiveMonitor *engine_monitor = xlt_engine_exclusive_monitor();
    return engine_monitor != nullptr ? *engine_monitor : fallback_monitor();
}

ExclusiveMonitor &exclusive_monitor()
{
    return current_exclusive_monitor();
}

} // namespace xlt

extern "C" void xlt_excl_reserve(uint64_t addr, uint32_t size)
{
    xlt::current_exclusive_monitor().reserve(addr, size);
}

extern "C" uint32_t xlt_excl_claim(uint64_t addr, uint32_t size)
{
    return xlt::current_exclusive_monitor().claim(addr, size) ? 1u : 0u;
}

extern "C" uint32_t xlt_excl_claim_pair(uint64_t addr, uint32_t size)
{
    return xlt::current_exclusive_monitor().claim_pair(addr, size) ? 1u : 0u;
}

/* Cross-vCPU monitor invalidation: a store by one PE invalidates the reservation of every
 * other PE that watches the same physical block. The accelerator registers this hook once;
 * a single-vCPU build leaves it null and pays nothing. */
/* The hook is installed once when the first engine is created, but a store may already be
 * running on another vCPU thread, so publish/read it atomically. */
static std::atomic<void (*)(uint64_t addr, uint32_t size)> g_peer_invalidator{nullptr};

extern "C" void xlt_excl_set_peer_invalidator(void (*fn)(uint64_t addr, uint32_t size))
{
    g_peer_invalidator.store(fn, std::memory_order_release);
}

extern "C" void xlt_excl_invalidate(uint64_t addr, uint32_t size)
{
    if (__atomic_load_n(&xlt_excl_active, __ATOMIC_ACQUIRE) == 0u || size == 0u)
        return;
    /* Lock-free exact 128-byte physical granule filter: skips both monitor spinlocks and
     * g_engines_mutex for the 99.99% of stores that do not touch an armed cache line. */
    if (xlt::g_armed_overflow.load(std::memory_order_acquire) == 0u) {
        const uint64_t g0 = xlt::granule_base(addr) | 1ULL;
        const uint64_t g1 = xlt::granule_base(addr + size - 1) | 1ULL;
        bool match = false;
        for (unsigned i = 0; i < xlt::kWatchSlots; ++i) {
            const uint64_t w = xlt::g_armed_granules[i].load(std::memory_order_acquire);
            if (w != 0ULL && (w == g0 || w == g1 || w == ~0ULL)) {
                match = true;
                break;
            }
        }
        if (!match)
            return;
    }
    xlt::current_exclusive_monitor().invalidate(addr, size);
    void (*fn)(uint64_t, uint32_t) = g_peer_invalidator.load(std::memory_order_acquire);
    if (fn != nullptr)
        fn(addr, size);
}

extern "C" void xlt_excl_clrex()
{
    xlt::current_exclusive_monitor().clear();
}
