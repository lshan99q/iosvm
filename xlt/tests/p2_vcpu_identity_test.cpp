// SPDX-License-Identifier: MIT
/*
 * p2_vcpu_identity_test.cpp — M1.32al (t117): engine-level logical vCPU identity.
 *
 * bf77b54 computes MPIDR_EL1 as 0x80000000 | (cpu_index & 0xff) from P2Engine::cpu_index,
 * but the QEMU accelerator runs one LibXlt per guest vCPU: every xlt_engine has a single
 * local vCPU (index 0), and run_impl()/reset_vcpu() called set_cpu(0, 1).  So the real
 * VM's vCPU1 still reported MPIDR_EL1 = 0x80000000 (CPU0) and XNU's secondary-core reset
 * vector matched CPU0's CpuDataEntries / thread / stack.
 *
 * xlt_engine_set_vcpu_index(engine, index, count) pins the logical identity for such an
 * engine.  Two independent engines, each with one add_vcpu(), must report CPU0 and CPU1
 * respectively, the override must survive PSCI CPU_ON reset and apply to engines that
 * already exist, and the EXCREGS attribution line (cpu=) must show the logical number.
 *
 * M1.32be: the QEMU machine can give a core an mp-affinity different from its vCPU index
 * (the SEP core: cpu_index 2, mp-affinity 0).  MPIDR_EL1 must report the real mp-affinity,
 * so xlt_engine_set_mpidr_affinity() overrides only MPIDR_EL1 while the logical cpu_index
 * remains the routing identity (EXCREGS cpu= still shows 2).
 */
#include "libxlt.h"
#include "libxlt_c.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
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
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kCode = kRamBase;
constexpr uint64_t kVec = kRamBase + 0x6000ULL;

constexpr uint32_t kMrsMpidrX0 = 0xd53800a0u; /* mrs x0, mpidr_el1 */
constexpr uint32_t kMsrVbarX1 = 0xd518c001u;  /* msr vbar_el1, x1 */
constexpr uint32_t kBrk0 = 0xd4200000u;       /* brk #0 */
constexpr uint32_t kHltSemihost = 0xd45e0000u; /* hlt #0xf000: semihost halt */

uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void halt_semihost(void *, xlt_cpu_regs *regs) { regs->halted = 1; }
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_vcpu_identity_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

/* One engine = one local vCPU, the way the QEMU accelerator runs them. */
struct OneEngine {
    std::vector<uint8_t> ram;
    xlt_ram_region region{};
    xlt_host_ops ops{};
    xlt_engine *engine = nullptr;
    xlt_cpu_regs regs{};

    OneEngine() : ram(kRamSize, 0)
    {
        region.base = kRamBase;
        region.size = kRamSize;
        region.host = ram.data();
        region.exec = 1;
        region.readonly = 0;
        ops.ram_regions = &region;
        ops.ram_region_count = 1;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.semihost = halt_semihost;
        ops.fatal = dummy_fatal;
        ops.install_signal_handlers = 0;
        engine = xlt_engine_create(&ops);
        char buf[256] = {};
        if (engine == nullptr || xlt_engine_init(engine, buf, sizeof(buf)) != 0) {
            std::fprintf(stderr, "p2_vcpu_identity_test: engine init failed: %s\n", buf);
            std::exit(70);
        }
    }
    ~OneEngine()
    {
        if (engine != nullptr) {
            xlt_engine_destroy(engine);
        }
    }
    OneEngine(const OneEngine &) = delete;
    OneEngine &operator=(const OneEngine &) = delete;

    void put32(uint64_t pa, uint32_t w)
    {
        std::memcpy(ram.data() + (pa - kRamBase), &w, 4);
    }
    void emit_mov64(uint64_t &pc, unsigned rd, uint64_t v)
    {
        put32(pc, 0xd2800000u | (static_cast<uint32_t>(v & 0xffffu) << 5) | rd);
        pc += 4;
        put32(pc, 0xf2800000u | (1u << 21) | (static_cast<uint32_t>((v >> 16) & 0xffffu) << 5) |
                       rd);
        pc += 4;
        put32(pc, 0xf2800000u | (2u << 21) | (static_cast<uint32_t>((v >> 32) & 0xffffu) << 5) |
                       rd);
        pc += 4;
        put32(pc, 0xf2800000u | (3u << 21) | (static_cast<uint32_t>((v >> 48) & 0xffffu) << 5) |
                       rd);
        pc += 4;
    }
    /* mrs x0, mpidr_el1; hlt #0xf000 */
    void put_mpidr_guest()
    {
        uint64_t pc = kCode;
        put32(pc, kMrsMpidrX0);
        pc += 4;
        put32(pc, kHltSemihost);
    }
    /* VBAR = kVec; brk #0 -> EL1h sync vector at kVec+0x200 (semihost halt). */
    void put_brk_guest()
    {
        uint64_t pc = kCode;
        emit_mov64(pc, 1, kVec);
        put32(pc, kMsrVbarX1);
        pc += 4;
        put32(pc, kBrk0);
        pc += 4;
        put32(pc, kHltSemihost);
        put32(kVec + 0x200, kHltSemihost);
    }
    int run()
    {
        char buf[256] = {};
        int reason = -1;
        return xlt_engine_run_vcpu(engine, 0, 100, &reason, buf, sizeof(buf));
    }
};

