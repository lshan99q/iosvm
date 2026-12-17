// SPDX-License-Identifier: MIT
/*
 * p2_lse_atomic_smp_test.cpp — M1.32cg (t171): guest LSE atomics are one host atomic on the
 * shared RAM window, in the P2 interpreter and in JIT blocks alike.
 *
 * The QEMU accelerator runs one engine (one LibXlt / P2Engine) per vCPU; all of them share the
 * same RAM bytes.  Every vCPU engine translates and CALLs through the same slow path, so a
 * guest LSE read-modify-write must be a single host atomic on that backing store.  The legacy
 * lowering split it into load + op + store: two vCPUs could both read the same old word and
 * lose an update (or tear a 16-byte CASP pair).
 *
 * Two host threads, two engines, one RAM window.  Each thread runs a tight guest loop of one
 * LSE form against the same words; the final memory must equal the serial total.
 *   1. LDADD.x/w/h/b : both threads add 1 per iteration  -> count == 2 * iterations.
 *   2. LDSET.x       : each thread ORs its own mask      -> union of the masks.
 *   3. LDCLR.x       : each thread clears its own mask   -> all bits cleared.
 *   4. LDEOR.x (even iterations)                         -> initial value.
 *   5. CAS.x/w       : increment loop                    -> count == 2 * iterations.
 *   6. CASP.x/w      : pair increment loop               -> both halves == 2 * iterations.
 * Each case runs for the interpreter (two P2Engines) and the JIT (two LibXlt engines).
 */
#include "libxlt.h"
#include "p2.h"
#include "xlt.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <thread>
#include <vector>

using namespace xlt;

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
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kCode = kRamBase + 0x1000;
constexpr uint64_t kData = kRamBase + 0x10000;
constexpr uint64_t kIters = 200000; /* per thread; even, so LDEOR's toggles cancel */
constexpr uint32_t kHlt = 0xd4400000u;

uint8_t *g_ram = nullptr;

/* ---- instruction encoders ------------------------------------------------------------- */

unsigned enc_size(unsigned bytes)
{
    unsigned sc = 0;
    while ((1u << sc) < bytes)
        ++sc;
    return sc;
}

/* LDADD-family: size 111000 A R 1 Rs opc 00 Rn Rt. */
uint32_t enc_lse_rmw(unsigned bytes, unsigned opc, unsigned rs, unsigned rn, unsigned rt,
                     unsigned order)
{
    const unsigned a = (order & 1u) ? 1u : 0u;
    const unsigned r = (order & 2u) ? 1u : 0u;
    return (enc_size(bytes) << 30) | (0x38u << 24) | (a << 23) | (r << 22) | (1u << 21) |
           (rs << 16) | (opc << 12) | (rn << 5) | rt;
}

/* CAS: size 001000 1 A 1 Rs o0 11111 Rn Rt. */
uint32_t enc_cas(unsigned bytes, unsigned rs, unsigned rn, unsigned rt, unsigned order)
{
    const unsigned a = (order & 1u) ? 1u : 0u;
    const unsigned r = (order & 2u) ? 1u : 0u;
    return (enc_size(bytes) << 30) | 0x08000000u | (1u << 23) | (a << 22) | (1u << 21) |
           (rs << 16) | (r << 15) | (0x1fu << 10) | (rn << 5) | rt;
}

/* CASP: size bit 30 selects 8-byte pairs; Rt (pair) is encoded at bit 16. */
uint32_t enc_casp(unsigned bytes, unsigned rs, unsigned rn, unsigned rt, unsigned order)
{
    const unsigned a = (order & 1u) ? 1u : 0u;
    const unsigned r = (order & 2u) ? 1u : 0u;
    const unsigned szb = bytes == 8 ? 1u : 0u;
    return (szb << 30) | 0x08000000u | (a << 22) | (1u << 21) | (rs << 16) | (r << 15) |
           (0x1fu << 10) | (rn << 5) | rt;
}

