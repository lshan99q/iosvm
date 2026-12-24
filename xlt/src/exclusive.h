// SPDX-License-Identifier: MIT
/* Exclusive-access monitor used by the SMP-0 lifter. Each vCPU owns one instance so that a
 * reservation armed by one guest PE can never be claimed by another (ARMv8 keeps the local
 * monitor per PE). Addresses are physical: the callers translate first, so aliases of the same
 * page behave like hardware does.
 *
 * Granule: 128 bytes, the implementation-defined monitor block of the cores we model. A store
 * invalidates a reservation when it touches the same 128-byte block or overlaps the reserved
 * range, and an exclusive store only succeeds when the whole access lies inside the reservation
 * and inside one granule. */
#ifndef XLT_EXCLUSIVE_H
#define XLT_EXCLUSIVE_H

#include <atomic>
#include <cstdint>

namespace xlt
{

class ExclusiveMonitor
{
  public:
    static constexpr uint64_t kGranule = 128;

    ExclusiveMonitor() = default;
    ~ExclusiveMonitor() { clear(); }
    ExclusiveMonitor(const ExclusiveMonitor &) = delete;
    ExclusiveMonitor &operator=(const ExclusiveMonitor &) = delete;

    void clear();
    void reserve(uint64_t addr, uint32_t size);
    void reserve_val(uint64_t addr, uint32_t size, uint64_t val_lo, uint64_t val_hi = 0);
    bool claim(uint64_t addr, uint32_t size);
    bool claim_pair(uint64_t addr, uint32_t size);
    bool claim_val(uint64_t addr, uint32_t size, bool pair, uint64_t *val_lo_out,
                   uint64_t *val_hi_out, bool *has_val_out);
    void invalidate(uint64_t addr, uint32_t size);
    /* Preferred global watch slot for this vCPU's armed reservation; -1 = scan from 0. A
     * per-vCPU hint avoids failed compare-exchanges on slots owned by other vCPUs. */
    void set_watch_hint(int8_t slot) { watch_hint_ = slot; }

    bool valid() const
    {
        lock();
        const bool v = valid_;
        unlock();
        return v;
    }
    uint64_t reserved_addr() const
    {
        lock();
        const uint64_t v = addr_;
        unlock();
        return v;
    }
    uint32_t reserved_size() const
    {
        lock();
        const uint32_t v = size_;
        unlock();
        return v;
    }

  private:
    /* An accel host runs each vCPU on its own thread, and a store on one vCPU invalidates
     * the monitors of all the others (xlt_excl_invalidate -> peer invalidator).  The
     * fields below therefore have to be accessed under a lock; the critical sections are
     * a handful of instructions and exclusive instructions are not on a normal-boot hot
     * path, so a plain spinlock is enough. */
    void lock() const;
    void unlock() const;

    bool contains_locked(uint64_t addr, uint32_t size) const;
    void clear_locked();
    void reserve_locked(uint64_t addr, uint32_t size);
    bool claim_locked(uint64_t addr, uint32_t size);
    bool claim_pair_locked(uint64_t addr, uint32_t size);
    void invalidate_locked(uint64_t addr, uint32_t size);

    mutable std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
    bool valid_ = false;
    bool has_val_ = false;
    uint64_t addr_ = 0;
    uint32_t size_ = 0;
    uint64_t val_lo_ = 0;
    uint64_t val_hi_ = 0;
    uint8_t armed_g0_ = 0;
    uint8_t armed_g1_ = 0;
    int8_t watch_slot_ = -1;
    int8_t watch_hint_ = -1;
};

/* Monitor of the vCPU whose engine is currently running (P2Engine::make_current); p2.cpp owns
 * the definition because it knows g_engine. Returns nullptr when no vCPU slice is active. */
ExclusiveMonitor *xlt_engine_exclusive_monitor();

/* The running vCPU's monitor (a process-wide fallback outside any slice). */
ExclusiveMonitor &exclusive_monitor();

} // namespace xlt

extern "C" {
/* One word of JIT-visible state: non-zero while any vCPU has a reservation armed, so a normal
 * store can skip the per-CPU invalidation helper call in the common case. */
extern uint32_t xlt_excl_active;
/* 32-bit bitmask of 128-byte granule offsets ((pa >> 7) & 31) currently watched by any armed
 * ExclusiveMonitor.  Because VA[11:7] == PA[11:7] on every ARMv8 page size, the JIT store fast
 * path only exits to slow-path invalidation for the 1/32 granules that match an armed monitor. */
extern uint64_t xlt_excl_line_mask;
void xlt_excl_reserve(uint64_t addr, uint32_t size);
uint32_t xlt_excl_claim(uint64_t addr, uint32_t size);
uint32_t xlt_excl_claim_pair(uint64_t addr, uint32_t size);
void xlt_excl_invalidate(uint64_t addr, uint32_t size);
/* Optional accelerator hook: invalidate the same monitor block on every other vCPU. */
void xlt_excl_set_peer_invalidator(void (*fn)(uint64_t addr, uint32_t size));
void xlt_excl_clrex();
}

#endif
