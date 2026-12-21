// SPDX-License-Identifier: MIT
/*
 * p2_smp_tlbi_ic_test.cpp — verify cross-vCPU TLBI *IS and IC IALLUIS/IC IVAU
 * coherence in isolated multi-threaded engine mode (QEMU -accel xlt -smp N).
 */
#include "p2.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using namespace xlt;

namespace
{

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 2ULL << 20; /* 2 MiB */

/* Page table layout in guest RAM (4 KiB granule, T0SZ=25 -> 39-bit VA -> L1/L2/L3):
 *   L1: kRamBase + 0x010000
 *   L2: kRamBase + 0x011000
 *   L3: kRamBase + 0x012000
 *   Data page A: kRamBase + 0x020000
 *   Data page B: kRamBase + 0x021000
 */
constexpr uint64_t kL1Pa = kRamBase + 0x010000ULL;
constexpr uint64_t kL2Pa = kRamBase + 0x011000ULL;
constexpr uint64_t kL3Pa = kRamBase + 0x012000ULL;
constexpr uint64_t kPageAPa = kRamBase + 0x020000ULL;
constexpr uint64_t kPageBPa = kRamBase + 0x021000ULL;
constexpr uint64_t kTestVa = 0x0000000000010000ULL; /* L3 index 16 */

constexpr uint32_t kSctlrEl1 = 0xc080;
constexpr uint32_t kTtbr0El1 = 0xc100;
constexpr uint32_t kTcrEl1 = 0xc102;
constexpr uint32_t kMairEl1 = 0xc510;

uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "fatal: %s (%d)\n", msg, code);
    std::abort();
}

void write_u64(uint8_t *ram, uint64_t pa, uint64_t v)
{
    std::memcpy(ram + (pa - kRamBase), &v, sizeof(v));
}

void write_u64_atomic(uint8_t *ram, uint64_t pa, uint64_t v)
{
    auto *p = reinterpret_cast<uint64_t *>(ram + (pa - kRamBase));
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}

uint64_t make_pte(uint64_t pa)
{
    /* Valid L3 page descriptor (bits 1:0 = 3), AF=1 (bit 10), SH=IS (3<<8), AP=0 (EL1 RW). */
    return (pa & 0x0000fffffffff000ULL) | (1ULL << 10) | (3ULL << 8) | 3ULL;
}

struct SharedGuest {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};

    SharedGuest()
    {
        ops.ram = ram.data();
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.fatal = dummy_fatal;

        /* Set up L1[0] -> L2, L2[0] -> L3, L3[16] -> kPageAPa. */
        write_u64(ram.data(), kL1Pa + 0, kL2Pa | 3ULL);
        write_u64(ram.data(), kL2Pa + 0, kL3Pa | 3ULL);
        write_u64(ram.data(), kL3Pa + (kTestVa >> 12) * 8, make_pte(kPageAPa));

        write_u64(ram.data(), kPageAPa, 0xdeadbeef11111111ULL);
        write_u64(ram.data(), kPageBPa, 0xcafebabe22222222ULL);
    }

    void map_va(uint64_t pa)
    {
        write_u64_atomic(ram.data(), kL3Pa + (kTestVa >> 12) * 8, make_pte(pa));
    }
};

struct Vcpu {
    CpuRegs regs{};
    JitTlbState soft_tlb{};
    JitChainState chain_state{};
    std::unique_ptr<P2Engine> p2;

    Vcpu(SharedGuest &g, unsigned idx, unsigned count)
    {
        p2 = std::make_unique<P2Engine>(&g.ops, &regs, &soft_tlb);
        p2->set_chain_state(&chain_state);
        p2->set_cpu(idx, count);
        /* T0SZ=25 (39-bit VA, 4K granule TG0=0), IPS=40-bit (2<<32), EPD1=1 (bit 23). */
        p2->sysreg_write(kTcrEl1, 25ULL | (2ULL << 32) | (1ULL << 23));
        p2->sysreg_write(kMairEl1, 0xffULL);
        p2->sysreg_write(kTtbr0El1, kL1Pa | (7ULL << 48)); /* ASID=7 */
        p2->sysreg_write(kSctlrEl1, 1ULL);                 /* M=1 */
    }
};

