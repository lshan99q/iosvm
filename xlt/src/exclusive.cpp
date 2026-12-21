// SPDX-License-Identifier: MIT
#include "exclusive.h"

#include <atomic>

extern "C" {
/* Non-zero while any vCPU has a reservation armed. The JIT fast path only reads this word, so it
 * can be a conservative "some reservation exists" flag; the actual invalidation is per vCPU. */
uint32_t xlt_excl_active = 0;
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

/* Multithreaded accel: every vCPU arms/disarms its own monitor, so the count and the
 * JIT-visible word it publishes have to be atomics. */
std::atomic<unsigned> g_armed{0};

void note_armed()
{
    if (g_armed.fetch_add(1, std::memory_order_acq_rel) == 0)
        __atomic_store_n(&xlt_excl_active, 1u, __ATOMIC_RELEASE);
}

void note_disarmed()
{
    unsigned cur = g_armed.load(std::memory_order_relaxed);
    while (cur > 0) {
        if (g_armed.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {
            if (cur == 1)
                __atomic_store_n(&xlt_excl_active, 0u, __ATOMIC_RELEASE);
            return;
        }
    }
}

uint64_t granule_base(uint64_t addr)
{
    return addr & ~(ExclusiveMonitor::kGranule - 1);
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
        note_disarmed();
    valid_ = false;
    has_val_ = false;
    addr_ = 0;
    size_ = 0;
    val_lo_ = 0;
    val_hi_ = 0;
}

void ExclusiveMonitor::reserve_locked(uint64_t addr, uint32_t size)
{
    if (size == 0)
        return;
    if (!valid_)
        note_armed();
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
    xlt::current_exclusive_monitor().invalidate(addr, size);
    void (*fn)(uint64_t, uint32_t) = g_peer_invalidator.load(std::memory_order_acquire);
    if (fn != nullptr)
        fn(addr, size);
}

extern "C" void xlt_excl_clrex()
{
    xlt::current_exclusive_monitor().clear();
}
