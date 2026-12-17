// SPDX-License-Identifier: MIT
/*
 * pmull_test.cpp — pmull/pmull2 carry-less multiply (M1.22).
 *
 * iBoot2 executes `pmull2 v1.1q, v0.2d, v2.2d` (0x4ee2e001) at 0xfffffe0049971f78
 * (GHASH-style polynomial multiply in the Image4 path).  The engine had no
 * FEAT_PMULL support at all.
 */
#include "decode.h"
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace xlt;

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
constexpr uint64_t kCode = kRamBase + 0x10000ULL;

constexpr uint32_t kPmull2 = 0x4ee2e001u;  /* pmull2 v1.1q, v0.2d, v2.2d */
constexpr uint32_t kPmull = 0x0ee2e001u;   /* pmull  v1.1q, v0.1d, v2.1d */

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "pmull_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

struct Fixture {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};

    Fixture()
    {
        ops = HostOps{};
        ops.ram = ram.data();
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.fatal = dummy_fatal;
    }
    void fill_nops()
    {
        for (uint64_t off = 0; off < 0x1000; off += 4)
            put32(kCode + off, 0xd503201fu);
    }
    void put32(uint64_t pa, uint32_t w)
    {
        std::memcpy(ram.data() + (pa - kRamBase), &w, 4);
    }
};

void run_case(uint32_t insn, uint64_t nlo, uint64_t nhi, uint64_t mlo, uint64_t mhi,
              uint64_t want_lo, uint64_t want_hi)
{
    Fixture f;
    f.fill_nops();
    f.put32(kCode + 0x00, insn);
    f.put32(kCode + 0x04, 0xd503205fu);
    CpuRegs regs{};
    regs.pc = kCode;
    regs.v[0].lo = nlo;
    regs.v[0].hi = nhi;
    regs.v[2].lo = mlo;
    regs.v[2].hi = mhi;
    P2Engine engine(&f.ops, &regs);
    engine.activate();
    engine.set_slice_mode(true);
    std::string err;
    uint64_t executed = 0;
    const int rc = engine.run(50, &executed, &err);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "DBG run rc=%d err=%s\n", rc, err.c_str());
    CHECK(regs.v[1].lo == want_lo);
    CHECK(regs.v[1].hi == want_hi);
}

void test_decoder()
{
    for (uint32_t w : {kPmull, kPmull2}) {
        const Insn in = decode(kCode, w);
        CHECK(!in.unsupported);
        CHECK(in.opcode == Opcode::kVecPmull);
        CHECK(in.operand_count == 3);
        CHECK(in.access_width == 8);
    }
}

void test_pmull2()
{
    /* (x) * (x^63) = x^64: lo = 0, hi = 1, using the high halves. */
    run_case(kPmull2, 0xdeadbeef, 0x2ULL, 0xcafef00d, 0x8000000000000000ULL, 0, 1);
    /* (x^63) * (x^63) = x^126: hi = 1 << 62. */
    run_case(kPmull2, 0, 0x8000000000000000ULL, 0, 0x8000000000000000ULL, 0, 1ULL << 62);
}

void test_pmull()
{
    /* Low halves: 0x2 * 0x8000000000000000 = x^64. */
    run_case(kPmull, 0x2ULL, 0xdead, 0x8000000000000000ULL, 0xbeef, 0, 1);
    /* 0xffff... * 0x1 = itself. */
    run_case(kPmull, 0x0123456789abcdefULL, 0, 0x1ULL, 0, 0x0123456789abcdefULL, 0);
}

} // namespace

int main()
{
    test_decoder();
    test_pmull2();
    test_pmull();
    std::printf("pmull_test: %d checks, %d failure(s)\n", g_checks, g_failures);
    if (g_failures != 0) {
        std::fprintf(stderr, "pmull_test: FAILED (%d)\n", g_failures);
        return 1;
    }
    std::printf("pmull_test: PASS\n");
    return 0;
}
