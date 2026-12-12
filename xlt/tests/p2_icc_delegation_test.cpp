// SPDX-License-Identifier: MIT
/*
 * p2_icc_delegation_test.cpp — M1.5f: GICv3 CPU-interface (ICC_*) host delegation.
 *
 * Under `external_gic` QEMU owns the interrupt controller, and its cpreg write handlers are
 * what let gicv3 assert the parent IRQ line.  An engine that answers ICC_* from its local
 * model shadows those handlers, so PMR/IGRPEN1 stay at their reset values and the IRQ never
 * fires.  These tests pin the contract:
 *   - a host callback that handles an access wins over the local GIC model (reads and writes);
 *   - a callback that declines leaves the engine's model untouched (standalone hosts are
 *     bit-identical);
 *   - every ICC register the engine models can be delegated, in particular IAR/EOIR pairing
 *     and the SGI1R encoding;
 *   - the public C ABI carries the callbacks to a JIT/interpreter guest, so QEMU can attach
 *     them without touching the engine.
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
    std::fprintf(stderr, "p2_icc_delegation_test: fatal: %s\n", message);
    std::abort();
}

/* The ICC registers the engine models, i.e. the ones gicv3_cpuif_reginfo[] exposes and the
 * local switch in p2.cpp answers. */
constexpr uint32_t kIccRegs[] = {
    0xc230, /* ICC_PMR_EL1 */
    0xc640, /* ICC_IAR0_EL1 */
    0xc641, /* ICC_EOIR0_EL1 */
    0xc642, /* ICC_HPPIR0_EL1 */
    0xc643, /* ICC_BPR0_EL1 */
    0xc644, 0xc645, 0xc646, 0xc647, /* ICC_AP0R0..3_EL1 */
    0xc648, 0xc649, 0xc64a, 0xc64b, /* ICC_AP1R0..3_EL1 */
    0xc659, /* ICC_DIR_EL1 */
    0xc65b, /* ICC_RPR_EL1 */
    0xc65d, /* ICC_SGI1R_EL1 */
    0xc65e, /* ICC_ASGI1R_EL1 */
    0xc65f, /* ICC_SGI0R_EL1 */
    0xc660, /* ICC_IAR1_EL1 */
    0xc661, /* ICC_EOIR1_EL1 */
    0xc662, /* ICC_HPPIR1_EL1 */
    0xc663, /* ICC_BPR1_EL1 */
    0xc664, /* ICC_CTLR_EL1 */
    0xc665, /* ICC_SRE_EL1 */
    0xc666, /* ICC_IGRPEN0_EL1 */
    0xc667, /* ICC_IGRPEN1_EL1 */
};

struct HostModel {
    /* Which values the fake GIC answers with; unset registers return 0. */
    uint64_t read_value = 0;
    bool handle_reads = true;
    bool handle_writes = true;
    unsigned reads = 0;
    unsigned writes = 0;
    uint32_t last_read_reg = 0;
    uint32_t last_write_reg = 0;
    uint64_t last_write_value = 0;

    /* IAR/EOIR pairing. */
    uint64_t pending_intid = 0x3ff;
    uint64_t eoi_intid = 0xffff;
};

bool host_icc_read(void *opaque, uint32_t reg, uint64_t *value)
{
    auto *host = static_cast<HostModel *>(opaque);
    host->reads++;
    host->last_read_reg = reg;
    if (!host->handle_reads) {
        return false;
    }
    switch (reg) {
    case 0xc660: /* ICC_IAR1_EL1: acknowledge the pending interrupt */
        *value = host->pending_intid;
        host->pending_intid = 0x3ff;
        return true;
    case 0xc662: /* ICC_HPPIR1_EL1 */
        *value = host->pending_intid;
        return true;
    default:
        *value = host->read_value;
        return true;
    }
}

bool host_icc_write(void *opaque, uint32_t reg, uint64_t value)
{
    auto *host = static_cast<HostModel *>(opaque);
    host->writes++;
    host->last_write_reg = reg;
    host->last_write_value = value;
    if (!host->handle_writes) {
        return false;
    }
    if (reg == 0xc661) { /* ICC_EOIR1_EL1 */
        host->eoi_intid = value;
    }
    return true;
}

/* The C ABI uses int-returning callbacks; 1 = handled. */
int host_icc_read_c(void *opaque, uint32_t reg, uint64_t *value)
{
    return host_icc_read(opaque, reg, value) ? 1 : 0;
}