void test_isolated_tlbi_is_broadcast()
{
    p2_set_isolated_engines(true);
    SharedGuest g;
    Vcpu c0(g, 0, 2);
    Vcpu c1(g, 1, 2);

    /* Warm vCPU 1's P2 TLB and SoftTLB with VA -> kPageAPa. */
    uint64_t val = 0;
    CHECK(c1.p2->mmu_slow_read(kTestVa, 8, 0x1000, &val));
    CHECK(val == 0xdeadbeef11111111ULL);
    const uint64_t ep_before = __atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE);
    const uint64_t cg_before = __atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE);
    __atomic_store_n(&c1.chain_state.active_epoch_mode, 42ULL, __ATOMIC_RELEASE);

    /* Non-IS local TLBI VAE1 on vCPU 0 must NOT flush vCPU 1. */
    c0.regs.x[0] = (7ULL << 48) | (kTestVa >> 12);
    c0.p2->tlbi_op(0xd5088720u); /* tlbi vae1, x0 */
    CHECK(__atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE) == ep_before);
    CHECK(__atomic_load_n(&c1.chain_state.active_epoch_mode, __ATOMIC_ACQUIRE) == 42ULL);

    /* Remap VA -> kPageBPa and issue each IS TLBI form from vCPU 0. */
    const uint32_t is_ops[] = {
        0xd5088320u, /* tlbi vae1is, x0 */
        0xd5088340u, /* tlbi aside1is, x0 */
        0xd5088220u, /* tlbi rvae1is, x0 */
        0xd5088300u, /* tlbi vmalle1is */
    };
    for (unsigned round = 0; round < 4; ++round) {
        const bool to_b = (round % 2 == 0);
        const uint64_t target_pa = to_b ? kPageBPa : kPageAPa;
        const uint64_t expect_val = to_b ? 0xcafebabe22222222ULL : 0xdeadbeef11111111ULL;

        const uint64_t prev_ep = __atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE);
        const uint64_t prev_cg = __atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE);
        __atomic_store_n(&c1.chain_state.active_epoch_mode, 100ULL + round, __ATOMIC_RELEASE);

        g.map_va(target_pa);
        /* For RVAE1IS, TG=1 (4K) in bits 47:46, NUM=0, SCALE=0, base = kTestVa >> 12. */
        c0.regs.x[0] = (is_ops[round] == 0xd5088220u)
                           ? ((1ULL << 46) | (kTestVa >> 12))
                           : ((7ULL << 48) | (kTestVa >> 12));
        c0.p2->tlbi_op(is_ops[round]);

        CHECK(__atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE) > prev_ep);
        CHECK(__atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE) > prev_cg);
        CHECK(__atomic_load_n(&c1.chain_state.active_epoch_mode, __ATOMIC_ACQUIRE) == 0ULL);

        /* vCPU 1 must immediately see the remapped physical page (not stale P2 TLB). */
        uint64_t got = 0;
        CHECK(c1.p2->mmu_slow_read(kTestVa, 8, 0x1000, &got));
        CHECK(got == expect_val);
        /* SoftTLB entry gen must match the bumped epoch (not rolled back). */
        const uint64_t post_ep = __atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE);
        CHECK(post_ep > prev_ep);
        CHECK((post_ep >> 40) == 1ULL);
    }
    (void)cg_before;
    p2_set_isolated_engines(false);
}

