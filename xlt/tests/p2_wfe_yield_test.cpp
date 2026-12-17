// SPDX-License-Identifier: MIT
/*
 * p2_wfe_yield_test.cpp — WFE must yield, not park (M1.15).
 *
 * WFE and WFI shared the `wfi_stalled` flag and the dispatcher rewound regs->pc to the start of
 * the dispatch block for both.  Because WFE has already advanced the PC, every slice re-executed
 * the whole block: the SEP ROM relax helper at 0x201eef0 (dsb/isb/wfe/ret) was re-entered forever
 * (167k slices/s, the same PC, zero mailbox polls) and the AP never got past its vpiop handshake.
 *
 * TCG semantics: WFE -> HELPER(yield) -> EXCP_YIELD, the vCPU keeps running and only the host
 * yields; only WFI parks it.  This test pins:
 *  1. WFE sets a WFE-specific stall: take_wfe_yield() is true, take_wfi_yield() is false, and the
 *     PC already points past the WFE.
 *  2. WFI still sets the WFI stall and is taken by take_wfi_yield().
 *  3. SEV/event-register set makes WFE a no-op (no stall at all).
 *  4. Through LibXlt: a WFE slice reports kSliceWfe (4) and does NOT rewind the PC, so the next
 *     slice runs the instruction after the WFE (the old code re-ran the WFE forever).
 *  5. A WFI slice reports kSliceWfi (2) and rewinds, i.e. the wait is re-executed.
 *  6. The reason numbers stay distinct (0=halt, 1=budget, 2=wfi, 3=off, 4=wfe).
 */
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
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
constexpr uint64_t kData = kRamBase + 0x8000ULL;
constexpr uint64_t kCode = kRamBase + 0x10000ULL;

constexpr uint32_t kWfe = 0xd503205f;
constexpr uint32_t kWfi = 0xd503207f;
constexpr uint32_t kSev = 0xd503209f;
constexpr uint32_t kHlt = 0xd4400000 | (0xf000u << 5);

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_wfe_yield_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

struct Fixture {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};

    Fixture()
    {
        ops.ram = ram.data();
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.fatal = dummy_fatal;
    }

    /* Fill the whole code page with NOPs so a slice that runs past the program keeps
     * executing valid instructions instead of decoding zeros (a fault with VBAR=0). */
    void fill_nops()
    {
        for (uint64_t off = 0; off < 0x1000; off += 4)
            put32(kCode + off, 0xd503201f);
    }

    void put32(uint64_t pa, uint32_t w)
    {
        std::memcpy(ram.data() + (pa - kRamBase), &w, 4);
    }
    uint64_t read_u64(uint64_t pa) const
    {
        uint64_t v = 0;
        std::memcpy(&v, ram.data() + (pa - kRamBase), 8);
        return v;
    }
};

void emit_movz(uint32_t *code, unsigned &n, unsigned rd, uint32_t imm16, unsigned shift = 0)
{
    code[n++] = 0xd2800000u | (shift << 21) | ((imm16 & 0xffffu) << 5) | rd;
}
void emit_movk(uint32_t *code, unsigned &n, unsigned rd, uint32_t imm16, unsigned shift)
{
    code[n++] = 0xf2800000u | (shift << 21) | ((imm16 & 0xffffu) << 5) | rd;
}

/* ---- 1..3: the engine-level stall flags ---- */
void test_wfe_sets_wfe_stall()
{
    Fixture f;
    f.fill_nops();
    f.put32(kCode, kWfe);
    f.put32(kCode + 4, 0xd503201f); /* nop */
    CpuRegs regs{};
    regs.pc = kCode;
    P2Engine engine(&f.ops, &regs);
    engine.activate();
    engine.set_slice_mode(true);
    std::string err;
    uint64_t executed = 0;
    CHECK(engine.run(100, &executed, &err) == 0);
    CHECK(err.empty());
    CHECK(regs.pc == kCode + 4); /* WFE retired: PC points past it */
    CHECK(engine.take_wfe_yield());
    CHECK(!engine.take_wfi_yield());
    /* The stall is consumed once. */
    CHECK(!engine.take_wfe_yield());
}

void test_wfi_sets_wfi_stall()
{
    Fixture f;
    f.fill_nops();
    f.put32(kCode, kWfi);
    CpuRegs regs{};
    regs.pc = kCode;
    P2Engine engine(&f.ops, &regs);
    engine.activate();
    engine.set_slice_mode(true);
    std::string err;
    uint64_t executed = 0;
    CHECK(engine.run(100, &executed, &err) == 0);
    CHECK(engine.take_wfi_yield());
    CHECK(!engine.take_wfe_yield());
    CHECK(engine.wfi_resume_pc() == kCode);
}

void test_event_makes_wfe_noop()
{
    Fixture f;
    f.fill_nops();
    f.put32(kCode, kSev);
    f.put32(kCode + 4, kWfe);
    f.put32(kCode + 8, 0xd503201f); /* nop */
    f.put32(kCode + 12, kWfi);      /* ends the slice naturally on the WFI stall */
    CpuRegs regs{};
    regs.pc = kCode;
    P2Engine engine(&f.ops, &regs);
    engine.activate();
    engine.set_slice_mode(true);
    std::string err;
    uint64_t executed = 0;
    CHECK(engine.run(100, &executed, &err) == 0);
    /* WFE consumed the event (no stall of its own); the slice ends on the following WFI,
     * which parks at kCode+12.  A stalled WFE would have been reported instead. */
    CHECK(!engine.take_wfe_yield());
    CHECK(engine.take_wfi_yield());
    /* The park point is the WFI itself (kCode+12), which the dispatcher resumes at. */
    CHECK(engine.wfi_resume_pc() == kCode + 12);
}

