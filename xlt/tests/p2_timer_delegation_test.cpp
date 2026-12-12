// SPDX-License-Identifier: MIT
/*
 * p2_timer_delegation_test.cpp — M1.5f: architected generic-timer host delegation.
 *
 * Under the QEMU accelerator the ARM gt_timer is what raises PPI27, and it only arms when its
 * cpreg write handlers see the guest's CNTV_CTL/CNTV_CVAL. An engine that answers those from
 * its local CNT* model shadows them: the guest waits on a deadline that the host never learns
 * about. These tests pin the contract:
 *   - a handled access never touches the local model (host single-write, no shadow);
 *   - a declined access keeps the local model bit-identical to a callback-less host;
 *   - the delegated counter is the host's, not the engine's zero-based one (one time base,
 *     so a guest CVAL means the same instant to the host's gt_timer);
 *   - TVAL is passed through as the raw signed delta for the host to convert;
 *   - CNTVOFF_EL2 shifts the local virtual counter and round-trips;
 *   - CNTHP_* is reported as not modelled instead of silently reading zero;
 *   - the public C ABI carries the callbacks to a JIT guest.
 */
#include "libxlt_c.h"
#include "p2.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace xlt;

namespace
{

int failures = 0;
int checks = 0;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(condition)) {                                                                        \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);              \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kSpEl1 = 0x40081000ULL;

/* QEMU publishes 24 MHz for the arm generic timer; the engine's standalone model is 62.5 MHz,
 * so a delegated CNTFRQ read is an unambiguous marker of who answered. */
constexpr uint64_t kHostHz = 24000000ULL;

uint8_t *g_ram = nullptr;

void put32(uint64_t addr, uint32_t word)
{
    std::memcpy(g_ram + (addr - kRamBase), &word, 4);
}

uint64_t read_mem(void *, uint64_t addr, unsigned size)
{
    uint64_t value = 0;
    if (addr < kRamBase || addr + size > kRamBase + kRamSize || size > 8) {
        return 0;
    }
    std::memcpy(&value, g_ram + (addr - kRamBase), size);
    return value;
}

void write_mem(void *, uint64_t addr, uint64_t value, unsigned size)
{
    if (addr < kRamBase || addr + size > kRamBase + kRamSize || size > 8) {
        return;
    }
    std::memcpy(g_ram + (addr - kRamBase), &value, size);
}

void fatal(void *, const char *message, int)
{
    std::fprintf(stderr, "p2_timer_delegation_test: fatal: %s\n", message);
    std::abort();
}

/* A tiny stand-in for QEMU's gt_timer: one free-running counter, the three virtual timer
 * registers and CNTVOFF_EL2. Every access is recorded so the tests can prove what reached it. */
struct HostTimer {
    uint64_t counter = 0;
    uint64_t cntfrq = kHostHz;
    uint64_t cntvoff = 0;
    uint64_t ctl = 0;
    uint64_t cval = 0;
    uint64_t tval_last = 0;
    bool handle_reads = true;
    bool handle_writes = true;
    unsigned reads = 0;
    unsigned writes = 0;
    uint32_t last_read_reg = 0;
    uint32_t last_write_reg = 0;
    uint64_t last_write_value = 0;
};

