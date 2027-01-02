// SPDX-License-Identifier: MIT
/*
 * p2_smp_tlbi_ic_test.cpp — verify selective cross-vCPU TLBI *IS and IC IALLUIS/IC IVAU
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
 *   Other page:  kRamBase + 0x022000 (unrelated VA kOtherVa must survive selective TLBI)
 */
constexpr uint64_t kL1Pa = kRamBase + 0x010000ULL;
constexpr uint64_t kL2Pa = kRamBase + 0x011000ULL;
constexpr uint64_t kL3Pa = kRamBase + 0x012000ULL;
constexpr uint64_t kPageAPa = kRamBase + 0x020000ULL;
constexpr uint64_t kPageBPa = kRamBase + 0x021000ULL;
constexpr uint64_t kOtherPa = kRamBase + 0x022000ULL;
constexpr uint64_t kTestVa = 0x0000000000010000ULL;  /* L3 index 16 */
constexpr uint64_t kOtherVa = 0x0000000000014000ULL; /* L3 index 20 */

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

        /* Set up L1[0] -> L2, L2[0] -> L3, L3[16] -> kPageAPa, L3[20] -> kOtherPa. */
        write_u64(ram.data(), kL1Pa + 0, kL2Pa | 3ULL);
        write_u64(ram.data(), kL2Pa + 0, kL3Pa | 3ULL);
        write_u64(ram.data(), kL3Pa + (kTestVa >> 12) * 8, make_pte(kPageAPa));
        write_u64(ram.data(), kL3Pa + (kOtherVa >> 12) * 8, make_pte(kOtherPa));

        write_u64(ram.data(), kPageAPa, 0xdeadbeef11111111ULL);
        write_u64(ram.data(), kPageBPa, 0xcafebabe22222222ULL);
        write_u64(ram.data(), kOtherPa, 0x0123456789abcdefULL);
    }

    void map_va(uint64_t pa)
    {
        write_u64_atomic(ram.data(), kL3Pa + (kTestVa >> 12) * 8, make_pte(pa));
    }
};

struct Vcpu {
    CpuRegs regs{};
    JitTlbState soft_tlb{};
    std::unique_ptr<JitChainState> chain_state = std::make_unique<JitChainState>();
    JitDirectEdgeRegistry direct_edges;
    std::unique_ptr<P2Engine> p2;

    Vcpu(SharedGuest &g, unsigned idx, unsigned count)
    {
        p2 = std::make_unique<P2Engine>(&g.ops, &regs, &soft_tlb);
        chain_state->direct_edges = &direct_edges;
        p2->set_chain_state(chain_state.get());
        p2->set_cpu(idx, count);
        /* T0SZ=25 (39-bit VA, 4K granule TG0=0), IPS=40-bit (2<<32), EPD1=1 (bit 23). */
        p2->sysreg_write(kTcrEl1, 25ULL | (2ULL << 32) | (1ULL << 23));
        p2->sysreg_write(kMairEl1, 0xffULL);
        p2->sysreg_write(kTtbr0El1, kL1Pa | (7ULL << 48)); /* ASID=7 */
        p2->sysreg_write(kSctlrEl1, 1ULL);                 /* M=1 */
    }
};

