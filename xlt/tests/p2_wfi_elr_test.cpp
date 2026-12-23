// SPDX-License-Identifier: MIT
/*
 * p2_wfi_elr_test.cpp — M1.32bv (t161): WFI/WFE wake-up PC/ELR semantics.
 *
 * t153's wfi-stress smoke (xlt/qemu/smoke/wfi-stress.S) livelocked on xlt: the guest loop
 *   mov x19, #512
 * loop: wfi
 *   subs x19, x19, #1
 *   b.ne loop
 * never made progress.  libxlt's WFI yield rewound regs->pc to the wait instruction itself
 * ("re-execute the wait on the next slice", M1.15), so the interrupt taken on the wake slice
 * recorded ELR = WFI; the handler's ERET returned to the WFI, which parked again, and every
 * wake repeated the same step.  TCG trans_WFI advances env->pc by 4 before the helper parks,
 * so TCG records ELR = WFI + 4 (KVM "arm/arm64: KVM: Complete WFI/WFE instructions").
 *
 * The engine now resumes the parked slice at WFI + 4: a woken WFI is complete, an interrupt
 * at the wake boundary gets ELR = WFI + 4, and the handler's ERET continues after the wait.
 * The instructions before the WFI in its block are still not replayed (the M1.15 SEP-ROM
 * livelock fix).  The tests below pin:
 *   1. the parked slice resumes at WFI + 4 and the wake IRQ records ELR = WFI + 4;
 *   2. the wfi-stress loop makes progress for every wake-up (count 8, not stuck at 1);
 *   3. EL1t (SPSel=0) takes the wake IRQ through VBAR+0x080 with ELR = WFI + 4;
 *   4. a masked line wakes the WFI without an exception and continues at WFI + 4;
 *   5. WFE + IRQ records ELR = WFE + 4 (the WFE path never rewound).
 */
#include "libxlt_c.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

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
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kCode = kRamBase + 0x200ULL;
constexpr uint64_t kVec = kRamBase + 0x84000ULL; /* 4 KiB aligned VBAR */
constexpr uint64_t kSpEl1 = kRamBase + 0x81000ULL;
constexpr uint64_t kMailbox = 0x10000000ULL;     /* fake device: the handler lowers the line */

/* Encodings (aarch64-linux-gnu-as -march=armv8.4-a). */
constexpr uint32_t kMovzX0_4000 = 0xd2880000u;     /* movz x0, #0x4000 */
constexpr uint32_t kMovkX0_4008_16 = 0xf2a80100u;  /* movk x0, #0x4008, lsl #16 */
constexpr uint32_t kMsrVbarX0 = 0xd518c000u;       /* msr vbar_el1, x0 */
constexpr uint32_t kDaifclrAll = 0xd5034fffu;      /* msr daifclr, #0xf */
constexpr uint32_t kMsrSpsel0 = 0xd50040bfu;       /* msr spsel, #0 */
constexpr uint32_t kMovzX19_8 = 0xd2800113u;       /* movz x19, #8 */
constexpr uint32_t kWfi = 0xd503207fu;             /* wfi */
constexpr uint32_t kWfe = 0xd503205fu;             /* wfe */
constexpr uint32_t kSubsX19_1 = 0xf1000673u;       /* subs x19, x19, #1 */
constexpr uint32_t kBneBack8 = 0x54ffffc1u;        /* b.ne -8: back onto the WFI */
constexpr uint32_t kBranchSelf = 0x14000000u;      /* b . */
constexpr uint32_t kHltSemihost = 0xd45e0000u;     /* hlt #0xf000: semihost halt */
constexpr uint32_t kMrsElrX1 = 0xd5384021u;        /* mrs x1, elr_el1 */
constexpr uint32_t kMrsSpsrX2 = 0xd5384002u;       /* mrs x2, spsr_el1 */
constexpr uint32_t kAddX20_1 = 0x91000694u;        /* add x20, x20, #1 */
constexpr uint32_t kMovzX3Mailbox = 0xd2a20003u;   /* movz x3, #0x1000, lsl #16 */
constexpr uint32_t kStrWzrX3 = 0xb900007fu;        /* str wzr, [x3] */
constexpr uint32_t kEret = 0xd69f03e0u;            /* eret */

xlt_engine *g_engine = nullptr;
int g_mail_writes = 0;

uint64_t read_mem(void *, uint64_t, unsigned) { return 0; }

void write_mem(void *, uint64_t addr, uint64_t, unsigned)
{
    if (addr == kMailbox) {
        g_mail_writes++;
        /* Device acknowledged the interrupt: drop the line so the next WFI parks again. */
        if (g_engine != nullptr)
            xlt_engine_set_irq_level(g_engine, 0, 0);
    }
}

void halt_semihost(void *, xlt_cpu_regs *regs) { regs->halted = 1; }

void fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_wfi_elr_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

static const xlt_mmio_region kMmio[] = {{kMailbox, 0x1000ULL}};

struct Fixture {
    std::vector<uint8_t> ram;
    xlt_ram_region region{};
    xlt_host_ops ops{};
    xlt_engine *engine = nullptr;
    xlt_cpu_regs regs{};