bool host_timer_read(void *opaque, uint32_t reg, uint64_t *value)
{
    auto *t = static_cast<HostTimer *>(opaque);
    t->reads++;
    t->last_read_reg = reg;
    if (!t->handle_reads) {
        return false;
    }
    switch (reg) {
    case 0xdf00: /* CNTFRQ_EL0 */
        *value = t->cntfrq;
        return true;
    case 0xdf01: /* CNTPCT_EL0 */
        *value = t->counter;
        return true;
    case 0xdf02: /* CNTVCT_EL0: the host applies CNTVOFF itself */
        *value = t->counter - t->cntvoff;
        return true;
    case 0xe700: /* CNTVOFF_EL2 */
        *value = t->cntvoff;
        return true;
    case 0xdf19: { /* CNTV_CTL_EL0: ISTATUS comes from the host deadline */
        uint64_t ctl = t->ctl;
        if ((ctl & 1u) != 0 && (ctl & 2u) == 0 && (t->counter - t->cntvoff) >= t->cval) {
            ctl |= 4u;
        } else {
            ctl &= ~4u;
        }
        *value = ctl;
        return true;
    }
    case 0xdf1a: /* CNTV_CVAL_EL0 */
        *value = t->cval;
        return true;
    case 0xdf18: /* CNTV_TVAL_EL0: signed delta against the host counter */
        *value = static_cast<uint32_t>(
            static_cast<int32_t>(static_cast<int64_t>(t->cval - (t->counter - t->cntvoff))));
        return true;
    default:
        *value = 0;
        return true;
    }
}

bool host_timer_write(void *opaque, uint32_t reg, uint64_t value)
{
    auto *t = static_cast<HostTimer *>(opaque);
    t->writes++;
    t->last_write_reg = reg;
    t->last_write_value = value;
    if (!t->handle_writes) {
        return false;
    }
    switch (reg) {
    case 0xe700: /* CNTVOFF_EL2 */
        t->cntvoff = value;
        return true;
    case 0xdf19: /* CNTV_CTL_EL0 */
        t->ctl = value & 7u;
        return true;
    case 0xdf1a: /* CNTV_CVAL_EL0 */
        t->cval = value;
        return true;
    case 0xdf18: /* CNTV_TVAL_EL0: the host converts the raw delta itself */
        t->tval_last = value;
        t->cval = (t->counter - t->cntvoff) +
                  static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(value)));
        return true;
    default:
        return true;
    }
}

int host_timer_read_c(void *opaque, uint32_t reg, uint64_t *value)
{
    return host_timer_read(opaque, reg, value) ? 1 : 0;
}

int host_timer_write_c(void *opaque, uint32_t reg, uint64_t value)
{
    return host_timer_write(opaque, reg, value) ? 1 : 0;
}

HostOps make_ops()
{
    HostOps ops;
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;
    return ops;
}

xlt_host_ops make_c_ops()
{
    xlt_host_ops ops{};
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;
    return ops;
}

uint32_t enc_msr(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5100000u | ((op0 & 1u) << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}

uint32_t enc_mrs(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5300000u | ((op0 & 1u) << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}

/* The host's value wins over the engine's model: 24 MHz, not the 62.5 MHz fallback. */
void test_delegated_read_wins()
{
    HostTimer host;
    HostOps ops = make_ops();
    ops.timer_read = host_timer_read;
    ops.timer_write = host_timer_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xdf00, &value)); /* CNTFRQ_EL0 */
    CHECK(value == kHostHz);
    CHECK(host.reads == 1);
    CHECK(host.last_read_reg == 0xdf00);

    /* CNTPCT_EL0/CNTVCT_EL0 come from the host counter, not the engine's zero-based clock. */
    host.counter = 0x1234;
    CHECK(engine.sysreg_read(0xdf01, &value));
    CHECK(value == 0x1234); /* absolutely no zero-base subtraction */
    host.counter = 0x5678;
    CHECK(engine.sysreg_read(0xdf02, &value));
    CHECK(value == 0x5678);
    CHECK(host.reads >= 3);
}

/* A delegated write never reaches the local model: switching the callbacks off afterwards
 * shows CNTV_CTL/CNTV_CVAL still at reset. */
void test_delegated_write_skips_local()
{
    HostTimer host;
    HostOps ops = make_ops();
    ops.timer_read = host_timer_read;
    ops.timer_write = host_timer_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    CHECK(engine.sysreg_write(0xdf19, 0x3)); /* CNTV_CTL: ENABLE|IMASK */
    CHECK(engine.sysreg_write(0xdf1a, 0xdeadbeef)); /* CNTV_CVAL */
    CHECK(host.writes == 2);
    CHECK(host.last_write_reg == 0xdf1a);
    CHECK(host.last_write_value == 0xdeadbeef);
    CHECK(host.ctl == 0x3);
    CHECK(host.cval == 0xdeadbeef);

    /* Drop the delegation: the local model must still be at reset (it was never written). */
    ops.timer_read = nullptr;
    ops.timer_write = nullptr;
    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xdf19, &value));
    CHECK((value & 3u) == 0);
    CHECK(engine.sysreg_read(0xdf1a, &value));
    CHECK(value == 0);
}