uint32_t enc_ldr_x(unsigned rt, unsigned rn, unsigned byte_off)
{
    return 0xf9400000u | (((byte_off >> 3) & 0xfffu) << 10) | (rn << 5) | rt;
}

uint32_t enc_ldr_w(unsigned rt, unsigned rn, unsigned byte_off)
{
    return 0xb9400000u | (((byte_off >> 2) & 0xfffu) << 10) | (rn << 5) | rt;
}

uint32_t enc_add_x(unsigned rd, unsigned rn, unsigned imm12)
{
    return 0x91000000u | ((imm12 & 0xfffu) << 10) | (rn << 5) | rd;
}

uint32_t enc_add_w(unsigned rd, unsigned rn, unsigned imm12)
{
    return 0x11000000u | ((imm12 & 0xfffu) << 10) | (rn << 5) | rd;
}

uint32_t enc_subs_x(unsigned rd, unsigned rn, unsigned imm12)
{
    return 0xf1000000u | ((imm12 & 0xfffu) << 10) | (rn << 5) | rd;
}

uint32_t enc_subs_w(unsigned rd, unsigned rn, unsigned imm12)
{
    return 0x71000000u | ((imm12 & 0xfffu) << 10) | (rn << 5) | rd;
}

/* cmp xN, xM / cmp wN, wM */
uint32_t enc_cmp_x(unsigned rn, unsigned rm)
{
    return 0xeb00001fu | (rm << 16) | (rn << 5);
}
uint32_t enc_cmp_w(unsigned rn, unsigned rm)
{
    return 0x6b00001fu | (rm << 16) | (rn << 5);
}

/* mov xD, xM (ORR xD, xzr, xM) / mov wD, wM */
uint32_t enc_mov_x(unsigned rd, unsigned rm)
{
    return 0xaa0003e0u | (rm << 16) | rd;
}
uint32_t enc_mov_w(unsigned rd, unsigned rm)
{
    return 0x2a0003e0u | (rm << 16) | rd;
}

/* B.cond with a signed instruction offset. */
uint32_t enc_bcond(unsigned cond, int off_insns)
{
    return 0x54000000u | ((static_cast<unsigned>(off_insns) & 0x7ffffu) << 5) | (cond & 0xfu);
}

/* ---- host ops ------------------------------------------------------------------------ */

uint64_t read_mem(void *, uint64_t addr, unsigned size)
{
    uint64_t v = 0;
    if (addr >= kRamBase && addr + size <= kRamBase + kRamSize)
        std::memcpy(&v, g_ram + (addr - kRamBase), size);
    return v;
}

void write_mem(void *, uint64_t addr, uint64_t value, unsigned size)
{
    if (addr >= kRamBase && addr + size <= kRamBase + kRamSize)
        std::memcpy(g_ram + (addr - kRamBase), &value, size);
}

void semihost(void *, CpuRegs *regs) { regs->halted = 1; }
void fatal(void *, const char *, int) { std::abort(); }

HostOps make_ops()
{
    HostOps ops{};
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.semihost = semihost;
    ops.fatal = fatal;
    return ops;
}

uint64_t read64(uint64_t addr)
{
    uint64_t v = 0;
    std::memcpy(&v, g_ram + (addr - kRamBase), 8);
    return v;
}

void write64(uint64_t addr, uint64_t v)
{
    std::memcpy(g_ram + (addr - kRamBase), &v, 8);
}

void install_program(const std::vector<uint32_t> &code)
{
    std::memcpy(g_ram + (kCode - kRamBase), code.data(), code.size() * sizeof(uint32_t));
}

/* ---- guest programs ------------------------------------------------------------------ */

/* Loop: <lse x1, x3, [x0]>; subs x2, x2, #1; b.ne loop; hlt.  x0 = target, x1 = source,
 * x2 = iteration count (set by the harness, together with pc = kCode). */
std::vector<uint32_t> rmw_prog(unsigned bytes, unsigned opc, unsigned order)
{
    return {enc_lse_rmw(bytes, opc, 1, 0, 3, order), enc_subs_x(2, 2, 1), enc_bcond(1, -2), kHlt};
}

