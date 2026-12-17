// SPDX-License-Identifier: MIT
/*
 * p2_smc_icache_test.cpp — M1.32w: self-modifying code and instruction-cache
 * maintenance on the JIT path (flat, MMU off).
 *
 * Covers the guest sequence XNU/iBoot use after patching code:
 *
 *     str  <new insn>, [<code addr>]
 *     dsb  ish
 *     ic   ivau, <code addr>        (and the ic iallu variant)
 *     dsb  ish
 *     isb
 *
 * The patched instruction sits more than 128 bytes into the target block, so the
 * dispatcher's code-fingerprint (first 128 bytes of the block's page) cannot see
 * the change: only the IC maintenance can retire the cached translated block.
 *
 * Cases:
 *   1. cooperative engine: hot block patched beyond the fingerprint, ic iallu.
 *   2. cooperative engine: same with ic ivau.
 *   3. isolated engine (the accelerator's per-vCPU mode): same with ic iallu.
 *      An isolated engine is absent from the process registry, so a broadcast-only
 *      "for_each_engine" reaches nobody - including the caller, whose own
 *      SoftTLB/translated-block cache this IC is supposed to flush.
 *   4. isolated engine: same with ic ivau (the VA-selective path).
 *   5. cooperative engine, two vCPUs (one LibXlt): vCPU0 patches and invalidates,
 *      vCPU1 must observe the new code on its next dispatch.
 *   6. a patch inside the first 128 bytes with no IC maintenance is still picked up
 *      by the per-dispatch fingerprint (documented behaviour on the JIT path).
 */
#include "libxlt.h"
#include "p2.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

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

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 0x100000ULL;
constexpr uint64_t kFunc = kRamBase + 0x2000;  /* long straight-line target block */
constexpr uint64_t kPatch = kRamBase + 0x3000; /* store + DSB + IC IALLU + DSB + ISB */
constexpr uint64_t kPatchIv = kRamBase + 0x3040;
constexpr uint64_t kFunc2 = kRamBase + 0x4000; /* short target (inside fp window) */

constexpr uint32_t kNop = 0xd503201fu;
constexpr uint32_t kHlt = 0xd4400000u;
constexpr uint32_t kMovz0_1 = 0xd2800020u;
constexpr uint32_t kMovz0_2 = 0xd2800040u;
constexpr uint32_t kStrX0X1 = 0xb9000020u; /* str w0,[x1] */
constexpr uint32_t kDsbIsh = 0xd5033b9fu;
constexpr uint32_t kIsb = 0xd5033fdfu;
constexpr uint32_t kIcIallu = 0xd508751fu; /* ic iallu */
constexpr uint32_t kIcIvauX1 = 0xd50b7521u;

/* 48 nops = 192 bytes before the patched instruction (> 128-byte fingerprint window). */
constexpr unsigned kFuncPad = 48;
constexpr uint64_t kPatchOff = kFuncPad * 4;

uint8_t *g_ram = nullptr;

void put32(uint64_t addr, uint32_t v)
{
    std::memcpy(g_ram + (addr - kRamBase), &v, 4);
}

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

void build_programs()
{
    std::memset(g_ram, 0, kRamSize);

    for (unsigned i = 0; i < kFuncPad; ++i)
        put32(kFunc + i * 4, kNop);
    put32(kFunc + kPatchOff, kMovz0_1);
    put32(kFunc + kPatchOff + 4, kHlt);

    /* kPatch: str x0,[x1]; dsb ish; ic iallu; dsb ish; isb; hlt */
    put32(kPatch + 0, kStrX0X1);
    put32(kPatch + 4, kDsbIsh);
    put32(kPatch + 8, kIcIallu);
    put32(kPatch + 12, kDsbIsh);
    put32(kPatch + 16, kIsb);
    put32(kPatch + 20, kHlt);

    /* kPatchIv: same but ic ivau, x1 */
    put32(kPatchIv + 0, kStrX0X1);
    put32(kPatchIv + 4, kDsbIsh);
    put32(kPatchIv + 8, kIcIvauX1);
    put32(kPatchIv + 12, kDsbIsh);
    put32(kPatchIv + 16, kIsb);
    put32(kPatchIv + 20, kHlt);

    put32(kFunc2 + 0, kMovz0_1);
    put32(kFunc2 + 4, kHlt);
}

/* LibXlt keeps the CpuRegs pointer registered by its first run. */
CpuRegs g_regs{};

bool run_at(LibXlt *lib, uint64_t pc, uint64_t x0, uint64_t x1, CpuRegs *regs)
{
    std::memset(regs, 0, sizeof(*regs));
    regs->pc = pc;
    regs->x[0] = x0;
    regs->x[1] = x1;
    std::string err;
    Stats stats{};
    const int rc = lib->run(regs, 0, false, &stats, &err);
    if (rc != 0) {
        std::fprintf(stderr, "run error at pc=%llx: %s\n", (unsigned long long)pc, err.c_str());
        return false;
    }
    return regs->halted != 0;
}

/* Run the target block so it is translated and hot, patch the instruction beyond the
 * fingerprint window through the guest patch program, then run the target again.
 * Returns the x0 value seen on the final run (or ~0 on a run error). */
