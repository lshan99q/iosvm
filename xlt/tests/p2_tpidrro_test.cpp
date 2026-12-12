// SPDX-License-Identifier: MIT
/*
 * p2_tpidrro_test — TPIDRRO_EL0 / TPIDR_EL0 architectural state.
 *
 * libsyscall's errno slot hangs off TPIDRRO_EL0: dyld's `_cerror` does
 * `mrs x8, TPIDRRO_EL0; ldr x8, [x8, #8]` on the first failing syscall, so a write-discarding
 * engine turns any ENOMEM/EPERM return into a NULL dereference at address 8 (P2.6 launchd
 * `far=0x8` after `shared_region_check_np`). These checks pin the guest-visible semantics:
 *  - MSR TPIDRRO_EL0 from EL1 must persist and MRS must read it back (0 -> nonzero -> 0);
 *  - TPIDR_EL0 keeps the same state machine (it was already modelled, guard against regression);
 *  - the JIT-facing trampolines (xlt_sysreg_read/xlt_sysreg_write) see the same state, because
 *    lifted MRS/MSR calls those and not the P2 object directly.
 */
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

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
constexpr uint64_t kRamSize = 64ULL * 1024ULL;
constexpr uint64_t kCode = kRamBase;

constexpr uint32_t kHlt = 0xd45e0000u;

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

uint32_t enc_movz(uint32_t rd, uint16_t imm16, uint32_t shift)
{
    return 0xd2800000u | (((shift / 16u) & 3u) << 21) | (static_cast<uint32_t>(imm16) << 5) |
           (rd & 31u);
}

uint64_t host_read_mem(void *, uint64_t, unsigned)
{
    return 0;
}
void host_write_mem(void *, uint64_t, uint64_t, unsigned) {}
void host_semihost(void *, xlt::CpuRegs *regs)
{
    regs->halted = 1;
}
void host_fatal(void *, const char *, int)
{
    std::abort();
}

struct Machine {
    uint8_t *ram = nullptr;
    xlt::HostOps ops;
    xlt::CpuRegs regs{};
    xlt::P2Engine *engine = nullptr;

    Machine()
    {
        ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
        if (ram == nullptr)
            std::abort();
        ops.ram = ram;
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = host_read_mem;
        ops.write_mem = host_write_mem;
        ops.semihost = host_semihost;
        ops.fatal = host_fatal;
        engine = new xlt::P2Engine(&ops, &regs);
    }
    ~Machine()
    {
        delete engine;
        std::free(ram);
    }

    void load(const uint32_t *words, size_t count)
    {
        std::memcpy(ram + (kCode - kRamBase), words, count * sizeof(uint32_t));
    }
    void reset()
    {
        regs = xlt::CpuRegs{};
        regs.pc = kCode;
    }
};

int run_to_halt(Machine &m)
{
    std::string error;
    for (int i = 0; i < 256 && !m.regs.halted; ++i) {
        if (m.engine->step_one(&error) != 0) {
            std::fprintf(stderr, "step failed: %s\n", error.c_str());
            return -1;
        }
    }
    return m.regs.halted ? 0 : -1;
}

/* Guest program: TPIDRRO_EL0 <- 0x12340000, read back, clear, read back. */
void test_instruction_roundtrip()
{
    const uint32_t code[] = {
        enc_movz(0, 0x1234, 16),                 /* x0 = 0x12340000 */
        enc_msr(3, 3, 13, 0, 3, 0),              /* msr TPIDRRO_EL0, x0 */
        enc_mrs(3, 3, 13, 0, 3, 1),              /* mrs x1, TPIDRRO_EL0 */
        enc_msr(3, 3, 13, 0, 3, 31),             /* msr TPIDRRO_EL0, xzr */
        enc_mrs(3, 3, 13, 0, 3, 2),              /* mrs x2, TPIDRRO_EL0 */
        kHlt,
    };
    Machine m;
    m.load(code, sizeof(code) / sizeof(code[0]));
    m.reset();
    CHECK(run_to_halt(m) == 0);
    CHECK(m.regs.x[1] == 0x12340000ull);
    CHECK(m.regs.x[2] == 0);
}

/* Same state machine for TPIDR_EL0 (0xde82), which was already modelled. */
void test_tpidr_el0_roundtrip()
{
    const uint32_t code[] = {
        enc_movz(0, 0xbeef, 16),                 /* x0 = 0xbeef0000 */
        enc_msr(3, 3, 13, 0, 2, 0),              /* msr TPIDR_EL0, x0 */
        enc_mrs(3, 3, 13, 0, 2, 1),              /* mrs x1, TPIDR_EL0 */
        kHlt,
    };
    Machine m;
    m.load(code, sizeof(code) / sizeof(code[0]));
    m.reset();
    CHECK(run_to_halt(m) == 0);
    CHECK(m.regs.x[1] == 0xbeef0000ull);
}

/* The lifted JIT path calls these two trampolines (lift.cpp kMsr/kMrs), not the engine object. */
void test_host_trampoline_roundtrip()
{
    Machine m;
    m.reset();
    xlt::xlt_sysreg_write(0xde83, 0x0000000123456789ull);
    CHECK(xlt::xlt_sysreg_read(0xde83) == 0x0000000123456789ull);
    xlt::xlt_sysreg_write(0xde83, 0);
    CHECK(xlt::xlt_sysreg_read(0xde83) == 0);
    xlt::xlt_sysreg_write(0xde82, 0x00000000deadbeefull);
    CHECK(xlt::xlt_sysreg_read(0xde82) == 0x00000000deadbeefull);
}

} // namespace

int main()
{
    test_instruction_roundtrip();
    test_tpidr_el0_roundtrip();
    test_host_trampoline_roundtrip();

    if (g_failures != 0) {
        std::fprintf(stderr, "p2_tpidrro_test: %d failure(s) of %d checks\n", g_failures, g_checks);
        return 1;
    }
    std::printf("p2_tpidrro_test: %d checks passed\n", g_checks);
    return 0;
}
