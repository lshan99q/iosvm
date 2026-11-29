// SPDX-License-Identifier: MIT
#include "exclusive.h"

extern "C" {
uint32_t xlt_excl_active = 0;
}

namespace xlt
{
namespace
{

thread_local ExclusiveMonitor g_monitor;

uint64_t granule_base(uint64_t addr)
{
    return addr & ~(ExclusiveMonitor::kGranule - 1);
}

} // namespace

void ExclusiveMonitor::clear()
{
    valid_ = false;
    addr_ = 0;
    size_ = 0;
    xlt_excl_active = 0;
}

void ExclusiveMonitor::reserve(uint64_t addr, uint32_t size)
{
    if (size == 0)
        return;
    valid_ = true;
    addr_ = addr;
    size_ = size;
    xlt_excl_active = 1;
}

bool ExclusiveMonitor::contains(uint64_t addr, uint32_t size) const
{
    if (!valid_ || size == 0)
        return false;
    if (granule_base(addr) != granule_base(addr_))
        return false;
    const uint64_t begin = addr_;
    const uint64_t end = addr_ + size_;
    return addr >= begin && static_cast<uint64_t>(addr) + size <= end;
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
    if (granule_base(addr) == granule_base(addr_))
        clear();
}

ExclusiveMonitor &exclusive_monitor()
{
    return g_monitor;
}

} // namespace xlt

extern "C" void xlt_excl_reserve(uint64_t addr, uint32_t size)
{
    xlt::exclusive_monitor().reserve(addr, size);
}

extern "C" uint32_t xlt_excl_claim(uint64_t addr, uint32_t size)
{
    return xlt::exclusive_monitor().claim(addr, size) ? 1u : 0u;
}

extern "C" uint32_t xlt_excl_claim_pair(uint64_t addr, uint32_t size)
{
    return xlt::exclusive_monitor().claim_pair(addr, size) ? 1u : 0u;
}

extern "C" void xlt_excl_invalidate(uint64_t addr, uint32_t size)
{
    xlt::exclusive_monitor().invalidate(addr, size);
}

extern "C" void xlt_excl_clrex()
{
    xlt::exclusive_monitor().clear();
}