/* TVAL is a raw signed delta: the host's own counter converts it, which is what keeps a
 * delegated CVAL free of the engine's zero-base bias. */
void test_tval_is_raw_delta()
{
    HostTimer host;
    host.counter = 0x10000;
    HostOps ops = make_ops();
    ops.timer_read = host_timer_read;
    ops.timer_write = host_timer_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    CHECK(engine.sysreg_write(0xdf18, 1000)); /* CNTV_TVAL_EL0 */
    CHECK(host.tval_last == 1000);
    CHECK(host.cval == 0x10000 + 1000);
    /* And the engine computed nothing locally. */
    ops.timer_read = nullptr;
    ops.timer_write = nullptr;
    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xdf1a, &value));
    CHECK(value == 0);
}

/* CNTVOFF_EL2: delegated -> host owns it; local -> shifts the virtual counter only. */
void test_cntvoff()
{
    HostTimer host;
    HostOps ops = make_ops();
    ops.timer_read = host_timer_read;
    ops.timer_write = host_timer_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    CHECK(engine.sysreg_write(0xe700, 0x100));
    CHECK(host.cntvoff == 0x100);
    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xe700, &value));
    CHECK(value == 0x100);
    host.counter = 0x500;
    CHECK(engine.sysreg_read(0xdf02, &value));
    CHECK(value == 0x400); /* the host applied the offset */

    /* Local model: CNTVCT = physical - CNTVOFF, and the physical counter is untouched. */
    HostOps local = make_ops();
    CpuRegs lregs{};
    lregs.pc = 0x40080000ULL;
    lregs.sp = kSpEl1;
    P2Engine lens(&local, &lregs);
    CHECK(lens.sysreg_write(0xe700, 0x40));
    CHECK(lens.sysreg_read(0xe700, &value));
    CHECK(value == 0x40);
    uint64_t p = 0, v = 0;
    CHECK(lens.sysreg_read(0xdf01, &p));
    CHECK(lens.sysreg_read(0xdf02, &v));
    /* The two reads are not simultaneous: the virtual counter is exactly the physical one
     * minus the offset, plus whatever ticks elapsed between the two MRS instructions. */
    CHECK(v + 0x40 >= p);
    CHECK(v + 0x40 - p < 62500000ULL);
}

/* A declining callback keeps the local model bit-identical to a callback-less host. */
void test_declined_write_keeps_local_model()
{
    HostTimer host;
    host.handle_writes = false;
    host.handle_reads = false;
    HostOps ops = make_ops();
    ops.timer_read = host_timer_read;
    ops.timer_write = host_timer_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    CHECK(engine.sysreg_write(0xdf19, 3));      /* CNTV_CTL: ENABLE|IMASK */
    CHECK(engine.sysreg_write(0xdf1a, 0x4000)); /* CNTV_CVAL */
    CHECK(host.writes == 2);                    /* the host saw both and declined */

    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xdf19, &value));
    CHECK((value & 3u) == 3u); /* the local model took the write */
    CHECK(engine.sysreg_read(0xdf1a, &value));
    CHECK(value == 0x4000);
}

