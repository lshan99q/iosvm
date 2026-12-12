// SPDX-License-Identifier: MIT
#include "exclusive.h"
#include "jit.h"
#include "lift.h"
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

void test_exclusive_monitor()
{
    ExclusiveMonitor m;

    m.clear();
    CHECK(!m.valid());
    CHECK(!m.claim(0x1000, 8));

    m.reserve(0x1000, 8);
    CHECK(m.valid());
    CHECK(m.claim(0x1000, 8));
    CHECK(!m.valid());
    CHECK(!m.claim(0x1000, 8));

    m.reserve(0x1000, 8);
    m.invalidate(0x1020, 8); // same 128-byte monitor block: a conflicting store
    CHECK(!m.valid());
    CHECK(!m.claim(0x1000, 8));

    m.reserve(0x1000, 8);
    m.invalidate(0x1080, 8); // next 128-byte monitor block: unrelated store
    CHECK(m.valid());
    CHECK(m.claim(0x1000, 8));

    m.reserve(0x2000, 16);
    CHECK(m.claim_pair(0x2000, 8)); // LDXP/STXP reservation covers two words
    CHECK(!m.claim_pair(0x2000, 8));

    m.reserve(0x3000, 16);
    m.invalidate(0x3030, 8);
    CHECK(!m.claim_pair(0x3000, 8));

    m.reserve(0x4000, 4);
    CHECK(!m.claim(0x4004, 4)); // outside the reserved range
    CHECK(!m.valid());          // a failed exclusive store consumes the monitor
}

/* Find-A regression: an intra-block cached SoftTLB write probe skips the tag probe, so it must
 * still fold xlt_excl_active into its hit test. A reservation armed before the block must be
 * invalidated by the plain stores and the following STXR must fail (value 1, memory untouched
 * by the exclusive store). The second STR reuses the first STR's cached probe entry, which is
 * the path that used to store with stale permissions. */
void run_block(Jit &jit, uint8_t *ram, uint64_t pc, CpuRegs &regs)
{
    std::string error;
    uint64_t translated = 0;
    BlockFn fn = jit.get(pc, ram, xlt::kRamBase, 0x1000, &translated, &error);
    CHECK(fn != nullptr);
    if (!fn) {
        std::fprintf(stderr, "jit get 0x%llx: %s\n", (unsigned long long)pc, error.c_str());
        return;
    }
    regs.pc = pc;
    fn(&regs, regs.sp, regs.x[0], regs.x[1], regs.x[2], regs.x[3]);
}

void test_cached_store_invalidates_monitor()
{
    auto *ram = static_cast<uint8_t *>(std::aligned_alloc(4096, 0x1000));
    CHECK(ram != nullptr);
    if (!ram)
        return;
    static const uint32_t arm_code[] = {0xc85f7c01u, 0xd65f03c0u}; /* ldaxr x1,[x0]; ret */
    static const uint32_t store_code[] = {0xf9000007u, 0xf9000008u, 0xd65f03c0u};
    static const uint32_t stxr_code[] = {0xc8027c03u, 0xd65f03c0u}; /* stxr w2,x3,[x0]; ret */
    const uint64_t arm_pc = xlt::kRamBase + 0x100;
    const uint64_t store_pc = xlt::kRamBase + 0x180;
    const uint64_t stxr_pc = xlt::kRamBase + 0x200;

    Jit jit;
    std::string error;
    CHECK(jit.init(&error));
    if (!error.empty())
        std::fprintf(stderr, "jit init: %s\n", error.c_str());

    std::memset(ram, 0, 0x1000);
    auto put = [&](uint64_t pc, const uint32_t *words, std::size_t n) {
        std::memcpy(ram + (pc - xlt::kRamBase), words, n * sizeof(uint32_t));
    };
    put(arm_pc, arm_code, 2);
    put(store_pc, store_code, 3);
    put(stxr_pc, stxr_code, 2);
    const uint64_t data = xlt::kRamBase + 0x400;
    *reinterpret_cast<uint64_t *>(ram + 0x400) = 0x1111222233334444ull;

    CpuRegs regs = {};
    regs.x[0] = data;
    regs.x[7] = 0xaaaa0000aaaa0000ull;
    regs.x[8] = 0xbbbb0000bbbb0000ull;
    regs.x[3] = 0xcccc0000cccc0000ull;

    run_block(jit, ram, arm_pc, regs);   /* reservation armed on the data page */
    run_block(jit, ram, store_pc, regs); /* two plain stores: must invalidate the monitor */
    CHECK(*reinterpret_cast<uint64_t *>(ram + 0x400) == 0xbbbb0000bbbb0000ull);
    run_block(jit, ram, stxr_pc, regs);
    CHECK(regs.x[2] == 1); /* STXR failed: the plain stores consumed the reservation */
    CHECK(*reinterpret_cast<uint64_t *>(ram + 0x400) == 0xbbbb0000bbbb0000ull);

    /* Positive control: with no store in between, the same STXR must succeed. */
    run_block(jit, ram, arm_pc, regs);
    run_block(jit, ram, stxr_pc, regs);
    CHECK(regs.x[2] == 0);
    CHECK(*reinterpret_cast<uint64_t *>(ram + 0x400) == 0xcccc0000cccc0000ull);
    std::free(ram);
}

