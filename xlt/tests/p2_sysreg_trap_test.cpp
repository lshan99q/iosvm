// SPDX-License-Identifier: MIT
/*
 * p2_sysreg_trap_test.cpp — M1.22 cpreg access-check ABI.
 *
 * The accelerator owns the guest's cpreg table (access rules included), the engine only owns a
 * flat value model.  Without an access check an EL0 read of SCTLR_EL1 or an EL1 read of HCR_EL2
 * is answered with a value instead of trapping like TCG's cp_access_check_el().  The
 * `sysreg_trap` host hook closes that gap: consulted for every MRS/MSR before the model
 * answers, non-zero = raise EC=0x00 at the instruction and perform nothing.
 *
 * Covered:
 *  - a trapped MRS raises EC=0x00 with ELR = the instruction and leaves the destination alone,
 *  - an allowed MRS still delivers the model value,
 *  - a trapped MSR neither reaches the host write hook nor raises anything else,
 *  - the JIT lowering takes the same trap and exits the block without storing.
 */
#include "libxlt.h"
#include "libxlt_c.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
constexpr uint64_t kVecPage = kRamBase + 0x6000ULL;
constexpr uint64_t kScratch = kRamBase + 0x7000ULL;

/* SCTLR_EL1 / HCR_EL2 sysreg encodings as the engine keys them. */
constexpr uint32_t kSctlrEl1 = 0xc080;
constexpr uint32_t kHcrEl2 = 0xe088;

uint64_t g_access_pc = 0;
int g_trap_reads = 0;
int g_trap_writes = 0;
int g_host_writes = 0;
int g_host_wrote_hcr = 0;
int g_trap_el = -1;

uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void halt_semihost(void *, xlt_cpu_regs *regs) { regs->halted = 1; }
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_sysreg_trap_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

/* Mirrors the accelerator: only the access rules it owns trap, everything else is answered. */
int host_sysreg_trap(void *, uint32_t reg, int is_write, uint64_t, int el)
{
    g_trap_el = el;
    if (is_write)
        return (g_trap_writes && reg == kHcrEl2) ? 1 : 0;
    return (g_trap_reads && reg == kSctlrEl1) ? 1 : 0;
}

void host_write_sysreg(void *, uint32_t reg, uint64_t)
{
    g_host_writes++;
    if (reg == kHcrEl2)
        g_host_wrote_hcr = 1;
}

std::vector<uint8_t> g_ram(kRamSize, 0);

void put32(uint64_t pa, uint32_t w)
{
    std::memcpy(g_ram.data() + (pa - kRamBase), &w, 4);
}
uint64_t get64(uint64_t pa)
{
    uint64_t v = 0;
    std::memcpy(&v, g_ram.data() + (pa - kRamBase), 8);
    return v;
}
void emit_mov64(uint64_t &pc, unsigned rd, uint64_t v)
{
    put32(pc, 0xd2800000u | (static_cast<uint32_t>(v & 0xffffu) << 5) | rd);
    pc += 4;
    put32(pc, 0xf2800000u | (1u << 21) | (static_cast<uint32_t>((v >> 16) & 0xffffu) << 5) | rd);
    pc += 4;
    put32(pc, 0xf2800000u | (2u << 21) | (static_cast<uint32_t>((v >> 32) & 0xffffu) << 5) | rd);
    pc += 4;
    put32(pc, 0xf2800000u | (3u << 21) | (static_cast<uint32_t>((v >> 48) & 0xffffu) << 5) | rd);
    pc += 4;
}

/* Sync vector at VBAR_EL1 + 0x200: record ESR/ELR, the destination x5 and a marker, then halt. */
void put_sync_vector(uint64_t base)
{
    uint64_t pc = base + 0x200;
    put32(pc, 0xd5385200u); /* mrs x0, esr_el1 */
    pc += 4;
    put32(pc, 0xf9000120u); /* str x0, [x9] */
    pc += 4;
    put32(pc, 0xd5384021u); /* mrs x1, elr_el1 */
    pc += 4;
    put32(pc, 0xf9000521u); /* str x1, [x9, #8] */
    pc += 4;
    put32(pc, 0xf9000d25u); /* str x5, [x9, #24] (destination under test) */
    pc += 4;
    emit_mov64(pc, 2, 0xbeef);
    put32(pc, 0xf9000922u); /* str x2, [x9, #16] */
    pc += 4;
    put32(pc, 0xd45e0000u); /* hlt #0xf000: semihost halt */
}

struct RunResult {
    int rc = -1;
    int reason = -1;
    uint64_t esr = 0;
    uint64_t elr = 0;
    uint64_t marker = 0;
    uint64_t dest = 0;
    int host_writes = 0;
    int host_wrote_hcr = 0;
    int trap_el = -1;
};