    Fixture() : ram(kRamSize, 0)
    {
        region.base = kRamBase;
        region.size = kRamSize;
        region.host = ram.data();
        region.exec = 1;
        region.readonly = 0;
        ops.ram_regions = &region;
        ops.ram_region_count = 1;
        ops.mmio_regions = kMmio;
        ops.mmio_region_count = 1;
        ops.read_mem = read_mem;
        ops.write_mem = write_mem;
        ops.semihost = halt_semihost;
        ops.fatal = fatal;
        ops.external_gic = 1;
        ops.install_signal_handlers = 0;
        engine = xlt_engine_create(&ops);
        g_engine = engine;
        g_mail_writes = 0;
        char buf[256] = {};
        if (engine == nullptr || xlt_engine_init(engine, buf, sizeof(buf)) != 0) {
            std::fprintf(stderr, "p2_wfi_elr_test: engine init failed: %s\n", buf);
            std::exit(70);
        }
    }
    ~Fixture()
    {
        if (engine != nullptr)
            xlt_engine_destroy(engine);
        if (g_engine == engine)
            g_engine = nullptr;
    }
    Fixture(const Fixture &) = delete;
    Fixture &operator=(const Fixture &) = delete;

    void put32(uint64_t addr, uint32_t word)
    {
        std::memcpy(ram.data() + (addr - kRamBase), &word, 4);
    }

    void add_vcpu()
    {
        regs.pc = kCode;
        regs.sp = kSpEl1;
        regs.nzcv = 0x60000000u;
        CHECK(xlt_engine_add_vcpu(engine, &regs) == 0);
    }

    int run(unsigned budget, int *reason)
    {
        char buf[256] = {};
        *reason = -1;
        return xlt_engine_run_vcpu(engine, 0, budget, reason, buf, sizeof(buf));
    }
};

/* Prologue shared by the guests: VBAR = kVec, IRQ unmasked. */
unsigned lay_prologue(Fixture &f, bool unmask = true)
{
    unsigned n = 0;
    f.put32(kCode + n * 4, kMovzX0_4000), n++;
    f.put32(kCode + n * 4, kMovkX0_4008_16), n++;
    f.put32(kCode + n * 4, kMsrVbarX0), n++;
    f.put32(kCode + n * 4, unmask ? kDaifclrAll : 0xd503201fu), n++; /* nop keeps DAIF masked */
    return n;
}

/* 1. EL1h: the parked slice resumes at WFI+4 and the wake IRQ records ELR = WFI+4. */
void test_wfi_irq_elr_el1h()
{
    Fixture f;
    unsigned n = lay_prologue(f);
    const uint64_t wfi = kCode + n * 4;
    f.put32(kCode + n * 4, kWfi), n++;
    f.put32(kCode + n * 4, kBranchSelf), n++;
    f.put32(kVec + 0x280, kMrsElrX1);
    f.put32(kVec + 0x284, kMrsSpsrX2);
    f.put32(kVec + 0x288, kHltSemihost);
    f.add_vcpu();

    int reason = -1;
    CHECK(f.run(32, &reason) == 0);
    CHECK(reason == 2); /* kSliceWfi */
    CHECK(f.regs.halted == 0);
    CHECK(f.regs.pc == wfi + 4); /* parked slice resumes after the completed wait */
    CHECK(f.regs.x[1] == 0);     /* no exception yet */

    xlt_engine_set_irq_level(f.engine, 0, 1);
    CHECK(f.run(32, &reason) == 0);
    CHECK(reason == 0); /* handler halted */
    CHECK(f.regs.x[1] == wfi + 4);     /* ELR = WFI + 4 (TCG trans_WFI) */
    CHECK((f.regs.x[2] & 0xfu) == 5u); /* SPSR mode EL1h */
    CHECK((f.regs.x[2] & 0x3c0u) == 0u);
    xlt_engine_set_irq_level(f.engine, 0, 0);
}

/* 2. The wfi-stress loop: every wake-up must advance x19; the handler lowers the line
 *    through a device write (the guest's EOI equivalent) so the next wait parks again. */
void test_wfi_loop_wakeups()
{
    Fixture f;
    unsigned n = lay_prologue(f);
    f.put32(kCode + n * 4, kMovzX19_8), n++;
    const uint64_t wfi = kCode + n * 4;
    f.put32(kCode + n * 4, kWfi), n++;
    f.put32(kCode + n * 4, kSubsX19_1), n++;
    f.put32(kCode + n * 4, kBneBack8), n++;
    f.put32(kCode + n * 4, kHltSemihost), n++;
    /* EL1h IRQ vector: record ELR/SPSR, count, acknowledge through the device, ERET. */
    f.put32(kVec + 0x280, kMrsElrX1);
    f.put32(kVec + 0x284, kMrsSpsrX2);
    f.put32(kVec + 0x288, kAddX20_1);
    f.put32(kVec + 0x28c, kMovzX3Mailbox);
    f.put32(kVec + 0x290, kStrWzrX3);
    f.put32(kVec + 0x294, kEret);
    f.add_vcpu();

    int reason = -1;
    for (int i = 0; i < 64 && f.regs.halted == 0; i++) {
        CHECK(f.run(200, &reason) == 0);
        if (reason == 2) /* parked at the WFI: host raises the line for the next slice */
            xlt_engine_set_irq_level(f.engine, 0, 1);
    }
    CHECK(f.regs.halted == 1);
    CHECK(f.regs.x[19] == 0); /* all 8 waits completed */
    CHECK(f.regs.x[20] == 8); /* 8 IRQs taken, one per wake-up */
    CHECK(g_mail_writes == 8);
    CHECK(f.regs.x[1] == wfi + 4); /* every wake recorded ELR = WFI + 4 */
    CHECK((f.regs.x[2] & 0xfu) == 5u);
    xlt_engine_set_irq_level(f.engine, 0, 0);
}