void test_exclusive_jit()
{
    static const uint32_t code[] = {
        0xc85f7c01u, // ldxr x1, [x0]
        0xc8027c03u, // stxr w2, x3, [x0]
        0xc8047c05u, // stxr w4, x5, [x0]
        0xc85f7c06u, // ldxr x6, [x0]
        0xf9000007u, // str x7, [x0]
        0xc8087c09u, // stxr w8, x9, [x0]
        0xd5033f5fu, // clrex
        0xc85f7c0au, // ldxr x10, [x0]
        0xd5033f5fu, // clrex
        0xc80b7c0cu, // stxr w11, x12, [x0]
        0x91004000u, // add x0, x0, #0x10
        0xc87f380du, // ldxp x13, x14, [x0]
        0xc82f4410u, // stxp w15, x16, x17, [x0]
        0xc8325013u, // stxp w18, x19, x20, [x0]
        0xc8dffc15u, // ldar x21, [x0]
        0xc89ffc16u, // stlr x22, [x0]
        0xd65f03c0u, // ret
    };

    auto *ram = static_cast<uint8_t *>(std::aligned_alloc(4096, 0x1000));
    CHECK(ram != nullptr);
    if (!ram)
        return;
    std::memset(ram, 0, 0x1000);
    std::memcpy(ram + 0x100, code, sizeof(code));
    const uint64_t data = xlt::kRamBase + 0x200;
    *reinterpret_cast<uint64_t *>(ram + 0x200) = 0x1000;

    Jit jit;
    std::string error;
    CHECK(jit.init(&error));
    if (!error.empty())
        std::fprintf(stderr, "jit init: %s\n", error.c_str());
    uint64_t translated = 0;
    BlockFn fn = jit.get(xlt::kRamBase + 0x100, ram, xlt::kRamBase, 0x1000, &translated, &error);
    CHECK(fn != nullptr);
    if (!fn) {
        std::fprintf(stderr, "jit get: %s\n", error.c_str());
        std::free(ram);
        return;
    }

    CpuRegs regs = {};
    regs.x[0] = data;
    regs.x[3] = 0x1111;
    regs.x[5] = 0x2222;
    regs.x[7] = 0x3333;
    regs.x[9] = 0x4444;
    regs.x[12] = 0x5555;
    regs.x[16] = 0x6666;
    regs.x[17] = 0x7777;
    regs.x[19] = 0x8888;
    regs.x[20] = 0x9999;
    regs.x[22] = 0xaaaabbbb;
    fn(&regs, regs.sp, regs.x[0], regs.x[1], regs.x[2], regs.x[3]);

    CHECK(regs.x[1] == 0x1000);
    CHECK(regs.x[2] == 0);
    CHECK(regs.x[4] == 1);
    CHECK(regs.x[8] == 1);
    CHECK(regs.x[11] == 1);
    CHECK(regs.x[15] == 0);
    CHECK(regs.x[18] == 1);
    CHECK(*reinterpret_cast<uint64_t *>(ram + 0x200) == 0x3333);
    CHECK(regs.x[21] == 0x6666);
    CHECK(*reinterpret_cast<uint64_t *>(ram + 0x210) == 0xaaaabbbb);
    std::free(ram);
}

void run_program(const uint32_t *code, std::size_t words, CpuRegs &regs, uint8_t *ram,
                 std::size_t offset)
{
    std::memcpy(ram + offset, code, words * sizeof(uint32_t));
    Jit jit;
    std::string error;
    CHECK(jit.init(&error));
    uint64_t translated = 0;
    BlockFn fn = jit.get(xlt::kRamBase + offset, ram, xlt::kRamBase, 0x1000, &translated, &error);
    CHECK(fn != nullptr);
    if (!fn) {
        std::fprintf(stderr, "jit get: %s\n", error.c_str());
        return;
    }
    regs.pc = xlt::kRamBase + offset;
    fn(&regs, regs.sp, regs.x[0], regs.x[1], regs.x[2], regs.x[3]);
}

/* t317: pmap_enter_pte publishes a PTE with LDAXR/STLXR. Verify the exclusive store really
 * lands (8-byte and 4-byte) and that a failed STLXR neither stores nor returns success. */
