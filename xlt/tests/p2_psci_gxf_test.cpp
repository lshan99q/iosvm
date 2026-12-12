// SPDX-License-Identifier: MIT
/*
 * p2_psci_gxf_test.cpp — M1.5c: PSCI 0.2/1.0 CPU_ON and the Apple hypervisor HVC ABI.
 *
 * The QEMU accelerator runs one engine per guest vCPU but the PSCI conduit arrives as an
 * ordinary SMC/HVC inside the guest, so the engine itself has to decode it:
 *
 *   1. PSCI_VERSION answers 0x00010001 instead of trapping out to the host.
 *   2. CPU_ON(target, entry, context) reaches the host provider or, with no provider, the
 *      LibXlt cooperative vCPU table: the target is reset to the PSCI entry state and its
 *      next slice starts at `entry` with x0 = context (the SMP smoke test).
 *   3. AFFINITY_INFO reports OFF before CPU_ON and ON after it.
 *   4. CPU_OFF parks the calling vCPU; unimplemented functions answer NOT_SUPPORTED (-2).
 *   5. The Apple GENTER/GEXIT hypercalls switch worlds: GENTER enters at GXF_ENTER_EL1 with
 *      GXF_STATUS_EL1 = 1 and GEXIT returns to the instruction after the GENTER; the SPRR
 *      system-register hypercalls (bit 15) read and write the same bank.
 *   6. An unimplemented hypercall is reported loudly and fails the slice instead of being
 *      silently ignored (the old code returned as if the HVC had done nothing).
 */
