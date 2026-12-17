// SPDX-License-Identifier: MIT
/*
 * p2_sep_vcpu2_irq_test.cpp — M1.32bk (t149): SEP vCPU2 external IRQ/FIQ and WFI wake.
 *
 * The SEProc runs as guest CPU 2 of the QEMU machine (vCPU index 2, MPIDR affinity 0), one
 * LibXlt engine per vCPU.  Under the accelerator the GIC is external: the host only drives
 * the level lines through xlt_engine_set_irq_level()/xlt_engine_kick(), so the SEP's timer
 * tick (PPI30 -> IRQ line) can only reach it if this engine-side path is sound:
 *   - a parked WFI slice ends with reason 2 (kSliceWfi) and the vCPU is not halted;
 *   - the wake after the IRQ line is raised takes the exception at the block boundary and
 *     vectors through VBAR_EL1 + 0x280 (EL1h IRQ) / +0x300 (EL1h FIQ);
 *   - a masked line wakes the WFI but must not be delivered as an exception;
 *   - the logical identity (index 2 for routing, MPIDR affinity 0) stays what the SEP sees.
 *
 * The wake resumes at the WFI itself (M1.15: TCG re-executes only the wait), so an interrupt
 * taken on the wake slice records ELR_EL1 = WFI address.  TCG (trans_WFI advances env->pc by
 * 4 before helper) records WFI + 4; the impact is a re-executed WFI in the idle loop and no
 * missed wake, which the tests below pin rather than silently assume.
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
        g_checks++;                                                                                \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kCode = kRamBase + 0x200ULL;
constexpr uint64_t kVec = kRamBase + 0x84000ULL; /* 4 KiB aligned VBAR */
constexpr uint64_t kSpin = kCode + 0x10ULL;
constexpr uint64_t kWfiAddr = kCode + 0x10ULL;
constexpr uint64_t kSpEl1 = kRamBase + 0x81000ULL;

/* Encodings (aarch64-linux-gnu-as): */
constexpr uint32_t kMovzX0_4000 = 0xd2880000u;     /* movz x0, #0x4000 */
constexpr uint32_t kMovkX0_4008_16 = 0xf2a80100u;  /* movk x0, #0x4008, lsl #16 */
constexpr uint32_t kMsrVbarX0 = 0xd518c000u;       /* msr vbar_el1, x0 */
constexpr uint32_t kDaifclrAll = 0xd5034fffu;      /* msr daifclr, #0xf (D,A,I,F) */
constexpr uint32_t kWfiInsn = 0xd503207fu;          /* wfi */
constexpr uint32_t kEret = 0xd69f03e0u;            /* eret */
constexpr uint32_t kBranchSelf = 0x14000000u;      /* b . */
constexpr uint32_t kHltSemihost = 0xd45e0000u;     /* hlt #0xf000: semihost halt */
constexpr uint32_t kMrsElrX1 = 0xd5384021u;        /* mrs x1, elr_el1 */
constexpr uint32_t kMrsEsrX2 = 0xd5385202u;        /* mrs x2, esr_el1 */
constexpr uint32_t kMrsSpsrX2 = 0xd5384002u;       /* mrs x2, spsr_el1 */
constexpr uint32_t kMrsMpidrX3 = 0xd53800a3u;      /* mrs x3, mpidr_el1 */
constexpr uint32_t kMrsSpselX4 = 0xd5384204u;      /* mrs x4, spsel */

void halt_semihost(void *, xlt_cpu_regs *regs) { regs->halted = 1; }
uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_sep_vcpu2_irq_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

/* One engine = one guest vCPU, the way the accelerator runs the SEP: index 2 of 3 CPUs,
 * MPIDR affinity 0, external GIC (level lines only), unmasked IRQ unless the guest masks. */
struct SepEngine {
    std::vector<uint8_t> ram;
    xlt_ram_region region{};
    xlt_host_ops ops{};
    xlt_engine *engine = nullptr;
    xlt_cpu_regs regs{};

