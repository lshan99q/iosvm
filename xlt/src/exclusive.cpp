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

unsigned g_armed = 0;

void note_armed()
{
    if (g_armed++ == 0)
        xlt_excl_active = 1;
}

void note_disarmed()
{
    if (g_armed > 0 && --g_armed == 0)
        xlt_excl_active = 0;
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

void ExclusiveMonitor::clear()
{
    if (valid_)
        note_disarmed();
    valid_ = false;
    addr_ = 0;
    size_ = 0;
}

void ExclusiveMonitor::reserve(uint64_t addr, uint32_t size)
{
    if (size == 0)
        return;
    if (!valid_)
        note_armed();
    valid_ = true;
    addr_ = addr;
    size_ = size;
}

bool ExclusiveMonitor::contains(uint64_t addr, uint32_t size) const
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
    const bool ok = contains(addr, size);
    /* An exclusive store consumes the reservation whether it succeeds or fails. */
    clear();
    return ok;
}

bool ExclusiveMonitor::claim_pair(uint64_t addr, uint32_t size)
{
    if (size == 0 || size > (UINT32_MAX / 2))
        return claim(addr, size);
    const bool ok = contains(addr, size * 2);
    clear();
    return ok;
}

void ExclusiveMonitor::invalidate(uint64_t addr, uint32_t size)
{
    if (!valid_ || size == 0)
        return;
    /* Same monitor block or a real overlap: either way the reservation is gone. */
    if (granule_base(addr) == granule_base(addr_) || overlaps(addr, size, addr_, size_))
        clear();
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
static void (*g_peer_invalidator)(uint64_t addr, uint32_t size) = nullptr;

extern "C" void xlt_excl_set_peer_invalidator(void (*fn)(uint64_t addr, uint32_t size))
{
    g_peer_invalidator = fn;
}

extern "C" void xlt_excl_invalidate(uint64_t addr, uint32_t size)
{
    xlt::current_exclusive_monitor().invalidate(addr, size);
    if (g_peer_invalidator != nullptr)
        g_peer_invalidator(addr, size);
}

extern "C" void xlt_excl_clrex()
{
    xlt::current_exclusive_monitor().clear();
}