/* 3. EL1t (SPSel=0): the wake IRQ enters through VBAR+0x080 with ELR = WFI + 4. */
void test_wfi_irq_elr_el1t()
{
    Fixture f;
    unsigned n = lay_prologue(f);
    f.put32(kCode + n * 4, kMsrSpsel0), n++;
    const uint64_t wfi = kCode + n * 4;
    f.put32(kCode + n * 4, kWfi), n++;
    f.put32(kCode + n * 4, kBranchSelf), n++;
    /* EL1t IRQ vector. */
    f.put32(kVec + 0x080, kMrsElrX1);
    f.put32(kVec + 0x084, kMrsSpsrX2);
    f.put32(kVec + 0x088, kHltSemihost);
    f.add_vcpu();

    int reason = -1;
    CHECK(f.run(32, &reason) == 0);
    CHECK(reason == 2);
    CHECK(f.regs.pc == wfi + 4);

    xlt_engine_set_irq_level(f.engine, 0, 1);
    CHECK(f.run(32, &reason) == 0);
    CHECK(reason == 0);
    CHECK(f.regs.x[1] == wfi + 4);     /* ELR = WFI + 4, taken through +0x080 */
    CHECK((f.regs.x[2] & 0xfu) == 4u); /* SPSR: EL1t */
    CHECK((f.regs.x[2] & 0x3c0u) == 0u);
    xlt_engine_set_irq_level(f.engine, 0, 0);
}

/* 4. A masked line wakes the WFI (no exception) and the guest continues at WFI + 4. */
void test_wfi_masked_wake_continues()
{
    Fixture f;
    unsigned n = lay_prologue(f, false); /* DAIF stays masked after reset */
    const uint64_t wfi = kCode + n * 4;
    f.put32(kCode + n * 4, kWfi), n++;
    f.put32(kCode + n * 4, kMrsElrX1), n++;
    f.put32(kCode + n * 4, kMrsSpsrX2), n++;
    f.put32(kCode + n * 4, kAddX20_1), n++; /* marker: the post-WFI code ran */
    f.put32(kCode + n * 4, kHltSemihost), n++;
    f.put32(kVec + 0x280, kHltSemihost); /* must not be entered */
    f.add_vcpu();

    int reason = -1;
    CHECK(f.run(32, &reason) == 0);
    CHECK(reason == 2);
    CHECK(f.regs.pc == wfi + 4);
    CHECK(f.regs.x[1] == 0);

    xlt_engine_set_irq_level(f.engine, 0, 1);
    CHECK(f.run(32, &reason) == 0);
    CHECK(reason == 0); /* post-WFI code halted; no vector entry */
    CHECK(f.regs.x[1] == 0); /* ELR_EL1 untouched */
    CHECK(f.regs.x[2] == 0); /* SPSR_EL1 untouched */
    CHECK(f.regs.x[20] == 1); /* the post-WFI code ran (marker) */
    xlt_engine_set_irq_level(f.engine, 0, 0);
}

/* 5. WFE is a yield whose PC already points past the instruction: ELR = WFE + 4. */
void test_wfe_irq_elr()
{
    Fixture f;
    unsigned n = lay_prologue(f);
    const uint64_t wfe = kCode + n * 4;
    f.put32(kCode + n * 4, kWfe), n++;
    f.put32(kCode + n * 4, kBranchSelf), n++;
    f.put32(kVec + 0x280, kMrsElrX1);
    f.put32(kVec + 0x284, kHltSemihost);
    f.add_vcpu();

    int reason = -1;
    CHECK(f.run(32, &reason) == 0);
    CHECK(reason == 4); /* kSliceWfe */
    CHECK(f.regs.halted == 0);
    CHECK(f.regs.pc == wfe + 4);

    xlt_engine_set_irq_level(f.engine, 0, 1);
    CHECK(f.run(32, &reason) == 0);
    CHECK(reason == 0);
    CHECK(f.regs.x[1] == wfe + 4); /* ELR = WFE + 4 */
    xlt_engine_set_irq_level(f.engine, 0, 0);
}

} // namespace

int main()
{
    test_wfi_irq_elr_el1h();
    test_wfi_loop_wakeups();
    test_wfi_irq_elr_el1t();
    test_wfi_masked_wake_continues();
    test_wfe_irq_elr();
    std::printf("p2_wfi_elr_test: %s (%d checks, %d failures)\n",
                g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