/* ---- 4..6: end-to-end slice semantics through LibXlt ---- */
void build_program(Fixture &f, uint32_t wait)
{
    f.fill_nops();
    uint32_t code[32] = {};
    unsigned n = 0;
    emit_movz(code, n, 1, static_cast<uint32_t>(kData & 0xffff));
    emit_movk(code, n, 1, static_cast<uint32_t>((kData >> 16) & 0xffff), 1);
    emit_movk(code, n, 1, static_cast<uint32_t>((kData >> 32) & 0xffff), 2);
    code[n++] = wait;
    emit_movz(code, n, 2, 0x1234);
    code[n++] = 0xf9000022u; /* str x2, [x1] */
    for (unsigned i = 0; i < 4; i++)
        code[n++] = 0xd503201f; /* nop pad: the slice ends on the budget */
    for (unsigned i = 0; i < n; i++)
        f.put32(kCode + i * 4, code[i]);
}

void test_wfe_slice_does_not_rewind()
{
    Fixture f;
    build_program(f, kWfe);
    const uint64_t pc_wfe = kCode + 3 * 4;
    CpuRegs regs{};
    regs.pc = kCode;
    LibXlt lib(f.ops);
    Stats stats{};
    const int idx = lib.add_vcpu(&regs);
    CHECK(idx == 0);
    int reason = -1;
    std::string err;
    CHECK(lib.run_vcpu(idx, 100, &reason, &err) == 0);
    CHECK(reason == kSliceWfe);
    CHECK(regs.pc == pc_wfe + 4); /* no rewind: the next slice resumes after the WFE */
    CHECK(f.read_u64(kData) == 0); /* the store has not run yet */

    /* The next slice continues from the instruction after the WFE and runs the store. */
    CHECK(lib.run_vcpu(idx, 100, &reason, &err) == 0);
    CHECK(reason == kSliceBudget);
    CHECK(f.read_u64(kData) == 0x1234);
}

void test_wfi_slice_parks_after_wait()
{
    Fixture f;
    build_program(f, kWfi);
    const uint64_t pc_wfi = kCode + 3 * 4;
    CpuRegs regs{};
    regs.pc = kCode;
    LibXlt lib(f.ops);
    Stats stats{};
    const int idx = lib.add_vcpu(&regs);
    CHECK(idx == 0);
    int reason = -1;
    std::string err;
    CHECK(lib.run_vcpu(idx, 100, &reason, &err) == 0);
    CHECK(reason == kSliceWfi);
    std::fprintf(stderr, "wfi slice: pc=%llx pc_wfi=%llx\n", (unsigned long long)regs.pc,
                 (unsigned long long)pc_wfi);
    /* M1.32bv: the parked slice resumes at WFI+4 (woken WFI is complete, KVM/TCG), without
     * replaying the instructions before it; the store after the wait has not run yet. */
    CHECK(regs.pc == pc_wfi + 4);
    CHECK(f.read_u64(kData) == 0);
    /* The next slice resumes after the wait and runs the store. */
    CHECK(lib.run_vcpu(idx, 100, &reason, &err) == 0);
    CHECK(f.read_u64(kData) == 0x1234);
}

/* Accel mode (external GIC): a guest stuck in `wfe; b .` must not spin the host.  After a
 * few consecutive yields the engine sleeps briefly, so 24 yields take measurable time even
 * though each slice ends immediately.  Non-accel runs must stay instant (see 1..3 above). */
void test_wfe_streak_throttles_in_accel_mode()
{
    Fixture f;
    f.fill_nops();
    f.put32(kCode + 0x00, kWfe);      /* wfe */
    f.put32(kCode + 0x04, 0x17ffffffu); /* b .-4: back to the WFE, like the SEP poll loop */
    f.ops.external_gic = true;          /* accel mode: WFE back-off armed (20 µs, streak>=4) */
    CpuRegs regs{};
    regs.pc = kCode;
    P2Engine engine(&f.ops, &regs);
    engine.activate();
    engine.set_slice_mode(true);
    std::string err;
    struct timespec t0 {};
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 24; i++) {
        uint64_t executed = 0;
        CHECK(engine.run(4, &executed, &err) == 0);
        if (!err.empty())
            std::fprintf(stderr, "wfe throttle err: %s\n", err.c_str());
        CHECK(err.empty());
        CHECK(engine.take_wfe_yield());
    }
    struct timespec t1 {};
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const long long ns = (long long)(t1.tv_sec - t0.tv_sec) * 1000000000LL + (t1.tv_nsec - t0.tv_nsec);
    std::fprintf(stderr, "wfe throttle: 24 yields took %lld ns\n", ns);
    CHECK(ns > 200000); /* 20 sleeps x 20 µs = 400 µs; 200 µs is a safe lower bound */
}

void test_reason_values_distinct()
{
    CHECK(kSliceHalted == 0);
    CHECK(kSliceBudget == 1);
    CHECK(kSliceWfi == 2);
    CHECK(kSliceOff == 3);
    CHECK(kSliceWfe == 4);
}

} // namespace

int main()
{
    test_wfe_sets_wfe_stall();
    test_wfi_sets_wfi_stall();
    test_event_makes_wfe_noop();
    test_wfe_slice_does_not_rewind();
    test_wfi_slice_parks_after_wait();
    test_wfe_streak_throttles_in_accel_mode();
    test_reason_values_distinct();
    std::printf("p2_wfe_yield_test: %s (%d checks, %d failures)\n",
                g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