/* CAS increment loop (64-bit): retry until the compare-swap succeeds, then count. */
std::vector<uint32_t> cas_prog_x()
{
    return {enc_ldr_x(3, 0, 0),          /* x3 = old */
            enc_add_x(4, 3, 1),          /* x4 = old + 1 */
            enc_mov_x(5, 3),             /* x5 = expected */
            enc_cas(8, 5, 0, 4, 3),      /* cas x5, x4, [x0]; x5 = old memory */
            enc_cmp_x(5, 3),             /* success iff x5 == the loaded old value */
            enc_bcond(1, -5),            /* b.ne retry */
            enc_subs_x(2, 2, 1),
            enc_bcond(1, -7),
            kHlt};
}

/* CAS increment loop (32-bit). */
std::vector<uint32_t> cas_prog_w()
{
    return {enc_ldr_w(3, 0, 0),
            enc_add_w(4, 3, 1),
            enc_mov_w(5, 3),
            enc_cas(4, 5, 0, 4, 3),
            enc_cmp_w(5, 3),
            enc_bcond(1, -5),
            enc_subs_w(2, 2, 1),
            enc_bcond(1, -7),
            kHlt};
}

/* CASP increment loop, 8-byte halves: both halves are incremented; retry on a mismatch. */
std::vector<uint32_t> casp_prog_x()
{
    return {enc_ldr_x(6, 0, 0),          /* x6 = old lo */
            enc_ldr_x(7, 0, 8),          /* x7 = old hi */
            enc_mov_x(8, 6),             /* expected lo (x8, x9) */
            enc_mov_x(9, 7),             /* expected hi */
            enc_add_x(10, 6, 1),         /* new lo (x10, x11) */
            enc_add_x(11, 7, 1),         /* new hi */
            enc_casp(8, 8, 0, 10, 3),    /* caspal x8, x9, x10, x11, [x0] */
            enc_cmp_x(8, 6),
            enc_bcond(1, -8),            /* b.ne retry */
            enc_cmp_x(9, 7),
            enc_bcond(1, -10),           /* b.ne retry */
            enc_subs_x(2, 2, 1),
            enc_bcond(1, -12),
            kHlt};
}

/* CASP increment loop, 4-byte halves. */
std::vector<uint32_t> casp_prog_w()
{
    return {enc_ldr_w(6, 0, 0),
            enc_ldr_w(7, 0, 4),
            enc_mov_w(8, 6),
            enc_mov_w(9, 7),
            enc_add_w(10, 6, 1),
            enc_add_w(11, 7, 1),
            enc_casp(4, 8, 0, 10, 3),
            enc_cmp_w(8, 6),
            enc_bcond(1, -8),
            enc_cmp_w(9, 7),
            enc_bcond(1, -10),
            enc_subs_w(2, 2, 1),
            enc_bcond(1, -12),
            kHlt};
}

/* ---- engine drivers ------------------------------------------------------------------ */

struct InterpWorker {
    HostOps ops;
    CpuRegs regs{};
    std::unique_ptr<P2Engine> engine;

    explicit InterpWorker(const HostOps &o) : ops(o)
    {
        engine.reset(new P2Engine(&ops, &regs));
        engine->make_current();
    }

    void make_current() { engine->make_current(); }

    bool run()
    {
        engine->make_current();
        std::string err;
        uint64_t n = 0;
        while (!regs.halted && n < 64 * kIters) {
            if (engine->step_one(&err) != 0)
                return false;
            ++n;
        }
        return regs.halted != 0;
    }
};

struct JitWorker {
    HostOps ops;
    CpuRegs regs{};
    std::unique_ptr<LibXlt> lib;

    explicit JitWorker(const HostOps &o) : ops(o) { lib.reset(new LibXlt(ops)); }

    void make_current() {}

    bool init()
    {
        std::string err;
        return lib->init(&err);
    }

    bool run()
    {
        std::string err;
        Stats stats{};
        const int rc = lib->run(&regs, 0, false, &stats, &err);
        return rc == 0 && regs.halted != 0;
    }
};

