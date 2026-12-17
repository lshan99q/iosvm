// SPDX-License-Identifier: MIT
/*
 * p2_impdef_read_test — M1.32l: MPIDR_EL1 per-vCPU and IMPDEF fallback reads.
 *
 * t84/t88 findings:
 *  - XNU's secondary-core reset vector looks the CPU up by `MPIDR_EL1 & 0xffff`
 *    in CpuDataEntries.  An MPIDR hardcoded to 0x80000000 made vCPU1 match CPU0's
 *    entry and never reach arm_init_cpu, so processor_instartup was never cleared
 *    and CPU0 panicked after its 1 s timeout.  MPIDR_EL1 must report Aff0 = the
 *    vCPU index (CPU0=0x80000000, vCPU1=0x80000001), keeping the RES1 bit 31.
 *  - APSTS_EL1 (S3_6_C15_C12_4, engine sysreg 0xf7e4) is outside the engine's
 *    modelled set; QEMU's vresearch101 impdef sink resets it to 1 (MKEYVld).  The
 *    engine must leave it to the host read_sysreg callback (accel looks it up in
 *    QEMU's cpreg table), so the guest's poll sees 1.
 */
#include "p2.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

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

constexpr uint64_t kRamBase = 0x70000000ULL;
constexpr uint64_t kRamSize = 0x8000ULL;
constexpr uint64_t kCode = kRamBase + 0x1000;

/* `mrs x0, mpidr_el1` / `mrs x1, mpidr_el1` */
constexpr uint32_t kMrsX0Mpidr = 0xd53800a0u;
constexpr uint32_t kMrsX1Mpidr = 0xd53800a1u;
/* `mrs x0, s3_6_c15_c12_4` (APSTS_EL1) */
constexpr uint32_t kMrsX0Apsts = 0xd53efc80u;
/* `mrs x0, s3_6_c15_c1_5` (SPRR_UPERM_BR0_EL0, engine sysreg 0xf78d, engine-modelled) */
constexpr uint32_t kMrsX0SprrUperm = 0xd53ef1a0u;
/* `mrs x2, s3_6_c15_c5_1` (unknown impdef, engine sysreg 0xf7a9) */
constexpr uint32_t kMrsX2Impdef = 0xd53ef522u;

uint64_t g_host_reads = 0;
uint32_t g_last_host_reg = 0;
uint64_t g_apsts_value = 1; /* QEMU vresearch101 impdef sink reset {op1=6,crm=12,op2=4}=1 */

uint64_t host_read_sysreg(void *, uint32_t reg)
{
    ++g_host_reads;
    g_last_host_reg = reg;
    if (reg == 0xf7e4u)
        return g_apsts_value;
    return 0;
}

void host_write_sysreg(void *, uint32_t, uint64_t) {}
uint64_t read_mem(void *, uint64_t, unsigned) { return 0; }
void write_mem(void *, uint64_t, uint64_t, unsigned) {}
void semihost(void *, CpuRegs *regs) { regs->halted = 1; }
void fatal(void *, const char *, int) { std::abort(); }

struct Machine {
    uint8_t *ram = nullptr;
    HostOps ops;
    CpuRegs regs{};
    P2Engine *engine = nullptr;

    Machine()
    {
        ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
        if (ram == nullptr)
            std::abort();
        ops = HostOps{};
        ops.ram = ram;
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = read_mem;
        ops.write_mem = write_mem;
        ops.semihost = semihost;
        ops.fatal = fatal;
        ops.read_sysreg = host_read_sysreg;
        ops.write_sysreg = host_write_sysreg;
        engine = new P2Engine(&ops, &regs);
        engine->set_slice_mode(true);
    }

    ~Machine()
    {
        delete engine;
        std::free(ram);
    }

    bool exec(uint64_t code_pc, uint32_t word)
    {
        std::memcpy(ram + (code_pc - kRamBase), &word, 4);
        regs.pc = code_pc;
        std::string error;
        const int rc = engine->step_one(&error);
        if (rc != 0) {
            std::fprintf(stderr, "step at %#llx failed: %s\n",
                         static_cast<unsigned long long>(code_pc), error.c_str());
            ++g_failures;
            return false;
        }
        return true;
    }
};

void test_mpidr_per_vcpu()
{
    Machine m;
    m.engine->set_cpu(0, 2);
    m.regs.x[0] = 0xdead;
    CHECK(m.exec(kCode, kMrsX0Mpidr));
    CHECK(m.regs.x[0] == 0x80000000ull); /* CPU0 unchanged */

    m.engine->set_cpu(1, 2);
    CHECK(m.exec(kCode + 4, kMrsX0Mpidr));
    CHECK(m.regs.x[0] == 0x80000001ull); /* vCPU1 = 0x80000001 */
    CHECK(m.exec(kCode + 8, kMrsX1Mpidr));
    CHECK(m.regs.x[1] == 0x80000001ull);

    /* Aff0 uses the low 8 bits of the index (t88: "vCPU id 低 8 位"). */
    m.engine->set_cpu(0x101, 0x102);
    CHECK(m.exec(kCode + 12, kMrsX0Mpidr));
    CHECK(m.regs.x[0] == 0x80000001ull);

    /* Direct accessor too (LibXlt's xlt_sysreg_read path shares sysreg_read). */
    uint64_t v = 0;
    m.engine->set_cpu(1, 2);
    CHECK(m.engine->sysreg_read(0xc005, &v));
    CHECK(v == 0x80000001ull);
}

void test_apsts_host_fallback()
{
    Machine m;
    g_host_reads = 0;
    g_last_host_reg = 0;

    /* Engine does not model APSTS_EL1 (0xf7e4): a raw read reports "unhandled" so
     * the MRS handler falls through to host->read_sysreg. */
    uint64_t value = 0xdead;
    CHECK(!m.engine->sysreg_read(0xf7e4, &value));
    CHECK(g_host_reads == 0); /* sysreg_read itself does not call the host callback */

    /* The executed MRS routes through host->read_sysreg and returns the sink value 1. */
    m.regs.x[0] = 0;
    CHECK(m.exec(kCode, kMrsX0Apsts));
    CHECK(g_host_reads == 1);
    CHECK(g_last_host_reg == 0xf7e4u);
    CHECK(m.regs.x[0] == 1);

    /* A sink value of 0 is what a missing host callback would produce; pin the
     * dependency so a regression to the silent zero is visible. */
    g_apsts_value = 0;
    m.regs.x[0] = 0xdead;
    CHECK(m.exec(kCode + 4, kMrsX0Apsts));
    CHECK(m.regs.x[0] == 0);
    g_apsts_value = 1;

    /* Engine-modelled SPRR register must NOT go to the host callback. */
    const uint64_t before = g_host_reads;
    m.regs.x[0] = 0;
    CHECK(m.exec(kCode + 8, kMrsX0SprrUperm));
    CHECK(g_host_reads == before);

    /* Unmodelled impdef: host callback is consulted, zero when it has no value. */
    m.regs.x[2] = 0xdead;
    CHECK(m.exec(kCode + 12, kMrsX2Impdef));
    CHECK(g_host_reads == before + 1);
    CHECK(g_last_host_reg == 0xf7a9u);
    CHECK(m.regs.x[2] == 0);
}

} // namespace

int main()
{
    test_mpidr_per_vcpu();
    test_apsts_host_fallback();

    if (g_failures != 0) {
        std::fprintf(stderr, "p2_impdef_read_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("p2_impdef_read_test: %d checks passed\n", g_checks);
    return 0;
}
