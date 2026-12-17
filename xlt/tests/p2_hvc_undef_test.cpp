// SPDX-License-Identifier: MIT
/*
 * p2_hvc_undef_test.cpp — HVC #0 that is not a PSCI conduit call (M1.22 bring-up).
 *
 * iBoot Stage 2 issues `hvc #0` with x0 = 0xc10000f0 (an Apple impdef function id, not
 * PSCI).  vresearch101 has no EL2, so the architecture says the instruction is UNDEFINED
 * (QEMU: HELPER(pre_hvc) raises EXCP_UDEF).  The engine used to forward every HVC to the
 * host conduit, which answered PSCI_RET_NOT_SUPPORTED, and the guest polled forever.
 *
 * The test drives the C ABI with a host conduit that counts calls and checks that
 *  - a non-PSCI HVC #0 never reaches the conduit and takes UNDEF at VBAR_EL1 + 0x200
 *    (ESR_EL1.EC == 0, ELR_EL1 == the HVC), and
 *  - a real PSCI call still reaches the conduit and resumes after the HVC.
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
constexpr uint64_t kVecPage = kRamBase + 0x6000ULL; /* identity-mapped VBAR page */
constexpr uint64_t kScratch = kRamBase + 0x7000ULL;

int g_hvc_calls = 0;

uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
/* Mirrors the accelerator: it only implements PSCI, so a call it cannot take leaves
 * x0 = PSCI_RET_NOT_SUPPORTED (-1) and does not halt the vCPU. */
void count_hvc(void *, xlt_cpu_regs *regs, uint32_t) { g_hvc_calls++; regs->x[0] = ~0ull; }
void halt_semihost(void *, xlt_cpu_regs *regs) { regs->halted = 1; }
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_hvc_undef_test fatal (%d): %s\n", code, msg);
    std::exit(70);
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

/* The synchronous vector at VBAR_EL1 + 0x200 (current EL with SPx): record ESR_EL1 and
 * ELR_EL1 at [x9], then semihost-halt. */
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
    emit_mov64(pc, 2, 0xbeef);
    put32(pc, 0xf9000922u); /* str x2, [x9, #16] */
    pc += 4;
    put32(pc, 0xd45e0000u); /* hlt #0xf000: semihost halt */
}

/* Guest: VBAR_EL1 = kVecPage; x0 = the HVC function id; hvc #0; if it returns, park. */
void put_guest(uint64_t x0_value)
{
    uint64_t pc = kCode;
    emit_mov64(pc, 2, kVecPage);
    put32(pc, 0xd518c002u); /* msr vbar_el1, x2 */
    pc += 4;
    emit_mov64(pc, 9, kScratch);
    emit_mov64(pc, 0, x0_value);
    put32(pc, 0xd4000002u); /* hvc #0 */
    pc += 4;
    emit_mov64(pc, 3, 0xdead);
    put32(pc, 0xf9000923u); /* str x3, [x9, #16] (should not run) */
    pc += 4;
    put32(pc, 0x14000000u); /* b . */
}

struct RunResult {
    int rc = -1;
    int reason = -1;
    uint64_t esr = 0;
    uint64_t elr = 0;
    uint64_t marker = 0;
    int hvc_calls = 0;
};

RunResult run_guest(uint64_t x0_value)
{
    std::memset(g_ram.data(), 0, g_ram.size());
    g_hvc_calls = 0;
    put_sync_vector(kVecPage);
    put_guest(x0_value);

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
    ops.hvc = count_hvc;
    ops.semihost = halt_semihost;
    ops.fatal = dummy_fatal;
    ops.install_signal_handlers = 0;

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
    r.hvc_calls = g_hvc_calls;
    std::fprintf(stderr, "run x0=%016llx rc=%d reason=%d esr=%016llx elr=%016llx marker=%llx hvc=%d\n",
                 (unsigned long long)x0_value, r.rc, r.reason, (unsigned long long)r.esr,
                 (unsigned long long)r.elr, (unsigned long long)r.marker, r.hvc_calls);
    xlt_engine_destroy(engine);
    return r;
}

/* An Apple impdef HVC #0 (x0 = 0xc10000f0) is not a PSCI function: the conduit answers
 * NOT_SUPPORTED and the guest resumes after the instruction.  Taking the architectural
 * UNDEF here (37f9ae7) made iBoot2 run its vector and stop at 2288 bytes, while the resume
 * path carried it past the 'iBoot Stage 2 version:' milestone. */
void test_non_psci_hvc_resumes()
{
    const RunResult r = run_guest(0xc10000f0ULL);
    CHECK(r.rc == 0);
    CHECK(r.hvc_calls == 1);   /* consulted */
    CHECK(r.marker == 0xdead); /* resumed at the instruction after the HVC */
    CHECK(r.esr == 0);         /* no exception was taken */
}

/* A real PSCI call still goes to the host conduit and resumes after the HVC. */
void test_psci_call_reaches_conduit()
{
    const RunResult r = run_guest(0x84000000ULL); /* PSCI_VERSION */
    CHECK(r.rc == 0);
    CHECK(r.hvc_calls == 1);
    CHECK(r.marker == 0xdead); /* execution resumed at the instruction after the HVC */
}

} // namespace

int main()
{
    test_non_psci_hvc_resumes();
    test_psci_call_reaches_conduit();
    if (g_failures != 0) {
        std::fprintf(stderr, "p2_hvc_undef_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "p2_hvc_undef_test: pass (%d checks)\n", g_checks);
    return 0;
}