    SepEngine() : ram(kRamSize, 0)
    {
        region.base = kRamBase;
        region.size = kRamSize;
        region.host = ram.data();
        region.exec = 1;
        region.readonly = 0;
        ops.ram_regions = &region;
        ops.ram_region_count = 1;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.semihost = halt_semihost;
        ops.fatal = dummy_fatal;
        ops.external_gic = 1;
        ops.install_signal_handlers = 0;
        engine = xlt_engine_create(&ops);
        char buf[256] = {};
        if (engine == nullptr || xlt_engine_init(engine, buf, sizeof(buf)) != 0) {
            std::fprintf(stderr, "p2_sep_vcpu2_irq_test: engine init failed: %s\n", buf);
            std::exit(70);
        }
    }
    ~SepEngine()
    {
        if (engine != nullptr) {
            xlt_engine_destroy(engine);
        }
    }
    SepEngine(const SepEngine &) = delete;
    SepEngine &operator=(const SepEngine &) = delete;

    void put32(uint64_t pa, uint32_t w) { std::memcpy(ram.data() + (pa - kRamBase), &w, 4); }

    /* VBAR = kVec; unmask IRQ; wfi; spin.  Vector +0x280 records ELR/SPSR and halts. */
    void lay_wfi_guest(bool unmask_irq = true)
    {
        uint64_t pc = kCode;
        put32(pc, kMovzX0_4000);
        put32(pc + 4, kMovkX0_4008_16);
        put32(pc + 8, kMsrVbarX0);
        put32(pc + 12, unmask_irq ? kDaifclrAll : 0xd503201fu /* nop */);
        put32(pc + 16, kWfiInsn);
        put32(pc + 20, kBranchSelf);
        put32(kVec + 0x280, kMrsElrX1);
        put32(kVec + 0x284, kMrsSpsrX2);
        put32(kVec + 0x288, kHltSemihost);
        put32(kVec + 0x300, kMrsElrX1);
        put32(kVec + 0x304, kMrsSpsrX2);
        put32(kVec + 0x308, kHltSemihost);
    }

    /* VBAR = kVec; unmask IRQ; spin (no WFI).  Vector +0x280 records ELR/SPSR and halts. */
    void lay_spin_guest()
    {
        uint64_t pc = kCode;
        put32(pc, kMovzX0_4000);
        put32(pc + 4, kMovkX0_4008_16);
        put32(pc + 8, kMsrVbarX0);
        put32(pc + 12, kDaifclrAll);
        put32(pc + 16, kBranchSelf);
        put32(kVec + 0x280, kMrsElrX1);
        put32(kVec + 0x284, kMrsSpsrX2);
        put32(kVec + 0x288, kHltSemihost);
        put32(kVec + 0x300, kMrsElrX1);
        put32(kVec + 0x304, kMrsSpsrX2);
        put32(kVec + 0x308, kHltSemihost);
    }

    void add_sep_vcpu()
    {
        regs.pc = kCode;
        regs.sp = kSpEl1;
        regs.nzcv = 0x60000000u;
        xlt_engine_set_vcpu_index(engine, 2, 3);
        xlt_engine_set_mpidr_affinity(engine, 0);
        CHECK(xlt_engine_add_vcpu(engine, &regs) == 0);
    }

    int run(unsigned budget, int *reason)
    {
        char buf[256] = {};
        *reason = -1;
        return xlt_engine_run_vcpu(engine, 0, budget, reason, buf, sizeof(buf));
    }
};

/* The SEP identity: logical index 2 (routing) while MPIDR_EL1 reports affinity 0. */
void test_vcpu2_identity()
{
    SepEngine e;
    uint64_t pc = kCode;
    e.put32(pc, kMrsMpidrX3);
    e.put32(pc + 4, kHltSemihost);
    e.add_sep_vcpu();
    int reason = -1;
    CHECK(e.run(16, &reason) == 0);
    CHECK(reason == 0); /* kSliceHalted: semihost halt */
    CHECK(e.regs.x[3] == 0x80000000ULL); /* affinity 0, bit31 set */
}

/* External IRQ line raised while the SEP spins: taken at the block boundary through the
 * EL1h IRQ vector with ELR/SPSR of the interrupted context. */
void test_vcpu2_irq_vector()
{
    SepEngine e;
    e.lay_spin_guest();
    e.add_sep_vcpu();

    int reason = -1;
    CHECK(e.run(32, &reason) == 0);
    CHECK(reason == 1); /* kSliceBudget: spinning */
    CHECK(e.regs.pc == kSpin);

    xlt_engine_set_irq_level(e.engine, 0, 1); /* host raises IRQ */
    CHECK(e.run(32, &reason) == 0);
    CHECK(reason == 0); /* the handler halts */
    CHECK(e.regs.x[1] == kSpin);              /* ELR_EL1 = interrupted PC */
    CHECK((e.regs.x[2] & 0xfu) == 0x5u);      /* SPSR_EL1 mode EL1h */
    CHECK((e.regs.x[2] & 0x3c0u) == 0);       /* pre-exception DAIF clear */
    CHECK((e.regs.x[2] & 0xf0000000u) == 0x60000000u); /* NZCV carried */
    xlt_engine_set_irq_level(e.engine, 0, 0);
}