/* One race: two workers (same kind) on two host threads, kicked off together. */
template <typename Worker>
void race(const std::vector<uint32_t> &prog, const uint64_t init_mem[2], const uint64_t src[2],
          bool casp, uint64_t &out_lo, uint64_t &out_hi)
{
    HostOps ops = make_ops();
    install_program(prog);
    write64(kData, init_mem[0]);
    write64(kData + 8, init_mem[1]);

    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<bool> ok{true};
    Worker w0(ops), w1(ops);
    for (int i = 0; i < 2 && ok.load(); i++) {
        Worker &w = i == 0 ? w0 : w1;
        w.regs.pc = kCode;
        w.regs.x[0] = kData;
        w.regs.x[1] = src[i];
        w.regs.x[2] = kIters;
    }
    if constexpr (std::is_same<Worker, JitWorker>::value) {
        if (!w0.init() || !w1.init()) {
            ok.store(false);
            out_lo = out_hi = 0;
            return;
        }
    }
    auto thread_fn = [&](Worker &w) {
        w.make_current();
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire))
            std::this_thread::yield();
        if (!w.run())
            ok.store(false);
    };
    std::thread t0([&] { thread_fn(w0); });
    std::thread t1([&] { thread_fn(w1); });
    while (ready.load() < 2)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);
    t0.join();
    t1.join();
    CHECK(ok.load());
    (void)casp;
    out_lo = read64(kData);
    out_hi = read64(kData + 8);
}

/* ---- cases --------------------------------------------------------------------------- */

const uint64_t kMask64 = ~0ull;

void run_case(const char *name, const std::vector<uint32_t> &prog, uint64_t init_lo,
              uint64_t init_hi, uint64_t src0, uint64_t src1, uint64_t expect_lo,
              uint64_t expect_hi, bool is_casp)
{
    for (int jit = 0; jit < 2; jit++) {
        const uint64_t inits[2] = {init_lo, init_hi};
        const uint64_t srcs[2] = {src0, src1};
        uint64_t lo = 0, hi = 0;
        if (jit == 0)
            race<InterpWorker>(prog, inits, srcs, is_casp, lo, hi);
        else
            race<JitWorker>(prog, inits, srcs, is_casp, lo, hi);
        if (lo != expect_lo || (is_casp && hi != expect_hi)) {
            std::fprintf(stderr,
                         "FAIL %s (%s): got lo=%016llx hi=%016llx want lo=%016llx hi=%016llx\n",
                         name, jit ? "jit" : "p2", (unsigned long long)lo, (unsigned long long)hi,
                         (unsigned long long)expect_lo, (unsigned long long)expect_hi);
            ++g_checks;
            ++g_failures;
        } else {
            ++g_checks;
        }
    }
}

void test_rmw_words()
{
    const uint64_t n = kIters;
    /* LDADD: counter reaches 2*iterations. */
    run_case("ldadd.x", rmw_prog(8, 0, 3), 0, 0, 1, 1, 2 * n, 0, false);
    /* 4/2/1-byte adds must stay within their field (neighbour bytes keep the pattern). */
    run_case("ldadd.w", rmw_prog(4, 0, 3), 0xffffffff00000000ULL, 0, 1, 1,
             0xffffffff00000000ULL | ((2 * n) & 0xffffffffULL), 0, false);
    run_case("ldadd.h", rmw_prog(2, 0, 3), 0xaaaaaaaaaaaaaaaaULL, 0, 1, 1,
             (0xaaaaaaaaaaaaaaaaULL & ~0xffffULL) |
                 ((0xaaaaaaaaULL + 2 * n) & 0xffffULL), 0, false);
    run_case("ldadd.b", rmw_prog(1, 0, 3), 0x5555555555555500ULL, 0, 1, 1,
             (0x5555555555555500ULL & ~0xffULL) | ((2 * n) & 0xffULL), 0, false);
    /* LDSET / LDCLR / LDEOR: each thread owns a mask. */
    run_case("ldset.x", rmw_prog(8, 3, 3), 0, 0, 0xaaaaaaaaaaaaaaaaULL, 0x5555555555555555ULL,
             0xffffffffffffffffULL, 0, false);
    run_case("ldclr.x", rmw_prog(8, 1, 3), kMask64, 0, 0xffffffff00000000ULL, 0x00000000ffffffffULL,
             0, 0, false);
    run_case("ldeor.x", rmw_prog(8, 2, 3), 0x0123456789abcdefULL, 0, 0xaaaaaaaaaaaaaaaaULL,
             0x5555555555555555ULL, 0x0123456789abcdefULL, 0, false);
}

