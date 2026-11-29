// SPDX-License-Identifier: MIT
/* Exclusive-access monitor used by the SMP-0 lifter. The monitor is deliberately
 * independent of the CPU/scheduler so SMP-1 can attach one instance per vCPU. */
#ifndef XLT_EXCLUSIVE_H
#define XLT_EXCLUSIVE_H

#include <cstdint>

namespace xlt
{

class ExclusiveMonitor
{
  public:
    static constexpr uint64_t kGranule = 64;

    void clear();
    void reserve(uint64_t addr, uint32_t size);
    bool claim(uint64_t addr, uint32_t size);
    bool claim_pair(uint64_t addr, uint32_t size);
    void invalidate(uint64_t addr, uint32_t size);

    bool valid() const
    {
        return valid_;
    }
    uint64_t reserved_addr() const
    {
        return addr_;
    }
    uint32_t reserved_size() const
    {
        return size_;
    }

  private:
    bool contains(uint64_t addr, uint32_t size) const;

    bool valid_ = false;
    uint64_t addr_ = 0;
    uint32_t size_ = 0;
};

ExclusiveMonitor &exclusive_monitor();

} // namespace xlt

extern "C" {
/* One word of JIT-visible state: non-zero while a reservation is armed, so a
 * normal store can skip the invalidation helper call in the common case. */
extern uint32_t xlt_excl_active;
void xlt_excl_reserve(uint64_t addr, uint32_t size);
uint32_t xlt_excl_claim(uint64_t addr, uint32_t size);
uint32_t xlt_excl_claim_pair(uint64_t addr, uint32_t size);
void xlt_excl_invalidate(uint64_t addr, uint32_t size);
void xlt_excl_clrex();
}

#endif