void test_isolated_tlbi_is_selective_and_full()
{
    p2_set_isolated_engines(true);
    SharedGuest g;
    Vcpu c0(g, 0, 2);
    Vcpu c1(g, 1, 2);

    /* Warm vCPU 1's P2 TLB and SoftTLB with both kTestVa -> kPageAPa and kOtherVa -> kOtherPa. */
    uint64_t val = 0;
    CHECK(c1.p2->mmu_slow_read(kTestVa, 8, 0x1000, &val));
    CHECK(val == 0xdeadbeef11111111ULL);
    CHECK(c1.p2->mmu_slow_read(kOtherVa, 8, 0x1000, &val));
    CHECK(val == 0x0123456789abcdefULL);

    const uint64_t test_slot = (kTestVa >> 12) & kSoftTlbMask;
    const uint64_t other_slot = (kOtherVa >> 12) & kSoftTlbMask;
    const unsigned m1 = c1.p2->mmu_mode() - 1u;
    CHECK(__atomic_load_n(&c1.soft_tlb.tables[m1][test_slot].tag_r, __ATOMIC_ACQUIRE) !=
          kSoftTlbInvalid);
    CHECK(__atomic_load_n(&c1.soft_tlb.tables[m1][other_slot].tag_r, __ATOMIC_ACQUIRE) !=
          kSoftTlbInvalid);

    const uint64_t ep_before = __atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE);
    const uint64_t cg_before = __atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE);
    __atomic_store_n(&c1.chain_state->active_epoch_mode, 42ULL, __ATOMIC_RELEASE);

    /* 1. Non-IS local TLBI VAE1 on vCPU 0 must NOT touch vCPU 1 at all. */
    c0.regs.x[0] = (7ULL << 48) | (kTestVa >> 12);
    c0.p2->tlbi_op(0xd5088720u); /* tlbi vae1, x0 */
    CHECK(__atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE) == ep_before);
    CHECK(__atomic_load_n(&c1.soft_tlb.tables[m1][test_slot].tag_r, __ATOMIC_ACQUIRE) !=
          kSoftTlbInvalid);
    CHECK(__atomic_load_n(&c1.chain_state->active_epoch_mode, __ATOMIC_ACQUIRE) == 42ULL);

    /* 2. Data-page TLBI VAE1IS on vCPU 0: invalidates ONLY kTestVa slot on vCPU 1,
     * preserves kOtherVa SoftTLB entry, tlb_epoch, code_gen, and active_epoch_mode! */
    g.map_va(kPageBPa);
    c0.regs.x[0] = (7ULL << 48) | (kTestVa >> 12);
    c0.p2->tlbi_op(0xd5088320u); /* tlbi vae1is, x0 */
    CHECK(__atomic_load_n(&c1.soft_tlb.tables[m1][test_slot].tag_r, __ATOMIC_ACQUIRE) ==
          kSoftTlbInvalid);
    CHECK(__atomic_load_n(&c1.soft_tlb.tables[m1][other_slot].tag_r, __ATOMIC_ACQUIRE) !=
          kSoftTlbInvalid);
    CHECK(__atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE) == ep_before);
    CHECK(__atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE) == cg_before);
    CHECK(__atomic_load_n(&c1.chain_state->active_epoch_mode, __ATOMIC_ACQUIRE) == 42ULL);
    CHECK(c1.p2->mmu_slow_read(kTestVa, 8, 0x1000, &val));
    CHECK(val == 0xcafebabe22222222ULL);

    /* 3. Small data-page TLBI RVAE1IS (<=256K) on vCPU 0: also selective! */
    g.map_va(kPageAPa);
    c0.regs.x[0] = (1ULL << 46) | (kTestVa >> 12); /* TG=1 (4K), NUM=0, SCALE=0 -> 8 KiB */
    c0.p2->tlbi_op(0xd5088220u);                   /* tlbi rvae1is, x0 */
    CHECK(__atomic_load_n(&c1.soft_tlb.tables[m1][test_slot].tag_r, __ATOMIC_ACQUIRE) ==
          kSoftTlbInvalid);
    CHECK(__atomic_load_n(&c1.soft_tlb.tables[m1][other_slot].tag_r, __ATOMIC_ACQUIRE) !=
          kSoftTlbInvalid);
    CHECK(__atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE) == ep_before);
    CHECK(__atomic_load_n(&c1.chain_state->active_epoch_mode, __ATOMIC_ACQUIRE) == 42ULL);
    CHECK(c1.p2->mmu_slow_read(kTestVa, 8, 0x1000, &val));
    CHECK(val == 0xdeadbeef11111111ULL);

    /* 4. Code-page TLBI VAE1IS: once vCPU 1 compiled code on kTestVa, vCPU 0's VAE1IS
     * MUST break vCPU 1's chain entries for kTestVa and advance code_gen while keeping
     * tlb_epoch, chain_epoch and the active chain epoch (selective invalidation). */
    c1.p2->register_compiled_page(kTestVa, kPageAPa);
    const uint64_t c1_cep_before = c1.p2->chain_epoch();
    const uint32_t c1_bucket =
        static_cast<uint32_t>(((kTestVa >> 2) ^ (kTestVa >> 16)) & kChainBucketMask);
    JitChainEntry &c1_slot = c1.chain_state->slots[c1_bucket * 2u];
    JitDirectEdge c1_edge{};
    c1_edge.expected_va = kTestVa;
    c1.direct_edges.add(&c1_edge);
    c1_slot.key_va = kTestVa;
    __atomic_store_n(&c1_slot.key_epoch, 555ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&c1_edge.key_epoch, 555ULL, __ATOMIC_RELEASE);
    g.map_va(kPageBPa);
    c0.regs.x[0] = (7ULL << 48) | (kTestVa >> 12);
    c0.p2->tlbi_op(0xd5088320u); /* tlbi vae1is, x0 */
    /* Peer code/chain invalidation is applied by the owner vCPU when it drains its
     * queued remote TLBI (drop_p2_tlb_va), not eagerly from the issuer thread. */
    c1.p2->sync_remote_invalidations();
    CHECK(__atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE) > cg_before);
    CHECK(c1.p2->chain_epoch() == c1_cep_before);
    CHECK(__atomic_load_n(&c1.chain_state->active_epoch_mode, __ATOMIC_ACQUIRE) == 42ULL);
    CHECK(__atomic_load_n(&c1_slot.key_epoch, __ATOMIC_ACQUIRE) == 0ULL);
    CHECK(__atomic_load_n(&c1_edge.key_epoch, __ATOMIC_ACQUIRE) == 0ULL);
    CHECK(__atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE) == ep_before);
    CHECK(c1.p2->mmu_slow_read(kTestVa, 8, 0x1000, &val));
    CHECK(val == 0xcafebabe22222222ULL);

    /* 5. TLBI ASIDE1IS bumps tlb_epoch/code_gen and relies on the ASID space token
     * (leaving active_epoch_mode alone); TLBI VMALLE1IS is a full flush that bumps the
     * per-engine space tokens, while active_epoch_mode is owned and refreshed by the
     * dispatcher from those tokens rather than poisoned by P2. */
    const uint32_t full_ops[] = {
        0xd5088340u, /* tlbi aside1is, x0 */
        0xd5088300u, /* tlbi vmalle1is */
    };
    for (unsigned round = 0; round < 2; ++round) {
        const bool to_a = (round == 0);
        const uint64_t target_pa = to_a ? kPageAPa : kPageBPa;
        const uint64_t expect_val = to_a ? 0xdeadbeef11111111ULL : 0xcafebabe22222222ULL;
        const uint64_t prev_ep = __atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE);
        const uint64_t prev_cg = __atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE);
        __atomic_store_n(&c1.chain_state->active_epoch_mode, 100ULL + round, __ATOMIC_RELEASE);

        g.map_va(target_pa);
        c0.regs.x[0] = (7ULL << 48);
        c0.p2->tlbi_op(full_ops[round]);

        CHECK(__atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE) > prev_ep);
        CHECK(__atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE) > prev_cg);
        const uint64_t expect_ae = 100ULL + round;
        CHECK(__atomic_load_n(&c1.chain_state->active_epoch_mode, __ATOMIC_ACQUIRE) ==
              expect_ae);
        CHECK(c1.p2->mmu_slow_read(kTestVa, 8, 0x1000, &val));
        CHECK(val == expect_val);
        CHECK((__atomic_load_n(&c1.soft_tlb.tlb_epoch, __ATOMIC_ACQUIRE) >> 40) == 1ULL);
    }

    /* 6. Queue overflow (>64 selective TLBIs before peer drains) collapses safely. */
    g.map_va(kPageAPa);
    for (unsigned i = 0; i < 80; ++i) {
        c0.regs.x[0] = (7ULL << 48) | ((kTestVa + static_cast<uint64_t>(i) * 0x1000ULL) >> 12);
        c0.p2->tlbi_op(0xd5088320u);
    }
    CHECK(c1.p2->mmu_slow_read(kTestVa, 8, 0x1000, &val));
    CHECK(val == 0xdeadbeef11111111ULL);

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
    const uint64_t c1_ig_before = c1.p2->ic_verify_gen();
    const uint64_t c1_cg_before = __atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE);
    __atomic_store_n(&c1.chain_state->active_epoch_mode, 55ULL, __ATOMIC_RELEASE);

    /* IC IVAU on an unrelated VA from vCPU 0 must NOT flush vCPU 1 (bloom-filtered). */
    c0.p2->make_current();
    (void)p2_ic_ivau(0x0000000000099000ULL);
    CHECK(__atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE) == c1_cg_before);
    CHECK(__atomic_load_n(&c1.chain_state->active_epoch_mode, __ATOMIC_ACQUIRE) == 55ULL);

    /* IC IVAU on kTestVa from vCPU 0 MUST deliver a per-page invalidation to vCPU 1
     * without bumping code_epoch or ic_verify_gen (no full ORC JIT reclaim).  The peer's
     * dispatcher retires chains from the queued page invalidation, not an epoch poison.
     * Modify the compiled code bytes first: unchanged-code IC IVAU is a no-op by design. */
    write_u64_atomic(g.ram.data(), kPageAPa, 0xdeadbeef11111199ULL);
    (void)p2_ic_ivau(kTestVa);
    CHECK(__atomic_load_n(&c1.soft_tlb.code_gen, __ATOMIC_ACQUIRE) > c1_cg_before);
    CHECK(__atomic_load_n(&c1.chain_state->active_epoch_mode, __ATOMIC_ACQUIRE) ==
          55ULL);
    c0.p2->clear_current();

    c1.p2->sync_remote_invalidations();
    CHECK(c1.p2->code_epoch() == c1_ce_before);
    CHECK(c1.p2->ic_verify_gen() == c1_ig_before);
    CHECK(c1.p2->has_pending_invalid_pages());
    std::vector<std::pair<uint64_t, uint64_t>> inv;
    c1.p2->take_pending_invalid_pages(&inv);
    CHECK(inv.size() == 1 && inv[0].first == (kTestVa & ~0xfffULL));

    /* IC IALLUIS from vCPU 0 MUST bump ic_verify_gen on vCPU 1 (for lazy full-page
     * verification) without bumping code_epoch (preserving unchanged ORC JIT blocks). */
    c1.p2->register_compiled_page(kTestVa + 0x4000, kPageBPa);
    const uint64_t c1_ce2 = c1.p2->code_epoch();
    const uint64_t c1_ig2 = c1.p2->ic_verify_gen();
    __atomic_store_n(&c1.chain_state->active_epoch_mode, 77ULL, __ATOMIC_RELEASE);
    c0.p2->make_current();
    p2_ic_invalidate();
    c0.p2->clear_current();
    CHECK(__atomic_load_n(&c1.chain_state->active_epoch_mode, __ATOMIC_ACQUIRE) ==
          77ULL);
    c1.p2->sync_remote_invalidations();
    CHECK(c1.p2->ic_verify_gen() == c1_ig2 + 1);
    CHECK(c1.p2->code_epoch() == c1_ce2);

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