/* Two independent engines, one local vCPU each: CPU0 -> 0x80000000, CPU1 -> 0x80000001.
 * The override is set before add_vcpu on the first engine and after add_vcpu on the second. */
void test_two_engines_mpidr()
{
    OneEngine e0;
    OneEngine e1;
    e0.put_mpidr_guest();
    e1.put_mpidr_guest();

    xlt_engine_set_vcpu_index(e0.engine, 0, 2); /* before add_vcpu */
    CHECK(xlt_engine_add_vcpu(e0.engine, &e0.regs) == 0);
    CHECK(xlt_engine_add_vcpu(e1.engine, &e1.regs) == 0);
    xlt_engine_set_vcpu_index(e1.engine, 1, 2); /* after add_vcpu */
    e0.regs.pc = kCode;
    e1.regs.pc = kCode;

    CHECK(e0.run() == 0);
    CHECK(e1.run() == 0);
    CHECK(e0.regs.halted != 0);
    CHECK(e1.regs.halted != 0);
    CHECK(e0.regs.x[0] == 0x80000000ULL);
    CHECK(e1.regs.x[0] == 0x80000001ULL);
}

/* PSCI CPU_ON reset must not clobber the override: an engine whose p2 is created inside
 * reset_vcpu() still reports its logical CPU number. */
void test_reset_keeps_identity()
{
    OneEngine e;
    e.put_mpidr_guest();
    CHECK(xlt_engine_add_vcpu(e.engine, &e.regs) == 0);
    xlt_engine_set_vcpu_index(e.engine, 1, 2);
    CHECK(xlt_engine_reset_vcpu(e.engine, 0) == 0);
    e.regs.pc = kCode;
    CHECK(e.run() == 0);
    CHECK(e.regs.halted != 0);
    CHECK(e.regs.x[0] == 0x80000001ULL);
}

/* The override applies to engines that already ran (p2 already exists). */
void test_override_after_run()
{
    OneEngine e;
    e.put_mpidr_guest();
    CHECK(xlt_engine_add_vcpu(e.engine, &e.regs) == 0);
    e.regs.pc = kCode;
    CHECK(e.run() == 0);
    CHECK(e.regs.x[0] == 0x80000000ULL); /* default: local index 0 */

    xlt_engine_set_vcpu_index(e.engine, 1, 2);
    e.regs.pc = kCode;
    e.regs.halted = 0;
    CHECK(e.run() == 0);
    CHECK(e.regs.x[0] == 0x80000001ULL);
}

/* Run one engine with XLT_EXC_REGS=1 and capture its stderr. */
std::string run_capturing_stderr(OneEngine &e)
{
    std::fflush(stderr);
    const int saved = dup(STDERR_FILENO);
    char path[] = "/tmp/xlt_vcpu_identity_XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0 || saved < 0) {
        std::fprintf(stderr, "p2_vcpu_identity_test: cannot capture stderr\n");
        std::exit(70);
    }
    unlink(path);
    dup2(fd, STDERR_FILENO);
    setenv("XLT_EXC_REGS", "1", 1);
    unsetenv("XLT_EXC_REGS_PC");
    unsetenv("XLT_EXC_TRACE");
    (void)e.run();
    std::fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);
    lseek(fd, 0, SEEK_SET);
    std::string out;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<std::size_t>(n));
    }
    close(fd);
    unsetenv("XLT_EXC_REGS");
    return out;
}

/* M1.32be: MPIDR_EL1 mp-affinity override.  The QEMU machine gives the SEP core
 * cpu_index 2 but mp-affinity 0, so guest code deriving per-CPU addresses from MPIDR_EL1
 * must see 0x80000000.  The override only changes MPIDR_EL1; the logical cpu_index stays
 * the routing identity (EXCREGS attribution below is still cpu=2). */
