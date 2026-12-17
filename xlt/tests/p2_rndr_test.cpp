// SPDX-License-Identifier: MIT
/*
 * p2_rndr_test.cpp -- M1.28: FEAT_RNG RNDR/RNDRRS (the kernel's ccrng entropy source).
 *
 * The kernel reads RNDR (S3_3_C2_C4_2, sysreg 0xD922) / RNDRRS (0xD923) for its entropy.
 * Before this the engine's sysreg model did not know them: with the QEMU accelerator the
 * read reached the host trap path and raised EC=0x00, and ccrng's 32-byte request failed --
 * which the FIPS kernel POST's DRBG test reported as -4075.  The model must answer with a
 * value and report success in NZCV (all zero); a zero value or a stale Z=1 is a failure the
 * guest acts on.
 */
#include "libxlt.h"
#include "libxlt_c.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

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
constexpr uint64_t kRamSize = 4ULL << 20;
constexpr uint64_t kCode = kRamBase;

uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_halt(void *, xlt_cpu_regs *regs) { regs->halted = 1; }
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_rndr_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

std::vector<uint8_t> g_ram(kRamSize, 0);

void put32(uint64_t pa, uint32_t w)
{
    std::memcpy(g_ram.data() + (pa - kRamBase), &w, 4);
}

/* Guest: x0 = RNDR ; x1 = RNDRRS ; hlt #0xf000. */
void put_guest()
{
    uint64_t pc = kCode;
    put32(pc, 0xd53b2440u); /* mrs x0, rndr */
    pc += 4;
    put32(pc, 0xd53b2461u); /* mrs x1, rndrrs (Rd=1) */
    pc += 4;
    put32(pc, 0xd45e0000u); /* hlt #0xf000: semihost halt */
}

struct RunResult {
    int rc = -1;
    xlt_cpu_regs regs{};
    uint64_t x0 = 0;
    uint64_t x1 = 0;
    uint32_t nzcv = 0;
};

RunResult run_guest()
{
    std::memset(g_ram.data(), 0, g_ram.size());
    put_guest();

    xlt_ram_region region{};
    region.base = kRamBase;
    region.size = kRamSize;
    region.host = g_ram.data();
    region.exec = 1;
    region.readonly = 0;

    xlt_host_ops ops{};
    ops.ram_regions = &region;
    ops.ram_region_count = 1;
    ops.read_mem = dummy_read;
    ops.write_mem = dummy_write;
    ops.semihost = dummy_halt;
    ops.fatal = dummy_fatal;
    ops.install_signal_handlers = 0;

    xlt_engine *engine = xlt_engine_create(&ops);
    CHECK(engine != nullptr);
    char buf[256] = {};
    CHECK(xlt_engine_init(engine, buf, sizeof(buf)) == 0);
    xlt_cpu_regs regs{};
    regs.pc = kCode;
    RunResult r;
    r.rc = xlt_engine_run(engine, &regs, 100, buf, sizeof(buf));
    r.regs = regs;
    r.x0 = regs.x[0];
    r.x1 = regs.x[1];
    r.nzcv = regs.nzcv;
    std::fprintf(stderr, "run rc=%d halted=%u x0=%016llx x1=%016llx nzcv=%08x\n", r.rc,
                 r.regs.halted, (unsigned long long)r.x0, (unsigned long long)r.x1, r.nzcv);
    xlt_engine_destroy(engine);
    return r;
}

} // namespace

int main()
{
    const RunResult r = run_guest();
    CHECK(r.rc == 0);
    CHECK(r.regs.halted == 1); /* the semihost halt stopped the slice */
    /* The RNDR read must produce a non-zero value and the second read a different one. */
    CHECK(r.x0 != 0);
    CHECK(r.x1 != 0);
    CHECK(r.x0 != r.x1);
    /* Success is reported with NZCV all zero; the guest checks Z on failure. */
    CHECK((r.nzcv >> 28) == 0);

    if (g_failures == 0)
        std::printf("p2_rndr_test: all checks passed (%d)\n", g_checks);
    return g_failures == 0 ? 0 : 1;
}
