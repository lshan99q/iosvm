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

int g_peer_calls = 0;

void count_peer_invalidation(uint64_t, uint32_t)
{
    ++g_peer_calls;
}

/* M1.32bz: a successful JIT STXR/STXP is a store and must notify the peer monitors.
 * (The interpreter path calls xlt_excl_invalidate from write_data; the JIT path used to pass
 * notify_exclusive=false, and even xlt_excl_active would read 0 after the claim had already
 * consumed this vCPU's reservation.) */
void test_stxr_notifies_peers()
{
    static const uint32_t code[] = {
        0xc85f7c01u, // ldxr x1, [x0]
        0xc8027c03u, // stxr w2, x3, [x0]
        0xd65f03c0u, // ret
    };
    static const uint32_t code_pair[] = {
        0xc87f380du, // ldxp x13, x14, [x0]
        0xc82f4410u, // stxp w15, x16, x17, [x0]
        0xd65f03c0u, // ret
    };

    auto *ram = static_cast<uint8_t *>(std::aligned_alloc(4096, 0x1000));
    CHECK(ram != nullptr);
    if (!ram)
        return;
    std::memset(ram, 0, 0x1000);
    std::memcpy(ram + 0x100, code, sizeof(code));
    std::memcpy(ram + 0x180, code_pair, sizeof(code_pair));
    *reinterpret_cast<uint64_t *>(ram + 0x200) = 0x1000;

    Jit jit;
    std::string error;
    CHECK(jit.init(&error));
    if (!error.empty())
        std::fprintf(stderr, "jit init: %s\n", error.c_str());
    uint64_t translated = 0;
    BlockFn fn = jit.get(xlt::kRamBase + 0x100, ram, xlt::kRamBase, 0x1000, &translated, &error);
    BlockFn fn_pair = jit.get(xlt::kRamBase + 0x180, ram, xlt::kRamBase, 0x1000, &translated, &error);
    CHECK(fn != nullptr);
    CHECK(fn_pair != nullptr);
    if (!fn || !fn_pair) {
        std::fprintf(stderr, "jit get: %s\n", error.c_str());
        std::free(ram);
        return;
    }

    /* Arm a peer vCPU's monitor on the same granule so xlt_excl_active > 0 and
     * the lock-free granule filter must forward STXR/STXP invalidations to peers. */
    ExclusiveMonitor peer;
    exclusive_monitor().clear();
    peer.reserve(xlt::kRamBase + 0x200, 8);
    xlt_excl_set_peer_invalidator(count_peer_invalidation);
    g_peer_calls = 0;

    CpuRegs regs = {};
    regs.x[0] = xlt::kRamBase + 0x200;
    regs.x[3] = 0x3333;
    fn(&regs, regs.sp, regs.x[0], regs.x[1], regs.x[2], regs.x[3]);
    CHECK(regs.x[2] == 0);        // STXR succeeded
    CHECK(g_peer_calls >= 1);     // and told the armed peer vCPU
    CHECK(*reinterpret_cast<uint64_t *>(ram + 0x200) == 0x3333);

    exclusive_monitor().clear();
    peer.reserve(xlt::kRamBase + 0x200, 16);
    g_peer_calls = 0;
    CpuRegs regs2 = {};
    regs2.x[0] = xlt::kRamBase + 0x200;
    regs2.x[16] = 0x4444;
    regs2.x[17] = 0x5555;
    fn_pair(&regs2, regs2.sp, regs2.x[0], regs2.x[1], regs2.x[2], regs2.x[3]);
    CHECK(regs2.x[15] == 0);      // STXP succeeded
    CHECK(g_peer_calls >= 1);     // and notified the armed peer again
    CHECK(*reinterpret_cast<uint64_t *>(ram + 0x200) == 0x4444);

    /* With no peer monitor armed, xlt_excl_active drops to 0 after claim and the
     * lock-free fast-path skips peer broadcast without breaking STXR. */
    peer.clear();
    exclusive_monitor().clear();
    g_peer_calls = 0;
    CpuRegs regs3 = {};
    regs3.x[0] = xlt::kRamBase + 0x200;
    regs3.x[3] = 0x6666;
    fn(&regs3, regs3.sp, regs3.x[0], regs3.x[1], regs3.x[2], regs3.x[3]);
    CHECK(regs3.x[2] == 0);
    CHECK(g_peer_calls == 0);
    CHECK(*reinterpret_cast<uint64_t *>(ram + 0x200) == 0x6666);

    xlt_excl_set_peer_invalidator(nullptr);
    exclusive_monitor().clear();
    std::free(ram);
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
    test_exclusive_jit();
    test_stxr_notifies_peers();
    if (g_failures != 0) {
        std::fprintf(stderr, "exclusive_test: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("exclusive_test: %d checks passed\n", g_checks);
    return 0;
}