int host_icc_write_c(void *opaque, uint32_t reg, uint64_t value)
{
    return host_icc_write(opaque, reg, value) ? 1 : 0;
}

HostOps make_ops(bool external_gic)
{
    HostOps ops;
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;
    ops.external_gic = external_gic;
    return ops;
}

xlt_host_ops make_c_ops(bool external_gic)
{
    xlt_host_ops ops{};
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;
    ops.external_gic = external_gic ? 1 : 0;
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

/* A delegated read wins over the local model: the engine never answers from its own state. */
void test_delegated_read_wins()
{
    HostModel host;
    host.read_value = 0xa5a5;
    HostOps ops = make_ops(true);
    ops.icc_read = host_icc_read;
    ops.icc_write = host_icc_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xc230, &value));
    CHECK(value == 0xa5a5);
    CHECK(host.reads == 1);
    CHECK(host.last_read_reg == 0xc230);

    /* Non-ICC system registers are not delegated. */
    const unsigned before = host.reads;
    CHECK(engine.sysreg_read(0xc080, &value)); /* SCTLR_EL1 */
    CHECK(host.reads == before);
}

/* A delegated write never reaches the local GIC: after the engine is switched back to its
 * internal model the shadow state is still at reset. */
void test_delegated_write_skips_local()
{
    HostModel host;
    HostOps ops = make_ops(true);
    ops.icc_read = host_icc_read;
    ops.icc_write = host_icc_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    CHECK(engine.sysreg_write(0xc667, 1));    /* ICC_IGRPEN1_EL1 */
    CHECK(engine.sysreg_write(0xc230, 0xf0)); /* ICC_PMR_EL1 */
    CHECK(host.writes == 2);
    CHECK(host.last_write_reg == 0xc230);
    CHECK(host.last_write_value == 0xf0);

    /* Drop the delegation: the internal model answers, showing the writes above did not
     * leak into it (both registers keep their reset values). */
    const HostOps *ops_ptr = &ops;
    ops.icc_read = nullptr;
    ops.icc_write = nullptr;
    ops.external_gic = false;
    (void)ops_ptr;

    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xc667, &value));
    CHECK(value == 0);
    CHECK(engine.sysreg_read(0xc230, &value));
    CHECK(value == 0);
}

/* A callback that declines keeps the engine's local model, bit-identical to a host without
 * ICC callbacks. */
void test_declined_write_keeps_local_model()
{
    HostModel host;
    host.handle_writes = false;
    host.handle_reads = false;
    HostOps ops = make_ops(false);
    ops.icc_read = host_icc_read;
    ops.icc_write = host_icc_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    CHECK(engine.sysreg_write(0xc230, 0xf0));
    CHECK(engine.sysreg_write(0xc667, 1));
    CHECK(host.writes == 2); /* the host saw both and declined */

    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xc230, &value));
    CHECK(value == 0xf0); /* the internal model wrote it after the decline */
    CHECK(engine.sysreg_read(0xc667, &value));
    CHECK(value == 1);
}

/* IAR/EOIR pairing stays with the host GIC: acknowledging and EOI-ing go through the
 * callbacks, not the local pending list. */
void test_iar_eoir_pairing_via_host()
{
    HostModel host;
    host.pending_intid = 0x21;
    HostOps ops = make_ops(true);
    ops.icc_read = host_icc_read;
    ops.icc_write = host_icc_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xc660, &value)); /* ICC_IAR1_EL1 */
    CHECK(value == 0x21u);
    CHECK(engine.sysreg_write(0xc661, 0x21)); /* ICC_EOIR1_EL1 */
    CHECK(host.eoi_intid == 0x21u);
    CHECK(engine.sysreg_read(0xc662, &value)); /* spurious after the host acked it */
    CHECK(value == 0x3ffu);

    /* The internal pending list never saw INTID 0x21. */
    ops.icc_read = nullptr;
    ops.icc_write = nullptr;
    ops.external_gic = false;
    CHECK(engine.sysreg_read(0xc660, &value));
    CHECK(value == 0x3ffu);
}

/* SGI1R reaches the host with its architectural encoding intact. */
void test_sgi_encoding_delegated()
{
    HostModel host;
    HostOps ops = make_ops(true);
    ops.icc_read = host_icc_read;
    ops.icc_write = host_icc_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    const uint64_t sgi = (1ull << 44) /* RS */ | (5ull << 24) /* IntID */ | 0x3ull /* targets */;
    CHECK(engine.sysreg_write(0xc65d, sgi)); /* ICC_SGI1R_EL1 */
    CHECK(host.last_write_reg == 0xc65d);
    CHECK(host.last_write_value == sgi);
}