void test_mpidr_affinity_override()
{
    OneEngine e;
    e.put_mpidr_guest();
    CHECK(xlt_engine_add_vcpu(e.engine, &e.regs) == 0);
    xlt_engine_set_vcpu_index(e.engine, 2, 3); /* the SEP: index 2 of a 3-vCPU VM */
    e.regs.pc = kCode;
    CHECK(e.run() == 0);
    CHECK(e.regs.halted != 0);
    CHECK(e.regs.x[0] == 0x80000002ULL); /* no override: historical index-based value */

    xlt_engine_set_mpidr_affinity(e.engine, 0); /* affinity 0 must be distinguishable from unset */
    e.regs.pc = kCode;
    e.regs.halted = 0;
    CHECK(e.run() == 0);
    CHECK(e.regs.x[0] == 0x80000000ULL);

    xlt_engine_set_mpidr_affinity(e.engine, 2); /* override != cpu_index */
    e.regs.pc = kCode;
    e.regs.halted = 0;
    CHECK(e.run() == 0);
    CHECK(e.regs.x[0] == 0x80000002ULL);

    xlt_engine_set_mpidr_affinity(e.engine, 0x12345678ULL); /* bits 23:0 only, RES1 bit31 */
    e.regs.pc = kCode;
    e.regs.halted = 0;
    CHECK(e.run() == 0);
    CHECK(e.regs.x[0] == (0x80000000ULL | 0x345678ULL));

    /* PSCI CPU_ON reset keeps the pinned affinity. */
    CHECK(xlt_engine_reset_vcpu(e.engine, 0) == 0);
    e.regs.pc = kCode;
    CHECK(e.run() == 0);
    CHECK(e.regs.x[0] == (0x80000000ULL | 0x345678ULL));

    xlt_engine_clear_mpidr_affinity(e.engine); /* back to the historical value */
    e.regs.pc = kCode;
    e.regs.halted = 0;
    CHECK(e.run() == 0);
    CHECK(e.regs.x[0] == 0x80000002ULL);
}

/* The affinity override is set before the vCPU exists (the accelerator calls it right after
 * engine creation): a p2 created later must still report the pinned affinity. */
void test_mpidr_affinity_before_vcpu()
{
    OneEngine e;
    e.put_mpidr_guest();
    xlt_engine_set_mpidr_affinity(e.engine, 0);
    CHECK(xlt_engine_add_vcpu(e.engine, &e.regs) == 0);
    xlt_engine_set_vcpu_index(e.engine, 2, 3);
    e.regs.pc = kCode;
    CHECK(e.run() == 0);
    CHECK(e.regs.halted != 0);
    CHECK(e.regs.x[0] == 0x80000000ULL);
}

/* The override changes MPIDR_EL1 only: EXCREGS attribution keeps the logical cpu_index. */
void test_mpidr_override_keeps_routing_identity()
{
    OneEngine e;
    e.put_brk_guest();
    CHECK(xlt_engine_add_vcpu(e.engine, &e.regs) == 0);
    xlt_engine_set_vcpu_index(e.engine, 2, 3);
    xlt_engine_set_mpidr_affinity(e.engine, 0);
    e.regs.pc = kCode;
    const std::string out = run_capturing_stderr(e);
    const std::string want = "xlt: EXCREGS cpu=2 ec=3c ";
    if (out.find(want) == std::string::npos) {
        std::fprintf(stderr, "p2_vcpu_identity_test: missing '%s' in:\n%s\n", want.c_str(),
                     out.c_str());
    }
    CHECK(out.find(want) != std::string::npos);
}

/* EXCREGS attribution shows the logical CPU number for each engine. */
void test_excregs_cpu_is_logical()
{
    for (unsigned idx = 0; idx < 2; idx++) {
        OneEngine e;
        e.put_brk_guest();
        CHECK(xlt_engine_add_vcpu(e.engine, &e.regs) == 0);
        xlt_engine_set_vcpu_index(e.engine, idx, 2);
        e.regs.pc = kCode;
        const std::string out = run_capturing_stderr(e);
        const std::string want = "xlt: EXCREGS cpu=" + std::to_string(idx) + " ec=3c ";
        const std::string other = "xlt: EXCREGS cpu=" + std::to_string(1 - idx) + " ";
        if (out.find(want) == std::string::npos) {
            std::fprintf(stderr, "p2_vcpu_identity_test: missing '%s' in:\n%s\n", want.c_str(),
                         out.c_str());
        }
        CHECK(out.find(want) != std::string::npos);
        CHECK(out.find(other) == std::string::npos);
    }
}

} // namespace

int main()
{
    test_two_engines_mpidr();
    test_reset_keeps_identity();
    test_override_after_run();
    test_excregs_cpu_is_logical();
    test_mpidr_affinity_override();
    test_mpidr_affinity_before_vcpu();
    test_mpidr_override_keeps_routing_identity();
    if (g_failures != 0) {
        std::fprintf(stderr, "p2_vcpu_identity_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "p2_vcpu_identity_test: pass (%d checks)\n", g_checks);
    return 0;
}