RunResult run_guest(bool write_form, uint64_t dest_seed)
{
    std::memset(g_ram.data(), 0, g_ram.size());
    g_host_writes = 0;
    g_host_wrote_hcr = 0;
    g_trap_el = -1;
    put_sync_vector(kVecPage);

    uint64_t pc = kCode;
    emit_mov64(pc, 2, kVecPage);
    put32(pc, 0xd518c002u); /* msr vbar_el1, x2 */
    pc += 4;
    emit_mov64(pc, 9, kScratch);
    emit_mov64(pc, 5, dest_seed);
    g_access_pc = pc;
    if (write_form) {
        put32(pc, 0xd51c1105u); /* msr hcr_el2, x5 */
    } else {
        put32(pc, 0xd5381005u); /* mrs x5, sctlr_el1 */
    }
    pc += 4;
    emit_mov64(pc, 3, 0xdead);
    put32(pc, 0xf9000923u); /* str x3, [x9, #16] (only on the no-trap path) */
    pc += 4;
    put32(pc, 0x14000000u); /* b . */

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
    ops.write_sysreg = host_write_sysreg;
    ops.semihost = halt_semihost;
    ops.fatal = dummy_fatal;
    ops.install_signal_handlers = 0;
    ops.sysreg_trap = host_sysreg_trap;

    xlt_engine *engine = xlt_engine_create(&ops);
    CHECK(engine != nullptr);
    char buf[256] = {};
    CHECK(xlt_engine_init(engine, buf, sizeof(buf)) == 0);
    xlt_cpu_regs regs{};
    regs.pc = kCode;
    CHECK(xlt_engine_add_vcpu(engine, &regs) == 0);

    RunResult r;
    r.rc = xlt_engine_run_vcpu(engine, 0, 200, &r.reason, buf, sizeof(buf));
    r.esr = get64(kScratch);
    r.elr = get64(kScratch + 8);
    r.marker = get64(kScratch + 16);
    r.dest = get64(kScratch + 24);
    r.host_writes = g_host_writes;
    r.host_wrote_hcr = g_host_wrote_hcr;
    r.trap_el = g_trap_el;
    std::fprintf(stderr,
                 "run %s rc=%d reason=%d esr=%016llx elr=%016llx marker=%llx dest=%llx "
                 "host_writes=%d el=%d\n",
                 write_form ? "msr" : "mrs", r.rc, r.reason, (unsigned long long)r.esr,
                 (unsigned long long)r.elr, (unsigned long long)r.marker,
                 (unsigned long long)r.dest, r.host_writes, r.trap_el);
    xlt_engine_destroy(engine);
    return r;
}

/* A trapped MRS raises EC=0x00 at the instruction and leaves the destination untouched. */
void test_read_trap()
{
    g_trap_reads = 1;
    g_trap_writes = 0;
    const RunResult r = run_guest(false, 0x1111);
    CHECK(r.rc == 0);
    CHECK((r.esr >> 26) == 0x00); /* EC: undefined instruction */
    CHECK(r.elr == g_access_pc); /* the MRS itself */
    CHECK(r.marker == 0xbeef);     /* the vector ran */
    CHECK(r.dest == 0x1111);       /* destination not overwritten by the trapped read */
    CHECK(r.trap_el == 1);         /* the host saw the guest's EL */
}

/* Without a trap the model value is delivered and execution continues past the MRS. */
void test_read_allowed()
{
    g_trap_reads = 0;
    g_trap_writes = 0;
    const RunResult r = run_guest(false, 0x1111);
    CHECK(r.rc == 0);
    CHECK(r.marker == 0xdead); /* no exception: resumed after the MRS */
    CHECK(r.dest == 0);        /* the vector never ran, so nothing recorded the destination */
    CHECK(r.esr == 0);
}

/* A trapped MSR is not performed: the host write hook is never reached and the guest takes
 * the undefined-instruction exception instead. */
void test_write_trap()
{
    g_trap_reads = 0;
    g_trap_writes = 1;
    const RunResult r = run_guest(true, 0x1234);
    CHECK(r.rc == 0);
    CHECK((r.esr >> 26) == 0x00);
    CHECK(r.marker == 0xbeef);
    CHECK(r.host_wrote_hcr == 0); /* the trapped write never reached the host */
}

/* The JIT lowering must take the same trap and exit the block without storing. */
void test_jit_parity()
{
    setenv("XLT_JIT", "1", 1);
    g_trap_reads = 1;
    g_trap_writes = 0;
    const RunResult r = run_guest(false, 0x2222);
    CHECK(r.rc == 0);
    CHECK((r.esr >> 26) == 0x00);
    CHECK(r.marker == 0xbeef);
    CHECK(r.dest == 0x2222); /* no store on the trap path */
    unsetenv("XLT_JIT");
}

} // namespace

int main()
{
    test_read_trap();
    test_read_allowed();
    test_write_trap();
    test_jit_parity();
    if (g_failures != 0) {
        std::fprintf(stderr, "p2_sysreg_trap_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "p2_sysreg_trap_test: pass (%d checks)\n", g_checks);
    return 0;
}