/* Every modelled ICC register can be delegated; a host that handles all of them sees them
 * all, in both directions. */
void test_register_coverage()
{
    HostModel host;
    HostOps ops = make_ops(true);
    ops.icc_read = host_icc_read;
    ops.icc_write = host_icc_write;
    ops.opaque = &host;

    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    unsigned expected = 0;
    for (uint32_t reg : kIccRegs) {
        uint64_t value = 0;
        host.read_value = 0x1000ull + reg;
        host.pending_intid = 0x1000ull + reg; /* IAR1 answers with the pending INTID */
        CHECK(engine.sysreg_read(reg, &value));
        CHECK(value == 0x1000ull + reg);
        CHECK(host.last_read_reg == reg);
        CHECK(engine.sysreg_write(reg, 0x55));
        CHECK(host.last_write_reg == reg);
        expected += 2;
    }
    CHECK(host.reads == expected / 2);
    CHECK(host.writes == expected / 2);
}

/* Without callbacks the internal model is untouched (the standalone hosts keep it). */
void test_internal_mode_unchanged()
{
    HostOps ops = make_ops(false);
    CpuRegs regs{};
    regs.pc = 0x40080000ULL;
    regs.sp = kSpEl1;
    P2Engine engine(&ops, &regs);

    CHECK(engine.sysreg_write(0xc230, 0xf0));
    CHECK(engine.sysreg_write(0xc667, 1));
    uint64_t value = 0;
    CHECK(engine.sysreg_read(0xc230, &value));
    CHECK(value == 0xf0);
    CHECK(engine.sysreg_read(0xc667, &value));
    CHECK(value == 1);
    /* Nothing pending: IAR reports the spurious INTID. */
    CHECK(engine.sysreg_read(0xc660, &value));
    CHECK(value == 0x3ff);
}

/* The C ABI QEMU links: the callbacks run for guest instructions (JIT or interpreter), so a
 * PMR write followed by a read round-trips through the host GIC. */
void test_c_abi_delegation()
{
    constexpr uint64_t kGuest = 0x40080200ULL;
    /* movz x0, #0xf0; msr icc_pmr_el1, x0; mrs x1, icc_pmr_el1; b . */
    put32(kGuest + 0, 0xd2800000u | (0xf0u << 5));
    put32(kGuest + 4, enc_msr(3, 0, 4, 6, 0, 0));
    put32(kGuest + 8, enc_mrs(3, 0, 4, 6, 0, 1));
    put32(kGuest + 12, 0x14000000u);

    HostModel host;
    host.read_value = 0xf0;
    xlt_host_ops cops = make_c_ops(true);
    cops.icc_read = host_icc_read_c;
    cops.icc_write = host_icc_write_c;
    cops.opaque = &host;

    xlt_engine *engine = xlt_engine_create(&cops);
    CHECK(engine != nullptr);
    char error[256] = {};
    CHECK(xlt_engine_init(engine, error, sizeof(error)) == 0);

    xlt_cpu_regs regs{};
    regs.pc = kGuest;
    regs.sp = kSpEl1;
    CHECK(xlt_engine_add_vcpu(engine, &regs) == 0);
    int reason = -1;
    CHECK(xlt_engine_run_vcpu(engine, 0, 8, &reason, error, sizeof(error)) == 0);
    CHECK(reason == 1); /* kSliceBudget: the guest spins on `b .` */

    CHECK(host.writes >= 1);
    CHECK(host.last_write_reg == 0xc230);
    CHECK(host.last_write_value == 0xf0);
    CHECK(host.reads >= 1);
    CHECK(host.last_read_reg == 0xc230);
    CHECK(regs.x[1] == 0xf0); /* the MRS took the host's answer */
    xlt_engine_destroy(engine);
}

} // namespace

int main()
{
    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr) {
        std::fprintf(stderr, "p2_icc_delegation_test: calloc failed\n");
        return 1;
    }

    test_delegated_read_wins();
    test_delegated_write_skips_local();
    test_declined_write_keeps_local_model();
    test_iar_eoir_pairing_via_host();
    test_sgi_encoding_delegated();
    test_register_coverage();
    test_internal_mode_unchanged();
    test_c_abi_delegation();

    std::free(g_ram);
    if (failures != 0) {
        std::fprintf(stderr, "p2_icc_delegation_test: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("p2_icc_delegation_test: %d checks passed\n", checks);
    return 0;
}
