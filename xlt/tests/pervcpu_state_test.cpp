// SPDX-License-Identifier: MIT
/* F3 prototype test: per-vCPU state must not leak between the cooperative vCPUs that share one
 * host thread. Every check here fails on the SMP-0 single-threaded monitor. */
#include "exclusive.h"
#include "p2.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace
{

using namespace xlt;

int g_checks = 0;
int g_failures = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);              \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

struct Fixture {
    uint8_t *ram = nullptr;
    HostOps host{};
    CpuRegs regs_a{};
    CpuRegs regs_b{};
    JitTlbState tlb;
    std::unique_ptr<P2Engine> a;
    std::unique_ptr<P2Engine> b;

    Fixture()
    {
        ram = static_cast<uint8_t *>(std::calloc(1, 1u << 20));
        host.ram = ram;
        host.ram_base = 0x40000000ULL;
        host.ram_size = 1u << 20;
        regs_a.pc = 0x40080000ULL;
        regs_b.pc = 0x40080000ULL;
        a = std::make_unique<P2Engine>(&host, &regs_a, &tlb);
        b = std::make_unique<P2Engine>(&host, &regs_b, &tlb);
        a->set_cpu(0, 2);
        b->set_cpu(1, 2);
    }
    ~Fixture()
    {
        a.reset();
        b.reset();
        std::free(ram);
    }
};

/* An exclusive reservation armed by one vCPU can never be claimed by another, but the owning
 * vCPU keeps it across the scheduler switch (the reservation is per PE, not per slice). */
void test_exclusive_is_per_vcpu()
{
    Fixture f;
    f.a->make_current();
    xlt_excl_reserve(0x40200000, 8);
    CHECK(f.a->excl().valid());

    f.b->make_current();
    CHECK(!f.b->excl().valid());
    CHECK(xlt_excl_claim(0x40200000, 8) == 0); // B's STXR must fail, not steal A's reservation
    CHECK(f.a->excl().valid());

    f.a->make_current();
    CHECK(xlt_excl_claim(0x40200000, 8) == 1);
    CHECK(!f.a->excl().valid());
}

/* CLREX and architectural exceptions only clear the running vCPU's monitor. */
void test_clrex_is_local()
{
    Fixture f;
    f.a->make_current();
    xlt_excl_reserve(0x40200010, 8);
    f.b->make_current();
    xlt_excl_clrex();
    CHECK(!f.b->excl().valid());
    f.a->make_current();
    CHECK(f.a->excl().valid());
    CHECK(xlt_excl_claim(0x40200010, 8) == 1);
}

/* A normal write from a third party only invalidates reservations whose PA block it touches. */
void test_invalidate_is_pa_scoped()
{
    Fixture f;
    f.a->make_current();
    xlt_excl_reserve(0x40200000, 8);
    f.b->make_current();
    xlt_excl_invalidate(0x40201000, 8); // different 128-byte block
    f.a->make_current();
    CHECK(f.a->excl().valid());
    xlt_excl_invalidate(0x40200000, 8); // same block
    CHECK(!f.a->excl().valid());
}

/* SEV is system-wide; SEVL is local; WFE consumes only the caller's event register. */
void test_sev_wfe()
{
    Fixture f;
    CHECK(!f.a->consume_event());
    CHECK(!f.b->consume_event());

    P2Engine::broadcast_event(); // SEV
    CHECK(f.a->consume_event());
    CHECK(f.b->consume_event());
    CHECK(!f.a->consume_event());

    f.b->set_event(); // SEVL
    CHECK(!f.a->consume_event());
    CHECK(f.b->consume_event());
}

/* Blocks are compiled against the shared JitTlbState through an absolute symbol, so the TLB
 * epoch is namespaced by vCPU instead: a fill from one vCPU can never match another's epoch. */
void test_tlb_epoch_namespace()
{
    Fixture f;
    f.a->make_current();
    const uint64_t ea = f.tlb.tlb_epoch;
    f.b->make_current();
    const uint64_t eb = f.tlb.tlb_epoch;
    CHECK(ea != eb);
    CHECK((ea >> 40) == 0);
    CHECK((eb >> 40) == 1);

    f.a->make_current();
    f.a->tlbi(); // only vCPU 0's namespace advances
    CHECK(f.tlb.tlb_epoch != ea);
    CHECK((f.tlb.tlb_epoch >> 40) == 0);
    f.b->make_current();
    CHECK(f.tlb.tlb_epoch == eb);
}

/* TTBR0/TCR/context state lives in the per-vCPU engine already; pin it so a future refactor of
   the scheduler cannot move it back to a process-wide cache. */
void test_ttbr0_is_per_vcpu()
{
    Fixture f;
    CHECK(f.a->sysreg_write(0xc100, 0x1111000)); // TTBR0_EL1
    CHECK(f.b->sysreg_write(0xc100, 0x2222000));
    uint64_t va = 0;
    uint64_t vb = 0;
    CHECK(f.a->sysreg_read(0xc100, &va));
    CHECK(f.b->sysreg_read(0xc100, &vb));
    CHECK(va == 0x1111000);
    CHECK(vb == 0x2222000);
}

/* 128-byte monitor block and cross-page reservations. */
void test_granule_and_cross_page()
{
    ExclusiveMonitor m;
    m.reserve(0x4ff8, 16); // crosses the 0x5000 page and the 128-byte block boundary
    CHECK(!m.claim(0x4ff8, 16));
    CHECK(!m.valid()); // a failed store consumes the monitor
    m.reserve(0x5000, 8);
    m.invalidate(0x507c, 8); // same 128-byte block
    CHECK(!m.valid());
    m.reserve(0x5000, 8);
    m.invalidate(0x5080, 8); // next block
    CHECK(m.valid());
}

} // namespace

int main()
{
    test_exclusive_is_per_vcpu();
    test_clrex_is_local();
    test_invalidate_is_pa_scoped();
    test_sev_wfe();
    test_tlb_epoch_namespace();
    test_ttbr0_is_per_vcpu();
    test_granule_and_cross_page();

    if (g_failures != 0) {
        std::fprintf(stderr, "pervcpu_state_test: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("pervcpu_state_test: %d checks passed\n", g_checks);
    return 0;
}