/* No callbacks at all: the standalone model is untouched (62.5 MHz, zero-based counter). */
void test_callback_absent_keeps_local()
{
    HostOps ops = make_ops();
    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    uint64_t freq = 0;
    CHECK(engine.sysreg_read(0xdf00, &freq));
    CHECK(freq == 62500000ULL);

    uint64_t first = 0, second = 0;
    CHECK(engine.sysreg_read(0xdf02, &first));
    CHECK(engine.sysreg_read(0xdf02, &second));
    CHECK(second >= first);
    CHECK(first < (1ULL << 40)); /* near the engine's base, not the host's uptime */

    CHECK(engine.sysreg_write(0xdf1a, 0x800000000ULL));
    uint64_t cval = 0;
    CHECK(engine.sysreg_read(0xdf1a, &cval));
    CHECK(cval == 0x800000000ULL);
}

/* CNTHP_* is not modelled: the engine declines so the host's generic sysreg fallback answers,
 * and no timer state (local or delegated) is touched. */
void test_cnthp_declined()
{
    HostTimer host;
    HostOps ops = make_ops();
    ops.timer_read = host_timer_read;
    ops.timer_write = host_timer_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    uint64_t value = 0;
    CHECK(!engine.sysreg_read(0xf711, &value)); /* CNTHP_CTL_EL2 */
    CHECK(host.reads == 0);                     /* not delegated to the timer callbacks */
    CHECK(!engine.sysreg_read(0xf712, &value)); /* CNTHP_CVAL_EL2 */
    CHECK(!engine.sysreg_write(0xf711, 1));
    CHECK(host.writes == 0);
    CHECK(engine.sysreg_read(0xdf19, &value));
    CHECK((value & 3u) == 0);
}

/* The C ABI reaches a JIT guest: the guest's MSR/MRS of the timer registers goes to the host,
 * and a local timer deadline is never armed behind the host's back. */
void test_c_abi_delegation()
{
    constexpr uint64_t kGuest = 0x40080200ULL;
    /* movz x0, #1 ; msr cntv_ctl_el0, x0 ; movz x0, #0x1000 ; msr cntv_cval_el0, x0 ;
     * mrs x1, cntfrq_el0 ; b . */
    put32(kGuest + 0, 0xd2800020u);
    put32(kGuest + 4, enc_msr(3, 3, 14, 3, 1, 0));
    put32(kGuest + 8, 0xd2820000u);
    put32(kGuest + 12, enc_msr(3, 3, 14, 3, 2, 0));
    put32(kGuest + 16, enc_mrs(3, 3, 14, 0, 0, 1));
    put32(kGuest + 20, 0x14000000u);

    HostTimer host;
    xlt_host_ops cops = make_c_ops();
    cops.timer_read = host_timer_read_c;
    cops.timer_write = host_timer_write_c;
    cops.opaque = &host;

    xlt_engine *engine = xlt_engine_create(&cops);
    CHECK(engine != nullptr);
    if (engine == nullptr) {
        return;
    }
    char error[256] = {};
    CHECK(xlt_engine_init(engine, error, sizeof(error)) == 0);

    xlt_cpu_regs regs{};
    regs.pc = kGuest;
    regs.sp = kSpEl1;
    CHECK(xlt_engine_add_vcpu(engine, &regs) == 0);
    int reason = -1;
    CHECK(xlt_engine_run_vcpu(engine, 0, 16, &reason, error, sizeof(error)) == 0);
    CHECK(reason == 1); /* kSliceBudget: the guest spins on `b .` */

    CHECK(host.writes == 2);
    CHECK(host.ctl == 1);
    CHECK(host.cval == 0x1000);
    CHECK(regs.x[1] == kHostHz);
    xlt_engine_destroy(engine);
}

} // namespace

int main()
{
    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr) {
        std::fprintf(stderr, "p2_timer_delegation_test: calloc failed\n");
        return 1;
    }

    test_delegated_read_wins();
    test_delegated_write_skips_local();
    test_tval_is_raw_delta();
    test_cntvoff();
    test_declined_write_keeps_local_model();
    test_callback_absent_keeps_local();
    test_cnthp_declined();
    test_c_abi_delegation();

    std::free(g_ram);
    if (failures != 0) {
        std::fprintf(stderr, "p2_timer_delegation_test: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("p2_timer_delegation_test: %d checks passed\n", checks);
    return 0;
}
