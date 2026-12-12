// SPDX-License-Identifier: MIT
/*
 * excl_exception_test — exception entry clears the local exclusive monitor.
 *
 * Find-B: without a clear in take_exception() a reservation armed before a synchronous
 * exception (here SVC) survived into the handler and let a later STXR report success, which
 * silently drops the store. Arm the monitor with LDAXR, take an SVC, ERET back and run STXR:
 * the store must fail (status 1) and memory must keep the pre-exception value.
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
constexpr uint32_t kEret = 0xd69f03e0u;
constexpr uint32_t kSvc0 = 0xd4000001u;
constexpr uint32_t kLdaxrX1X0 = 0xc85f7c01u; /* ldaxr x1, [x0] */
constexpr uint32_t kStxrW2X3X0 = 0xc8027c03u; /* stxr w2, x3, [x0] */

uint32_t enc_msr(uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5100000u | (3u << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}
uint32_t enc_movz(uint32_t rd, uint16_t imm16, uint32_t shift)
{
    return 0xd2800000u | (((shift / 16u) & 3u) << 21) | (static_cast<uint32_t>(imm16) << 5) |
           (rd & 31u);
}
uint32_t enc_movk(uint32_t rd, uint16_t imm16, uint32_t shift)
{
    return 0xf2800000u | (((shift / 16u) & 3u) << 21) | (static_cast<uint32_t>(imm16) << 5) |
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

    void load(uint64_t pc, const uint32_t *words, size_t count)
    {
        std::memcpy(ram + (pc - kRamBase), words, count * sizeof(uint32_t));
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

void test_exception_entry_clears_monitor()
{
    /* VBAR_EL1 = kCode, so the sync-from-EL1-with-SPx vector is kCode + 0x200. */
    const uint32_t code[] = {
        enc_movz(9, 0x4000, 16),      /* x9 = 0x40000000 */
        enc_msr(0, 12, 0, 0, 9),      /* msr vbar_el1, x9 */
        enc_movz(0, 0x0400, 0),       /* x0 = 0x00000400 */
        enc_movk(0, 0x4000, 16),      /* x0 = 0x40000400 */
        kLdaxrX1X0,                   /* arm the local monitor */
        kSvc0,                        /* take a synchronous exception to EL1 */
        kStxrW2X3X0,                  /* monitor must be clear: status -> 1 */
        kHlt,
    };
    Machine m;
    m.load(kCode, code, sizeof(code) / sizeof(code[0]));
    const uint32_t vector[] = {kEret};
    m.load(kCode + 0x200, vector, 1);
    const uint64_t data = kCode + 0x400;
    *reinterpret_cast<uint64_t *>(m.ram + 0x400) = 0x1111222233334444ull;
    m.reset();
    m.regs.x[3] = 0xcccc0000cccc0000ull;

    CHECK(run_to_halt(m) == 0);
    CHECK(m.regs.x[2] == 1); /* STXR failed after the exception */
    CHECK(*reinterpret_cast<uint64_t *>(m.ram + (data - kRamBase)) == 0x1111222233334444ull);
}

} // namespace

int main()
{
    test_exception_entry_clears_monitor();

    if (g_failures != 0) {
        std::fprintf(stderr, "excl_exception_test: %d failure(s) of %d checks\n", g_failures,
                     g_checks);
        return 1;
    }
    std::printf("excl_exception_test: %d checks passed\n", g_checks);
    return 0;
}