void test_isolated_ic_broadcast()
{
    p2_set_isolated_engines(true);
    SharedGuest g;
    Vcpu c0(g, 0, 2);
    Vcpu c1(g, 1, 2);

    /* Register a compiled page on vCPU 1 (private local_ic, NOT shared with vCPU 0!). */
    c1.p2->register_compiled_page(kTestVa, kPageAPa);
    const uint64_t c1_ce_before = c1.p2->code_epoch();
    const uint64_t c1_cg_before = __atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE);
    __atomic_store_n(&c1.chain_state.active_epoch_mode, 55ULL, __ATOMIC_RELEASE);

    /* IC IVAU on an unrelated VA from vCPU 0 must NOT flush vCPU 1 (bloom-filtered). */
    c0.p2->make_current();
    (void)p2_ic_ivau(0x0000000000099000ULL);
    CHECK(__atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE) == c1_cg_before);
    CHECK(__atomic_load_n(&c1.chain_state.active_epoch_mode, __ATOMIC_ACQUIRE) == 55ULL);

    /* IC IVAU on kTestVa from vCPU 0 MUST invalidate vCPU 1. */
    (void)p2_ic_ivau(kTestVa);
    CHECK(__atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE) > c1_cg_before);
    CHECK(__atomic_load_n(&c1.chain_state.active_epoch_mode, __ATOMIC_ACQUIRE) == 0ULL);
    c0.p2->clear_current();

    c1.p2->sync_remote_invalidations();
    CHECK(c1.p2->code_epoch() == c1_ce_before + 1);

    /* IC IALLUIS from vCPU 0 MUST invalidate vCPU 1 even after re-registering another page. */
    c1.p2->register_compiled_page(kTestVa + 0x4000, kPageBPa);
    const uint64_t c1_ce2 = c1.p2->code_epoch();
    __atomic_store_n(&c1.chain_state.active_epoch_mode, 77ULL, __ATOMIC_RELEASE);
    c0.p2->make_current();
    p2_ic_invalidate();
    c0.p2->clear_current();
    CHECK(__atomic_load_n(&c1.chain_state.active_epoch_mode, __ATOMIC_ACQUIRE) == 0ULL);
    c1.p2->sync_remote_invalidations();
    CHECK(c1.p2->code_epoch() == c1_ce2 + 1);

    p2_set_isolated_engines(false);
}

void test_multithreaded_tlbi_ic_stress()
{
    p2_set_isolated_engines(true);
    SharedGuest g;
    Vcpu c0(g, 0, 2);
    Vcpu c1(g, 1, 2);

    std::atomic<bool> stop{false};
    std::atomic<int> bad_reads{0};
    std::atomic<uint64_t> reads{0};

    std::thread t1([&]() {
        c1.p2->make_current();
        for (uint64_t i = 0; !stop.load(std::memory_order_acquire); ++i) {
            c1.p2->sync_remote_invalidations();
            c1.p2->register_compiled_page(kTestVa + ((i & 7u) << 12), kPageAPa);
            uint64_t v = 0;
            if (!c1.p2->mmu_slow_read(kTestVa, 8, 0x1000, &v) ||
                (v != 0xdeadbeef11111111ULL && v != 0xcafebabe22222222ULL)) {
                bad_reads.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            reads.fetch_add(1, std::memory_order_relaxed);
        }
        c1.p2->clear_current();
    });

    c0.p2->make_current();
    for (int i = 0; i < 4000; ++i) {
        g.map_va((i & 1) ? kPageBPa : kPageAPa);
        c0.regs.x[0] = (7ULL << 48) | (kTestVa >> 12);
        c0.p2->tlbi_op(0xd5088320u); /* tlbi vae1is, x0 */
        if ((i & 31) == 0)
            (void)p2_ic_ivau(kTestVa);
        if ((i & 127) == 0)
            p2_ic_invalidate();
    }
    /* Final state: map kPageBPa and broadcast TLBI VAE1IS. */
    g.map_va(kPageBPa);
    c0.regs.x[0] = (7ULL << 48) | (kTestVa >> 12);
    c0.p2->tlbi_op(0xd5088320u);
    c0.p2->clear_current();

    stop.store(true, std::memory_order_release);
    t1.join();

    CHECK(bad_reads.load() == 0);
    CHECK(reads.load() > 0);

    /* After vCPU 0 finished mapping kPageBPa + TLBI VAE1IS, vCPU 1 MUST observe kPageBPa. */
    c1.p2->make_current();
    uint64_t final_val = 0;
    CHECK(c1.p2->mmu_slow_read(kTestVa, 8, 0x1000, &final_val));
    CHECK(final_val == 0xcafebabe22222222ULL);
    c1.p2->clear_current();

    p2_set_isolated_engines(false);
}

} // namespace

int main()
{
    test_isolated_tlbi_is_broadcast();
    test_isolated_ic_broadcast();
    test_multithreaded_tlbi_ic_stress();

    std::printf("p2_smp_tlbi_ic_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