void test_stlxr_lands_the_store()
{
    auto *ram = static_cast<uint8_t *>(std::aligned_alloc(4096, 0x1000));
    CHECK(ram != nullptr);
    if (!ram)
        return;

    { /* 8-byte success: ldaxr x8,[x22]; stlxr w10,x19,[x22]; ldr x11,[x22] */
        const uint32_t code[] = {0xc85f7ec8u, 0xc80a7ed3u, 0xf94002cbu, 0xd65f03c0u};
        std::memset(ram, 0, 0x1000);
        const uint64_t data = xlt::kRamBase + 0x200;
        *reinterpret_cast<uint64_t *>(ram + 0x200) = 0x1122334455667788ull;
        CpuRegs regs = {};
        regs.x[22] = data;
        regs.x[19] = 0x99aabbccddeeff00ull;
        run_program(code, 4, regs, ram, 0x100);
        CHECK(regs.x[10] == 0);
        CHECK(regs.x[11] == 0x99aabbccddeeff00ull);
        CHECK(*reinterpret_cast<uint64_t *>(ram + 0x200) == 0x99aabbccddeeff00ull);
    }

    { /* 4-byte success: only the low word changes */
        const uint32_t code[] = {0x885f7ec8u, 0x880a7ed3u, 0xb94002cbu, 0xd65f03c0u};
        std::memset(ram, 0, 0x1000);
        const uint64_t data = xlt::kRamBase + 0x200;
        *reinterpret_cast<uint64_t *>(ram + 0x200) = 0x1122334455667788ull;
        CpuRegs regs = {};
        regs.x[22] = data;
        regs.x[19] = 0xdeadbeefull;
        run_program(code, 4, regs, ram, 0x100);
        CHECK(regs.x[10] == 0);
        CHECK(regs.x[11] == 0xdeadbeefull);
        CHECK(*reinterpret_cast<uint64_t *>(ram + 0x200) == 0x11223344deadbeefull);
    }

    { /* no reservation: stlxr must fail, leave memory alone and return 1 */
        const uint32_t code[] = {0xc80a7ed3u, 0xf94002cbu, 0xd65f03c0u};
        std::memset(ram, 0, 0x1000);
        const uint64_t data = xlt::kRamBase + 0x200;
        *reinterpret_cast<uint64_t *>(ram + 0x200) = 0x1122334455667788ull;
        CpuRegs regs = {};
        regs.x[22] = data;
        regs.x[19] = 0x99aabbccddeeff00ull;
        run_program(code, 3, regs, ram, 0x100);
        CHECK(regs.x[10] == 1);
        CHECK(regs.x[11] == 0x1122334455667788ull);
        CHECK(*reinterpret_cast<uint64_t *>(ram + 0x200) == 0x1122334455667788ull);
    }

    { /* a plain store between ldaxr and stlxr kills the reservation (monitor granule) */
        const uint32_t code[] = {0xc85f7ec8u, 0xf90002c9u, 0xc80a7ed3u, 0xd65f03c0u};
        std::memset(ram, 0, 0x1000);
        const uint64_t data = xlt::kRamBase + 0x200;
        CpuRegs regs = {};
        regs.x[22] = data;
        regs.x[9] = 0x1234;
        regs.x[19] = 0x99aabbccddeeff00ull;
        run_program(code, 4, regs, ram, 0x100);
        CHECK(regs.x[10] == 1);
        CHECK(*reinterpret_cast<uint64_t *>(ram + 0x200) == 0x1234);
    }
    std::free(ram);
}

void test_pa_keying_and_aliases()
{
    // F3 keys reservations by translated PA with a 128-byte monitor block: two virtual aliases
    // of the same physical page now hit the same reservation, matching ARM's monitor behaviour.
    ExclusiveMonitor m;
    m.clear();
    m.reserve(0x40200000, 8);
    CHECK(m.valid());
    CHECK(m.claim(0x40200000, 8)); // same PA through any VA succeeds
    m.reserve(0x40200000, 8);
    CHECK(!m.claim(0x40201000, 8)); // different PA page still fails
}

void test_clrex_and_c_api()
{
    ExclusiveMonitor &m = exclusive_monitor();
    m.reserve(0x5000, 8);
    xlt_excl_clrex();
    CHECK(!m.valid());
    CHECK(xlt_excl_claim(0x5000, 8) == 0);

    xlt_excl_reserve(0x6000, 4);
    CHECK(xlt_excl_claim(0x6000, 4) == 1);
    CHECK(xlt_excl_claim(0x6000, 4) == 0);

    xlt_excl_reserve(0x7000, 16);
    xlt_excl_invalidate(0x7080, 8); // next monitor block: no conflict
    CHECK(xlt_excl_claim_pair(0x7000, 8) == 1);
}

} // namespace

int main()
{
    test_exclusive_monitor();
    test_clrex_and_c_api();
    test_pa_keying_and_aliases();
    test_stlxr_lands_the_store();
    test_cached_store_invalidates_monitor();
    test_exclusive_jit();
    if (g_failures != 0) {
        std::fprintf(stderr, "exclusive_test: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("exclusive_test: %d checks passed\n", g_checks);
    return 0;
}