/* Single-copy atomic 128-bit mmu_ldxp vs concurrent mmu_stxp: every observed (v0, v1)
 * pair must satisfy v1 == ~v0 (zero torn 128-bit reads under -smp 2). */
void test_atomic_ldxp_128_no_tear()
{
    p2_set_isolated_engines(true);
    SharedGuest g;
    Vcpu c0(g, 0, 2);
    Vcpu c1(g, 1, 2);

    /* Initialize kPageAPa with a coherent 128-bit pair (k, ~k) at 16-byte alignment. */
    write_u64(g.ram.data(), kPageAPa, 0x1111222233334444ULL);
    write_u64(g.ram.data(), kPageAPa + 8, ~0x1111222233334444ULL);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> torn{0};
    std::atomic<uint64_t> reads{0};
    std::atomic<uint64_t> writes{0};

    std::thread reader([&]() {
        c1.p2->make_current();
        while (!stop.load(std::memory_order_acquire)) {
            uint64_t v0 = 0, v1 = 0;
            if (c1.p2->mmu_ldxp(0x1000, kTestVa, 8, &v0, &v1, true) != 0u) {
                torn.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            if (v1 != ~v0) {
                torn.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            reads.fetch_add(1, std::memory_order_relaxed);
        }
        c1.p2->clear_current();
    });

    c0.p2->make_current();
    for (uint64_t i = 1; i <= 50000; ++i) {
        const uint64_t next = i * 0x9e3779b97f4a7c15ULL;
        for (int retry = 0; retry < 16; ++retry) {
            uint64_t cur0 = 0, cur1 = 0;
            if (c0.p2->mmu_ldxp(0x2000, kTestVa, 8, &cur0, &cur1, true) != 0u)
                break;
            if (cur1 != ~cur0) {
                torn.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            if (c0.p2->mmu_stxp(0x2004, kTestVa, 8, next, ~next, true) == 0u) {
                writes.fetch_add(1, std::memory_order_relaxed);
                break;
            }
        }
    }
    c0.p2->clear_current();

    stop.store(true, std::memory_order_release);
    reader.join();

    CHECK(torn.load() == 0);
    CHECK(reads.load() > 0);
    CHECK(writes.load() > 0);

    p2_set_isolated_engines(false);
}

void test_bloom_non_saturation_and_self_tlbi_chain_preservation()
{
    p2_set_isolated_engines(true);
    SharedGuest g;
    Vcpu c0(g, 0, 2);
    Vcpu c1(g, 1, 2);

    /* 1. Register 12,000 16 KiB-aligned code pages (48,000 4K pages = 192 MiB) on vCPU 1
     * simulating iOS dyld shared cache.  Old 4096-bit bloom saturated to ~100% all-ones;
     * new 262,144-bit 2-hash VA/PA bloom must stay well below 15% false-positive rate. */
    for (uint64_t i = 0; i < 12000; ++i) {
        const uint64_t va_16k = 0x180000000ULL + (i << 14);
        const uint64_t pa_16k = 0x800000000ULL + (i << 14);
        c1.p2->register_compiled_page(va_16k, pa_16k);
        if ((i & 1023u) == 0u)
            CHECK(c1.p2->remote_bloom_test(va_16k));
    }
    unsigned fp_count = 0;
    for (uint64_t i = 0; i < 1000; ++i) {
        const uint64_t data_va = 0x16b000000ULL + (i << 14);
        if (c1.p2->remote_bloom_test(data_va))
            fp_count++;
    }
    CHECK(fp_count < 150u); /* expected ~10/1000 (~1%) */

    /* 2. Self data-page TLBI VAE1 and small RVAE1 must NOT advance code_gen or chain_epoch,
     * while code-page TLBI VAE1 / RVAE1 MUST advance both. */
    const uint64_t cg0 = __atomic_load_n(&c0.soft_tlb.code_gen, __ATOMIC_ACQUIRE);
    const uint64_t cep0 = c0.p2->chain_epoch();
    const uint64_t ep0 = c0.p2->epoch();
    c0.regs.x[0] = (7ULL << 48) | (kTestVa >> 12);
    c0.p2->tlbi_op(0xd5088720u); /* tlbi vae1, x0 (data page) */
    CHECK(__atomic_load_n(&c0.soft_tlb.code_gen, __ATOMIC_ACQUIRE) == cg0);
    CHECK(c0.p2->chain_epoch() == cep0);
    CHECK(c0.p2->epoch() > ep0);

    c0.regs.x[0] = (1ULL << 46) | (kTestVa >> 12); /* TG=4K, 8 KiB data range */
    c0.p2->tlbi_op(0xd5088620u);                   /* tlbi rvae1, x0 */
    CHECK(__atomic_load_n(&c0.soft_tlb.code_gen, __ATOMIC_ACQUIRE) == cg0);
    CHECK(c0.p2->chain_epoch() == cep0);

    /* Register kTestVa as compiled on vCPU 0: now VAE1 and RVAE1 MUST advance code_gen
     * and selectively retire the chain slot / direct edge of kTestVa while leaving
     * chain_epoch (the global chain generation) untouched. */
    c0.p2->register_compiled_page(kTestVa, kPageAPa);
    const uint32_t chain_bucket =
        static_cast<uint32_t>(((kTestVa >> 2) ^ (kTestVa >> 16)) & kChainBucketMask);
    JitChainEntry &cslot = c0.chain_state->slots[chain_bucket * 2u];
    JitDirectEdge edge{};
    edge.expected_va = kTestVa;
    c0.direct_edges.add(&edge);

    cslot.key_va = kTestVa;
    __atomic_store_n(&cslot.key_epoch, 1234ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&edge.key_epoch, 1234ULL, __ATOMIC_RELEASE);
    c0.regs.x[0] = (7ULL << 48) | (kTestVa >> 12);
    c0.p2->tlbi_op(0xd5088720u); /* tlbi vae1, x0 (code page) */
    CHECK(__atomic_load_n(&c0.soft_tlb.code_gen, __ATOMIC_ACQUIRE) == cg0 + 1);
    CHECK(c0.p2->chain_epoch() == cep0);
    CHECK(__atomic_load_n(&cslot.key_epoch, __ATOMIC_ACQUIRE) == 0ULL);
    CHECK(__atomic_load_n(&edge.key_epoch, __ATOMIC_ACQUIRE) == 0ULL);

    __atomic_store_n(&cslot.key_epoch, 1234ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&edge.key_epoch, 1234ULL, __ATOMIC_RELEASE);
    c0.direct_edges.add(&edge); /* re-register: retired edges are re-added on next patch */
    c0.regs.x[0] = (1ULL << 46) | (kTestVa >> 12); /* TG=4K, 8 KiB range covering code page */
    c0.p2->tlbi_op(0xd5088620u);                   /* tlbi rvae1, x0 */
    CHECK(__atomic_load_n(&c0.soft_tlb.code_gen, __ATOMIC_ACQUIRE) == cg0 + 2);
    CHECK(c0.p2->chain_epoch() == cep0);
    CHECK(__atomic_load_n(&cslot.key_epoch, __ATOMIC_ACQUIRE) == 0ULL);
    CHECK(__atomic_load_n(&edge.key_epoch, __ATOMIC_ACQUIRE) == 0ULL);

    /* 3. ASID-preserving TTBR0 switch: switching (ASID 7, root_a) -> (ASID 8, root_b) ->
     * (ASID 7, root_a) keeps ASID 7's P2 TLB & SoftTLB entries hot (0 re-walks), while
     * reusing ASID 7 with root_b without TLBI ASIDE1 safely drops ASID 7. */
    const uint64_t l1_b = kRamBase + 0x50000;
    const uint64_t l2_b = kRamBase + 0x51000;
    const uint64_t l3_b = kRamBase + 0x52000;
    write_u64(g.ram.data(), l1_b + ((kTestVa >> 30) & 0x1ff) * 8, l2_b | 3ULL);
    write_u64(g.ram.data(), l2_b + ((kTestVa >> 21) & 0x1ff) * 8, l3_b | 3ULL);
    write_u64(g.ram.data(), l3_b + ((kTestVa >> 12) & 0x1ff) * 8, make_pte(kPageBPa));
    g.map_va(kPageAPa);

    uint64_t v = 0;
    CHECK(c0.p2->mmu_slow_read(kTestVa, 8, 0x1000, &v));
    CHECK(v == 0xdeadbeef11111111ULL);
    const uint64_t slot = (kTestVa >> 12) & kSoftTlbMask;
    const unsigned m0 = c0.p2->mmu_mode() - 1u;
    CHECK(__atomic_load_n(&c0.soft_tlb.tables[m0][slot].tag_r, __ATOMIC_ACQUIRE) != kSoftTlbInvalid);

    CHECK(c0.p2->sysreg_write(0xc100, l1_b | (8ULL << 48)));
    CHECK(c0.p2->mmu_slow_read(kTestVa, 8, 0x1000, &v));
    CHECK(v == 0xcafebabe22222222ULL);

    CHECK(c0.p2->sysreg_write(0xc100, kL1Pa | (7ULL << 48)));
    CHECK(c0.p2->mmu_slow_read(kOtherVa, 8, 0x1000, &v));
    CHECK(v == 0x0123456789abcdefULL);
    CHECK(c0.p2->sysreg_write(0xc100, l1_b | (8ULL << 48)));
    CHECK(c0.p2->mmu_slow_read(kTestVa, 8, 0x1000, &v));
    CHECK(v == 0xcafebabe22222222ULL);
    const uint64_t walks_before_ret = c0.p2->ptw_walks();
    CHECK(c0.p2->sysreg_write(0xc100, kL1Pa | (7ULL << 48)));
    CHECK(c0.p2->mmu_slow_read(kOtherVa, 8, 0x1000, &v));
    CHECK(v == 0x0123456789abcdefULL);
    CHECK(c0.p2->ptw_walks() == walks_before_ret); /* 0 PTW walks: ASID 7 survived! */

    /* Now reuse ASID 7 with root_b WITHOUT TLBI ASIDE1: must safely drop ASID 7 and see kPageBPa! */
    CHECK(c0.p2->mmu_slow_read(kTestVa, 8, 0x1000, &v));
    CHECK(v == 0xdeadbeef11111111ULL);
    CHECK(c0.p2->sysreg_write(0xc100, l1_b | (7ULL << 48)));
    CHECK(c0.p2->mmu_slow_read(kTestVa, 8, 0x1000, &v));
    CHECK(v == 0xcafebabe22222222ULL);

    /* 4. Exclusive monitor 128-byte granule bitmask (xlt_excl_line_mask): arming a monitor
     * on granule g sets ONLY bit g; unrelated granules stay 0, and disarming clears it back. */
    CHECK(__atomic_load_n(&xlt_excl_line_mask, __ATOMIC_ACQUIRE) == 0ULL);
    c0.p2->excl().reserve(kPageAPa + 0x180ULL, 8); /* (0x180 >> 7) & 31 == 3 */
    const uint64_t mask1 = __atomic_load_n(&xlt_excl_line_mask, __ATOMIC_ACQUIRE);
    CHECK(mask1 == (1ULL << 3));
    /* Non-matching granule store must NOT clear c0's monitor. */
    xlt_excl_invalidate(kPageAPa + 0x200ULL, 8);
    CHECK(c0.p2->excl().valid());
    /* Same granule offset (0x180) on a DIFFERENT PA must ALSO not clear c0's monitor. */
    xlt_excl_invalidate(kPageBPa + 0x180ULL, 8);
    CHECK(c0.p2->excl().valid());
    /* Exact matching physical granule MUST clear c0's monitor and reset mask to 0. */
    xlt_excl_invalidate(kPageAPa + 0x188ULL, 8);
    CHECK(!c0.p2->excl().valid());
    CHECK(__atomic_load_n(&xlt_excl_line_mask, __ATOMIC_ACQUIRE) == 0ULL);

    p2_set_isolated_engines(false);
}

} // namespace

int main()
{
    test_isolated_tlbi_is_selective_and_full();
    test_isolated_ic_broadcast();
    test_multithreaded_tlbi_ic_stress();
    test_atomic_ldxp_128_no_tear();
    test_bloom_non_saturation_and_self_tlbi_chain_preservation();

    std::printf("p2_smp_tlbi_ic_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
