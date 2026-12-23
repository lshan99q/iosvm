// SPDX-License-Identifier: MIT
/*
 * p2_lse_excl_race_test — regression test for the XNU MCS lock hang (t178u):
 *   1. Under MMU=1 (VA != PA), an LSE atomic (swplh) on CPU 1 targeting VA+6 must
 *      invalidate CPU 0's PA-keyed exclusive monitor on [VA] (64-bit ldaxr/stxr).
 *   2. Under concurrent 2-thread contention between 64-bit ldaxr/stxr (clearing the
 *      upper 16-bit tail when matching) and 16-bit swplh (installing a new tail at
 *      offset +6), stxr must never overwrite a concurrent swplh (closed by PA-keyed
 *      invalidation + host CAS in mmu_stxr).
 */
#include "exclusive.h"
#include "p2.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace
{

int failures = 0;
int checks = 0;

void check(bool cond, const char *what)
{
    checks++;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

struct MmuFixture {
    static constexpr uint64_t kRamBase = 0x40000000ULL;
    static constexpr size_t kRamSize = 0x40000; /* 256 KiB */
    static constexpr uint64_t kL0Pa = kRamBase + 0x00000;
    static constexpr uint64_t kL1Pa = kRamBase + 0x01000;
    static constexpr uint64_t kL2Pa = kRamBase + 0x02000;
    static constexpr uint64_t kL3Pa = kRamBase + 0x03000;
    static constexpr uint64_t kDataPa = kRamBase + 0x10000;
    /* Distinct VA != PA so VA-keyed invalidation fails to match PA-keyed monitor. */
    static constexpr uint64_t kDataVa = 0x0000000080010000ULL;

    std::vector<uint8_t> ram;

    MmuFixture() : ram(kRamSize, 0)
    {
        auto wr64 = [&](uint64_t pa, uint64_t v) {
            std::memcpy(ram.data() + (pa - kRamBase), &v, 8);
        };
        /* 4 KiB granule, T0SZ=16 (48-bit VA):
         * VA 0x80010000 -> L0[0] -> L1[2] -> L2[0] -> L3[16] -> kDataPa. */
        wr64(kL0Pa + 0 * 8, kL1Pa | 0x3ULL);
        wr64(kL1Pa + 2 * 8, kL2Pa | 0x3ULL);
        wr64(kL2Pa + 0 * 8, kL3Pa | 0x3ULL);
        wr64(kL3Pa + 16 * 8, kDataPa | (1ULL << 10) | 0x3ULL); /* AF=1, AP=RW EL1 */
    }

    void setup_engine(xlt::P2Engine &eng, unsigned cpu_id)
    {
        eng.set_cpu(cpu_id, 2);
        eng.sysreg_write(0xc100, kL0Pa);                  /* TTBR0_EL1 */
        eng.sysreg_write(0xc102, 16ULL);                  /* TCR_EL1: T0SZ=16, TG0=4K */
        eng.sysreg_write(0xc510, 0xffULL);                /* MAIR_EL1 */
        eng.sysreg_write(0xc080, 0x30c50839ULL);          /* SCTLR_EL1: M=1 */
    }
};

} // namespace

int main()
{
    MmuFixture fix;
    xlt::HostOps host{};
    host.ram = fix.ram.data();
    host.ram_base = MmuFixture::kRamBase;
    host.ram_size = fix.ram.size();
    xlt::CpuRegs regs0{}, regs1{};
    xlt::P2Engine eng0(&host, &regs0);
    xlt::P2Engine eng1(&host, &regs1);
    fix.setup_engine(eng0, 0);
    fix.setup_engine(eng1, 1);

    /* Sanity: verify VA != PA translation works. */
    uint64_t pa = 0;
    check(eng0.mmu_excl_pa(MmuFixture::kDataVa, &pa) && pa == MmuFixture::kDataPa,
          "VA translates to distinct PA");

    /* Test 1: Deterministic VA!=PA invalidation:
     *   CPU 0 reserves [VA, size=8] with value 0x0001_0000_0000_0000.
     *   CPU 1 executes LSE SWPLH at VA+6 writing 0x0005.
     *   CPU 0's mmu_stxr must FAIL (return 1) and leave [VA+6] == 0x0005. */
    {
        uint64_t init_word = 0x0001000000000000ULL;
        std::memcpy(fix.ram.data() + (MmuFixture::kDataPa - MmuFixture::kRamBase), &init_word, 8);

        eng0.make_current();
        eng0.mmu_excl_reserve_val(MmuFixture::kDataVa, 8, init_word, 0);
        check(eng0.excl().valid(), "CPU 0 monitor armed before swplh");

        eng1.make_current();
        uint64_t old16 = 0;
        const bool ok_lse =
            eng1.lse_atomic_rmw(MmuFixture::kDataVa + 6, 2, 8 /* SWP */, 3, 5, 0x2000, &old16);
        check(ok_lse && old16 == 1, "CPU 1 swplh returned old tail 1");
        check(!eng0.excl().valid(), "CPU 1 swplh at VA+6 invalidated CPU 0 PA-keyed monitor");

        eng0.make_current();
        const uint32_t st = eng0.mmu_stxr(0x1000, MmuFixture::kDataVa, 8, 0x0000000010000000ULL, true);
        check(st == 1u, "CPU 0 stxr failed after peer swplh");

        uint64_t final_word = 0;
        std::memcpy(&final_word, fix.ram.data() + (MmuFixture::kDataPa - MmuFixture::kRamBase), 8);
        check((final_word >> 48) == 5u, "CPU 1 tail (5) preserved in memory");
    }

    /* Test 2: Concurrent 2-thread stress (ldaxr/stxr vs swplh on VA+6):
     *   For 20,000 rounds, memory starts at tail=1.
     *   Thread 0 attempts ldaxr+stxr to clear tail 1 -> 0.
     *   Thread 1 attempts swplh on VA+6 to swap tail -> 5.
     *   Invariant after both finish:
     *     - If swplh saw old==1, stxr MUST fail (st==1) and final tail MUST be 5.
     *     - If swplh saw old==0, stxr MUST succeed (st==0) and final tail MUST be 5.
     *   In EVERY round, final tail MUST be 5 (never 0!). */
    {
        constexpr int kRounds = 20000;
        std::atomic<int> round_start{0};
        std::atomic<int> round_done{0};
        std::atomic<uint32_t> t0_st{0};
        std::atomic<bool> t0_saw_one{false};
        std::atomic<uint64_t> t1_old{0};
        std::atomic<int> lost_updates{0};
        auto *slot = reinterpret_cast<uint64_t *>(
            fix.ram.data() + (MmuFixture::kDataPa - MmuFixture::kRamBase));

        std::thread th0([&]() {
            eng0.make_current();
            for (int r = 1; r <= kRounds; r++) {
                while (round_start.load(std::memory_order_acquire) < r) {
                }
                const uint64_t v = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
                eng0.mmu_excl_reserve_val(MmuFixture::kDataVa, 8, v, 0);
                const bool saw_one = (v >> 48) == 1u;
                uint64_t nv = v;
                if (saw_one)
                    nv &= 0x0000ffffffffffffULL;
                const uint32_t st = eng0.mmu_stxr(0x1000, MmuFixture::kDataVa, 8, nv, true);
                t0_saw_one.store(saw_one, std::memory_order_release);
                t0_st.store(st, std::memory_order_release);
                round_done.fetch_add(1, std::memory_order_acq_rel);
            }
        });

        std::thread th1([&]() {
            eng1.make_current();
            for (int r = 1; r <= kRounds; r++) {
                while (round_start.load(std::memory_order_acquire) < r) {
                }
                uint64_t old16 = 0;
                (void)eng1.lse_atomic_rmw(MmuFixture::kDataVa + 6, 2, 8 /* SWP */, 3, 5, 0x2000,
                                          &old16);
                t1_old.store(old16, std::memory_order_release);
                round_done.fetch_add(1, std::memory_order_acq_rel);
            }
        });

        for (int r = 1; r <= kRounds; r++) {
            __atomic_store_n(slot, 0x0001000000000000ULL, __ATOMIC_RELEASE);
            round_done.store(0, std::memory_order_release);
            round_start.store(r, std::memory_order_release);
            while (round_done.load(std::memory_order_acquire) < 2) {
            }
            const uint64_t final_v = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
            const uint64_t tail = final_v >> 48;
            const uint32_t st = t0_st.load(std::memory_order_acquire);
            const bool saw_one = t0_saw_one.load(std::memory_order_acquire);
            const uint64_t old = t1_old.load(std::memory_order_acquire);
            if (tail != 5u || (saw_one && old == 1u && st == 0u)) {
                lost_updates.fetch_add(1, std::memory_order_relaxed);
            }
        }
        th0.join();
        th1.join();
        check(lost_updates.load() == 0,
              "20000 concurrent ldaxr/stxr vs swplh rounds had zero lost updates");
    }

    if (failures != 0) {
        std::fprintf(stderr, "p2_lse_excl_race_test: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("p2_lse_excl_race_test: %d/%d checks passed\n", checks, checks);
    return 0;
}