void test_cas()
{
    const uint64_t n = kIters;
    run_case("cas.x", cas_prog_x(), 0, 0, 0, 0, 2 * n, 0, false);
    run_case("cas.w", cas_prog_w(), 0xdeadbeef00000000ULL, 0, 0, 0,
             0xdeadbeef00000000ULL | ((2 * n) & 0xffffffffULL), 0, false);
    run_case("casp.x", casp_prog_x(), 0, 0, 0, 0, 2 * n, 2 * n, true);
    /* 32-bit CASP operates on the 8-byte pair at kData (lo word at kData, hi word at
     * kData+4); the separate qword at kData+8 is never touched by the pair update. */
    run_case("casp.w", casp_prog_w(), 0, 0xdeadbeefdeadbeefULL, 0, 0,
             ((2 * n) & 0xffffffffULL) | (((2 * n) & 0xffffffffULL) << 32),
             0xdeadbeefdeadbeefULL, true);
}

void test_extra()
{
    const uint64_t n = kIters;
    /* acquire-only and release-only forms (the rest of the cases use acq_rel). */
    run_case("ldadd.x acq", rmw_prog(8, 0, 1), 0, 0, 1, 1, 2 * n, 0, false);
    run_case("ldadd.x rel", rmw_prog(8, 0, 2), 0, 0, 1, 1, 2 * n, 0, false);
    /* SWP: both threads swap the same value in, so the final word is the source value. */
    run_case("swp.x", rmw_prog(8, 8, 3), 0x1122334455667788ULL, 0, 0xfeedfacecafebeefULL,
             0xfeedfacecafebeefULL, 0xfeedfacecafebeefULL, 0, false);
    /* LDUMIN / LDSMAX: both threads converge on the source, so the count is exact. */
    run_case("umin.x", rmw_prog(8, 7, 3), 0xffffffffffffffffULL, 0, 0x30, 0x30, 0x30, 0, false);
    run_case("smax.x", rmw_prog(8, 4, 3), 0, 0, 0x30, 0x30, 0x30, 0, false);
    /* 4-byte LDSET / LDCLR / LDEOR: the upper word of the qword is never touched. */
    run_case("ldset.w", rmw_prog(4, 3, 3), 0, 0, 0xaaaaaaaaULL, 0x55555555ULL, 0xffffffffULL, 0,
             false);
    run_case("ldclr.w", rmw_prog(4, 1, 3), 0xffffffffffffffffULL, 0, 0xaaaaaaaaULL, 0x55555555ULL,
             0xffffffff00000000ULL, 0, false);
    /* LDEOR.W with even per-thread counts: each source XORs an even number of times, so the
     * word returns to its initial value (the same identity as the 64-bit LDEOR.X case). */
    run_case("ldeor.w", rmw_prog(4, 2, 3), 0xffffffffULL, 0, 0xaaaaaaaaULL, 0x55555555ULL,
             0xffffffffULL, 0, false);
}

} // namespace

int main()
{
    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr)
        return 2;
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");

    test_rmw_words();
    test_cas();
    test_extra();

    unsetenv("XLT_JIT_THRESHOLD");
    std::free(g_ram);
    if (g_failures == 0) {
        std::printf("p2_lse_atomic_smp_test: pass (%d checks)\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "p2_lse_atomic_smp_test: %d/%d checks failed\n", g_failures, g_checks);
    return 1;
}