uint64_t patch_and_rerun(const char *label, bool isolated, uint64_t patch_prog)
{
    build_programs();
    if (isolated)
        p2_set_isolated_engines(true);

    HostOps ops = make_ops();
    LibXlt lib(ops);
    std::string err;
    if (!lib.init(&err)) {
        std::fprintf(stderr, "%s: init failed: %s\n", label, err.c_str());
        if (isolated)
            p2_set_isolated_engines(false);
        return ~0ULL;
    }

    uint64_t seen = ~0ULL;
    for (int i = 0; i < 3; ++i) {
        if (!run_at(&lib, kFunc, 0, 0, &g_regs))
            break;
        seen = g_regs.x[0];
    }
    CHECK(seen == 1);

    if (!run_at(&lib, patch_prog, kMovz0_2, kFunc + kPatchOff, &g_regs)) {
        if (isolated)
            p2_set_isolated_engines(false);
        return ~0ULL;
    }

    if (!run_at(&lib, kFunc, 0, 0, &g_regs)) {
        if (isolated)
            p2_set_isolated_engines(false);
        return ~0ULL;
    }
    seen = g_regs.x[0];

    if (isolated)
        p2_set_isolated_engines(false);
    return seen;
}

/* Two cooperative vCPUs on one LibXlt: vCPU0 patches and invalidates the shared code page;
 * vCPU1's already-compiled block must be retired too. */
uint64_t two_vcpu_patch()
{
    build_programs();
    HostOps ops = make_ops();
    LibXlt lib(ops);
    std::string err;
    if (!lib.init(&err)) {
        std::fprintf(stderr, "two_vcpu: init failed: %s\n", err.c_str());
        return ~0ULL;
    }

    static CpuRegs r0{};
    static CpuRegs r1{};
    std::memset(&r0, 0, sizeof(r0));
    std::memset(&r1, 0, sizeof(r1));
    if (lib.add_vcpu(&r0) != 0 || lib.add_vcpu(&r1) != 1) {
        std::fprintf(stderr, "two_vcpu: add_vcpu failed\n");
        return ~0ULL;
    }

    Stats stats{};
    int reason = 0;
    r0.halted = 0;
    r0.pc = kFunc;
    if (lib.run_vcpu(0, 0, &reason, &err) != 0 || r0.x[0] != 1) {
        std::fprintf(stderr, "two_vcpu: vcpu0 first run failed (%s)\n", err.c_str());
        return ~0ULL;
    }
    r1.halted = 0;
    r1.pc = kFunc;
    if (lib.run_vcpu(1, 0, &reason, &err) != 0 || r1.x[0] != 1) {
        std::fprintf(stderr, "two_vcpu: vcpu1 first run failed (%s)\n", err.c_str());
        return ~0ULL;
    }

    r0.halted = 0;
    r0.pc = kPatch;
    r0.x[0] = kMovz0_2;
    r0.x[1] = kFunc + kPatchOff;
    if (lib.run_vcpu(0, 0, &reason, &err) != 0) {
        std::fprintf(stderr, "two_vcpu: patch run failed (%s)\n", err.c_str());
        return ~0ULL;
    }

    r1.halted = 0;
    r1.pc = kFunc;
    r1.x[0] = 0;
    if (lib.run_vcpu(1, 0, &reason, &err) != 0) {
        std::fprintf(stderr, "two_vcpu: vcpu1 rerun failed (%s)\n", err.c_str());
        return ~0ULL;
    }
    (void)stats;
    return r1.x[0];
}

} // namespace

int main()
{
    g_ram = static_cast<uint8_t *>(std::malloc(kRamSize));
    if (g_ram == nullptr)
        return 2;

    /* Force the JIT for every block and keep the flat (MMU-off) path. */
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_JIT_MMU");
    unsetenv("XLT_P2_FORCE");
    unsetenv("XLT_MMU_JIT");
    p2_set_isolated_engines(false);

    /* 1. cooperative + ic iallu */
    CHECK(patch_and_rerun("coop-iallu", false, kPatch) == 2);
    /* 2. cooperative + ic ivau */
    CHECK(patch_and_rerun("coop-ivau", false, kPatchIv) == 2);
    /* 3. isolated + ic iallu: the caller's own engine must be invalidated too. */
    CHECK(patch_and_rerun("isolated-iallu", true, kPatch) == 2);
    /* 4. isolated + ic ivau */
    CHECK(patch_and_rerun("isolated-ivau", true, kPatchIv) == 2);
    /* 5. two cooperative vCPUs sharing the code page */
    CHECK(two_vcpu_patch() == 2);

    /* 6. A patch inside the fingerprint window needs no IC maintenance on the JIT path:
     * the dispatcher re-hashes the first 128 bytes of the block's page on every dispatch. */
    build_programs();
    {
        HostOps ops = make_ops();
        LibXlt lib(ops);
        std::string err;
        CHECK(lib.init(&err));
        CHECK(run_at(&lib, kFunc2, 0, 0, &g_regs));
        CHECK(g_regs.x[0] == 1);
        put32(kFunc2, kMovz0_2);
        CHECK(run_at(&lib, kFunc2, 0, 0, &g_regs));
        CHECK(g_regs.x[0] == 2);
    }

    std::free(g_ram);

    std::printf("p2_smc_icache_test: %d checks, %d failures\n", g_checks, g_failures);
    if (g_failures != 0) {
        std::fprintf(stderr, "p2_smc_icache_test: FAIL\n");
        return 1;
    }
    std::printf("p2_smc_icache_test: PASS\n");
    return 0;
}