#include "libxlt_c.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace
{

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
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kScratch = kRamBase + 0x80000;
constexpr uint64_t kGxfEntry = kRamBase + 0x800;

uint8_t *g_ram = nullptr;

/* ---- tiny A64 encoder ------------------------------------------------------------------ */

constexpr uint32_t smc0 = 0xD4000003u; /* SMC #0 */
constexpr uint32_t b_self = 0x14000000u;

constexpr uint32_t hvc(uint32_t imm) { return 0xD4000002u | (imm << 5); }
constexpr uint32_t movz(unsigned rd, uint16_t imm, unsigned shift16 = 0)
{
    return 0xD2800000u | (shift16 << 21) | (static_cast<uint32_t>(imm) << 5) | rd;
}
constexpr uint32_t movk(unsigned rd, uint16_t imm, unsigned shift16)
{
    return 0xF2800000u | (shift16 << 21) | (static_cast<uint32_t>(imm) << 5) | rd;
}
/* STR Xt, [Xn, #byte_offset] with a 64-bit register pair. */
constexpr uint32_t str(unsigned xt, unsigned xn, unsigned byte_offset = 0)
{
    return 0xF9000000u | ((byte_offset / 8) << 10) | (xn << 5) | xt;
}
/* MOVZ Xd, #imm16 << 16 (the common "address high half" move). */
constexpr uint32_t movz16(unsigned rd, uint16_t imm) { return movz(rd, imm, 1); }

/* Build 0x8400_00NN (or 0xC400_00NN) in Xd: MOVZ Xd, #0xNN then MOVK #0x8400, LSL 16. */
void emit_psci_id(uint32_t *code, unsigned &n, unsigned rd, uint32_t id)
{
    code[n++] = movz(rd, static_cast<uint16_t>(id & 0xffffu));
    code[n++] = movk(rd, static_cast<uint16_t>(id >> 16), 1);
}

void put32(uint64_t addr, uint32_t word)
{
    std::memcpy(g_ram + (addr - kRamBase), &word, 4);
}

uint32_t get32(uint64_t addr)
{
    uint32_t word = 0;
    std::memcpy(&word, g_ram + (addr - kRamBase), 4);
    return word;
}

uint64_t read_mem(void *, uint64_t addr, unsigned size)
{
    uint64_t value = 0;
    if (addr < kRamBase || addr + size > kRamBase + kRamSize || size > 8) {
        return 0;
    }
    std::memcpy(&value, g_ram + (addr - kRamBase), size);
    return value;
}

void write_mem(void *, uint64_t addr, uint64_t value, unsigned size)
{
    if (addr < kRamBase || addr + size > kRamBase + kRamSize || size > 8) {
        return;
    }
    std::memcpy(g_ram + (addr - kRamBase), &value, size);
}

void fatal(void *, const char *message, int)
{
    std::fprintf(stderr, "p2_psci_gxf_test: fatal: %s\n", message);
    std::abort();
}

struct PsciProvider {
    int cpu_on_calls = 0;
    int shutdown_calls = 0;
    int shutdown_reset = -1;
    unsigned last_cpu = 0;
    uint64_t last_entry = 0;
    uint64_t last_context = 0;
    int (*cpu_on)(void *, unsigned, uint64_t, uint64_t) = nullptr;
    int (*affinity)(void *, unsigned) = nullptr;
};

int provider_cpu_on(void *opaque, unsigned cpu, uint64_t entry, uint64_t context)
{
    auto *p = static_cast<PsciProvider *>(opaque);
    p->cpu_on_calls++;
    p->last_cpu = cpu;
    p->last_entry = entry;
    p->last_context = context;
    return 0;
}

void provider_shutdown(void *opaque, int reset)
{
    auto *p = static_cast<PsciProvider *>(opaque);
    p->shutdown_calls++;
    p->shutdown_reset = reset;
}

int provider_affinity(void *opaque, unsigned cpu)
{
    auto *p = static_cast<PsciProvider *>(opaque);
    return cpu == 1 ? 0 : 1;
}

struct Engine {
    xlt_engine *engine = nullptr;
    xlt_cpu_regs regs{};
    xlt_cpu_regs ap_regs{};
    char buf[256] = {};

    explicit Engine(const xlt_host_ops *ops = nullptr)
    {
        xlt_host_ops local{};
        local.ram = g_ram;
        local.ram_base = kRamBase;
        local.ram_size = kRamSize;
        local.read_mem = read_mem;
        local.write_mem = write_mem;
        local.fatal = fatal;
        local.install_signal_handlers = 0;
        engine = xlt_engine_create(ops != nullptr ? ops : &local);
        if (engine == nullptr) {
            std::abort();
        }
        if (xlt_engine_init(engine, buf, sizeof(buf)) != 0) {
            std::fprintf(stderr, "p2_psci_gxf_test: init failed: %s\n", buf);
            std::abort();
        }
        regs.pc = kRamBase;
        if (xlt_engine_add_vcpu(engine, &regs) < 0) {
            std::abort();
        }
    }
    ~Engine()
    {
        xlt_engine_destroy(engine);
    }
    void add_ap(uint64_t pc)
    {
        ap_regs.pc = pc;
        if (xlt_engine_add_vcpu(engine, &ap_regs) < 0) {
            std::abort();
        }
    }
    int run(uint64_t budget, int *reason = nullptr) { return run_at(0, budget, reason); }
    int run_at(unsigned index, uint64_t budget, int *reason = nullptr)
    {
        int local = -1;
        const int rc = xlt_engine_run_vcpu(engine, index, budget,
                                           reason != nullptr ? reason : &local, buf, sizeof(buf));
        return rc;
    }
};

/* PSCI_VERSION, AFFINITY_INFO(1), CPU_ON(1) and the resulting state, all in one program. */
void test_psci_version_affinity_cpu_on()
{
    uint32_t code[64] = {};
    unsigned n = 0;
    /* x9 = scratch. */
    code[n++] = movz16(9, 0x4008);
    /* x0 = 0x84000000 (VERSION); SMC #0; store x0. */
    emit_psci_id(code, n, 0, 0x84000000u);
    code[n++] = smc0;
    code[n++] = str(0, 9, 0);
    /* AFFINITY_INFO(target=1, level=0) before CPU_ON: OFF. */
    emit_psci_id(code, n, 0, 0x84000004u);
    code[n++] = movz(1, 1);
    code[n++] = movz(2, 0);
    code[n++] = smc0;
    code[n++] = str(0, 9, 8);
    /* CPU_ON(target=1, entry=0x40000800, context=0x1234). */
    emit_psci_id(code, n, 0, 0x84000003u);
    code[n++] = movz(1, 1);
    code[n++] = movz(2, 0x800, 0); /* low half of the entry address */
    code[n++] = movk(2, 0x4000, 1);
    code[n++] = movz(3, 0x1234);
    code[n++] = smc0;
    code[n++] = str(0, 9, 16);
    /* AFFINITY_INFO(target=1) again: ON. */
    emit_psci_id(code, n, 0, 0x84000004u);
    code[n++] = movz(1, 1);
    code[n++] = movz(2, 0);
    code[n++] = smc0;
    code[n++] = str(0, 9, 24);
    code[n++] = b_self;
    for (unsigned i = 0; i < n; i++)
        put32(kRamBase + i * 4, code[i]);

    Engine e;
    e.add_ap(0); /* CPU1 exists but is off. */
    CHECK(e.run(n + 4) == 0);
    CHECK(static_cast<uint32_t>(get32(kScratch)) == 0x00010001u); /* VERSION 1.1 */
    CHECK(static_cast<uint32_t>(get32(kScratch + 8)) == 1u);      /* OFF before CPU_ON */
    CHECK(static_cast<uint32_t>(get32(kScratch + 16)) == 0u);     /* CPU_ON success */
    CHECK(static_cast<uint32_t>(get32(kScratch + 24)) == 0u);     /* ON after CPU_ON */

    /* No host provider: the cooperative LibXlt table reset CPU1 to the PSCI entry state. */
    CHECK(e.ap_regs.pc == kGxfEntry);
    CHECK(e.ap_regs.x[0] == 0x1234u);
    CHECK(e.ap_regs.halted == 0);

    /* SMP smoke: the secondary core executes from the CPU_ON entry with x0 = context. */
    put32(kGxfEntry, movz16(9, 0x4008));       /* x9 = 0x4008_0000 (scratch) */
    put32(kGxfEntry + 4, str(0, 9, 0x10));     /* [scratch+16] = context */
    put32(kGxfEntry + 8, movz(10, 0xdead));
    put32(kGxfEntry + 12, str(10, 9, 0x18));   /* [scratch+24] = 0xdead */
    put32(kGxfEntry + 16, b_self);
    CHECK(e.run_at(1, 8) == 0);
    CHECK(static_cast<uint32_t>(get32(kScratch + 0x10)) == 0x1234u);
    CHECK(static_cast<uint32_t>(get32(kScratch + 0x18)) == 0xdeadu);
    CHECK(e.ap_regs.x[10] == 0xdeadu);
}

/* A host that owns the vCPU threads provides the two PSCI callbacks; the engine forwards
 * CPU_ON and AFFINITY_INFO to them and reports their answers verbatim. */
void test_psci_host_provider()
{
    uint32_t code[32] = {};
    unsigned n = 0;
    code[n++] = movz16(9, 0x4008);
    emit_psci_id(code, n, 0, 0x84000003u);
    code[n++] = movz(1, 3); /* target CPU 3 */
    code[n++] = movz(2, 0x800);
    code[n++] = movk(2, 0x4000, 1);
    code[n++] = movz(3, 0x5678);
    code[n++] = smc0;
    code[n++] = str(0, 9, 0);
    emit_psci_id(code, n, 0, 0x84000004u);
    code[n++] = movz(1, 1);
    code[n++] = movz(2, 0);
    code[n++] = smc0;
    code[n++] = str(0, 9, 8);
    code[n++] = b_self;
    for (unsigned i = 0; i < n; i++)
        put32(kRamBase + i * 4, code[i]);

    PsciProvider provider;
    provider.cpu_on = provider_cpu_on;
    provider.affinity = provider_affinity;

    xlt_host_ops ops{};
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;
    ops.install_signal_handlers = 0;
    ops.opaque = &provider;
    ops.psci_cpu_on = provider_cpu_on;
    ops.psci_affinity_info = provider_affinity;

    Engine e(&ops);
    CHECK(e.run(n + 4) == 0);
    CHECK(provider.cpu_on_calls == 1);
    CHECK(provider.last_cpu == 3);
    CHECK(provider.last_entry == kGxfEntry);
    CHECK(provider.last_context == 0x5678u);
    CHECK(static_cast<uint32_t>(get32(kScratch)) == 0u);     /* CPU_ON -> success */
    CHECK(static_cast<uint32_t>(get32(kScratch + 8)) == 0u); /* AFFINITY_INFO(1) -> ON */
}

/* CPU_OFF parks the caller; unimplemented PSCI functions answer NOT_SUPPORTED (-2). */
void test_psci_cpu_off_and_not_supported()
{
    {
        uint32_t code[16] = {};
        unsigned n = 0;
        emit_psci_id(code, n, 0, 0x84000002u); /* CPU_OFF */
        code[n++] = smc0;
        code[n++] = b_self;
        for (unsigned i = 0; i < n; i++)
            put32(kRamBase + i * 4, code[i]);

        Engine e;
        int reason = -1;
        CHECK(e.run(64, &reason) == 0);
        CHECK(e.regs.halted != 0);
        CHECK(reason == 3); /* kSliceOff */
    }
    {
        uint32_t code[16] = {};
        unsigned n = 0;
        emit_psci_id(code, n, 0, 0x84000006u); /* MIGRATE_INFO_TYPE: not implemented */
        code[n++] = smc0;
        code[n++] = movz16(9, 0x4008);
        code[n++] = str(0, 9, 0);
        code[n++] = b_self;
        for (unsigned i = 0; i < n; i++)
            put32(kRamBase + i * 4, code[i]);

        Engine e;
        CHECK(e.run(64) == 0);
        CHECK(get32(kScratch) == 0xFFFFFFFEu); /* NOT_SUPPORTED, low 32 bits */
    }
}

/* GENTER/GEXIT plus the SPRR system-register hypercalls. */
void test_apple_gxf_enter_exit()
{
    /* Guarded world at kGxfEntry: read GXF_STATUS_EL1 into x0, then GEXIT. */
    put32(kGxfEntry, hvc(0x8000u | (2u << 6) | (1u << 5) | 0u)); /* MRS vreg 2 -> x0 */
    put32(kGxfEntry + 4, hvc(0x1400u));                          /* GEXIT */

    uint32_t code[32] = {};
    unsigned n = 0;
    code[n++] = movz16(9, 0x4008); /* x9 = scratch */
    /* x1 = GXF_ENTER_EL1, then write it through the SPRR MSR hypercall (vreg 3). */
    code[n++] = movz(1, static_cast<uint16_t>(kGxfEntry & 0xffffu));
    code[n++] = movk(1, static_cast<uint16_t>(kGxfEntry >> 16), 1);
    code[n++] = hvc(0x8000u | (3u << 6) | (0u << 5) | 1u); /* MSR vreg 3 <- x1 */
    code[n++] = hvc(0x1420u);                              /* GENTER */
    /* GEXIT returns here: x0 holds GXF_STATUS_EL1 read inside the guarded world. */
    code[n++] = str(0, 9, 0);
    code[n++] = b_self;
    for (unsigned i = 0; i < n; i++)
        put32(kRamBase + i * 4, code[i]);

    Engine e;
    CHECK(e.run(n + 4) == 0);
    CHECK(get32(kScratch) == 1u); /* GXF_STATUS_EL1 bit 0 == guarded */
}

/* An unimplemented hypercall must be loud: the slice fails instead of pretending success. */
void test_unimplemented_hypercall_fails()
{
    uint32_t code[8] = {};
    unsigned n = 0;
    code[n++] = hvc(0x1341u); /* ERET stub: recognised but not implemented */
    code[n++] = b_self;
    for (unsigned i = 0; i < n; i++)
        put32(kRamBase + i * 4, code[i]);

    Engine e;
    const int rc = e.run(16);
    CHECK(rc != 0);
    CHECK(std::strstr(e.buf, "unimplemented hypercall") != nullptr);
}

/* SYSTEM_OFF from the engine decoder must ask the host to power the machine down: halting the
 * vCPU alone leaves the host process running (the M1.5b QEMU hang). */
void test_psci_system_off_requests_host_shutdown()
{
    uint32_t code[16] = {};
    unsigned n = 0;
    emit_psci_id(code, n, 0, 0x84000008u); /* SYSTEM_OFF */
    code[n++] = smc0;
    code[n++] = b_self;
    for (unsigned i = 0; i < n; i++)
        put32(kRamBase + i * 4, code[i]);

    PsciProvider provider;
    xlt_host_ops ops{};
    ops.ram = g_ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.fatal = fatal;
    ops.install_signal_handlers = 0;
    ops.opaque = &provider;
    ops.psci_shutdown = provider_shutdown;

    Engine e(&ops);
    CHECK(e.run(16) == 0);
    CHECK(e.regs.halted != 0);
    CHECK(provider.shutdown_calls == 1);
    CHECK(provider.shutdown_reset == 0);
}

} // namespace

int main()
{
    g_ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    if (g_ram == nullptr) {
        return 1;
    }

    test_psci_version_affinity_cpu_on();
    test_psci_host_provider();
    test_psci_cpu_off_and_not_supported();
    test_apple_gxf_enter_exit();
    test_unimplemented_hypercall_fails();
    test_psci_system_off_requests_host_shutdown();

    std::free(g_ram);
    std::fprintf(stderr, "p2_psci_gxf_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