/* WFI parks the SEP (reason 2, not halted); raising the IRQ line wakes it and the exception
 * is taken on the wake slice.  ELR_EL1 is the WFI address (engine re-executes the wait). */
void test_vcpu2_wfi_irq_wake()
{
    SepEngine e;
    e.lay_wfi_guest(true);
    e.add_sep_vcpu();

    int reason = -1;
    CHECK(e.run(32, &reason) == 0);
    CHECK(reason == 2);        /* kSliceWfi */
    CHECK(e.regs.halted == 0); /* parked, not dead */
    CHECK(e.regs.pc == kWfiAddr);  /* parked on the wait */

    xlt_engine_set_irq_level(e.engine, 0, 1);
    CHECK(e.run(32, &reason) == 0);
    CHECK(reason == 0);    /* handler halted */
    CHECK(e.regs.x[1] == kWfiAddr); /* ELR_EL1 = WFI (see header note: TCG records WFI+4) */
    CHECK((e.regs.x[2] & 0xfu) == 0x5u); /* SPSR_EL1 mode EL1h */
    CHECK((e.regs.x[2] & 0x3c0u) == 0);  /* pre-exception DAIF clear */
    CHECK((e.regs.x[2] & 0xf0000000u) == 0x60000000u);
    xlt_engine_set_irq_level(e.engine, 0, 0);
}

/* FIQ on the same parked WFI: taken through the EL1h FIQ vector (+0x300). */
void test_vcpu2_wfi_fiq_wake()
{
    SepEngine e;
    e.lay_wfi_guest(true);
    e.add_sep_vcpu();

    int reason = -1;
    CHECK(e.run(32, &reason) == 0);
    CHECK(reason == 2);
    CHECK(e.regs.pc == kWfiAddr);

    xlt_engine_set_irq_level(e.engine, 1, 1); /* FIQ */
    CHECK(e.run(32, &reason) == 0);
    CHECK(reason == 0);
    CHECK(e.regs.x[1] == kWfiAddr);
    CHECK((e.regs.x[2] & 0xfu) == 0x5u);
    CHECK((e.regs.x[2] & 0x3c0u) == 0);
    xlt_engine_set_irq_level(e.engine, 1, 0);
}

/* A masked line (PSTATE.I=1) wakes the WFI without taking an exception: the guest continues
 * at WFI+4 and ELR_EL1 keeps its reset value (no vector was entered). */
void test_vcpu2_wfi_masked_wake()
{
    SepEngine e;
    e.lay_wfi_guest(false); /* DAIF stays masked after reset */
    /* WFI + 4 (kCode+20) must run the "after WFI" marker instead of spinning: record it. */
    e.put32(kCode + 20, kMrsElrX1);
    e.put32(kCode + 24, kMrsSpsrX2);
    e.put32(kCode + 28, kHltSemihost);
    e.add_sep_vcpu();

    int reason = -1;
    CHECK(e.run(32, &reason) == 0);
    CHECK(reason == 2); /* parked at the WFI (masked line not yet high) */
    CHECK(e.regs.pc == kWfiAddr);

    xlt_engine_set_irq_level(e.engine, 0, 1);
    CHECK(e.run(32, &reason) == 0);
    CHECK(reason == 0); /* the post-WFI code halted; no vector entry */
    CHECK(e.regs.x[1] == 0); /* ELR_EL1 untouched: no exception was taken */
    CHECK(e.regs.x[2] == 0); /* SPSR_EL1 untouched */
    xlt_engine_set_irq_level(e.engine, 0, 0);
}

} // namespace

int main()
{
    test_vcpu2_identity();
    test_vcpu2_irq_vector();
    test_vcpu2_wfi_irq_wake();
    test_vcpu2_wfi_fiq_wake();
    test_vcpu2_wfi_masked_wake();

    if (g_failures != 0) {
        std::fprintf(stderr, "p2_sep_vcpu2_irq_test: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("p2_sep_vcpu2_irq_test: %d checks passed\n", g_checks);
    return 0;
}
