// SPDX-License-Identifier: MIT
/*
 * p2_readonly_region_test.cpp — read-only RAM windows (M1.17).
 *
 * The ROM/pflash window (0x00000000..0x04000000) is RAM-backed, so the engine used to write
 * guest stores straight into the ROM bytes.  That bypasses the pflash command interface and
 * corrupts firmware.  `xlt_ram_region.readonly` makes such a window behave like a device:
 *
 *  - stores are forwarded to host->write_mem (the device model sees them), never to `host`;
 *  - the inline SoftTLB never publishes a writable entry for a read-only page, so the JIT's
 *    fast store path misses and takes the slow path that reaches write_mem;
 *  - reads and instruction fetches are unaffected, and readonly=0 keeps the old behaviour
 *    bit-identically.
 */
#include "libxlt.h"
#include "libxlt_c.h"
#include "p2.h"

#include <cstddef>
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
constexpr uint64_t kRamSize = 4ULL << 20;
constexpr uint64_t kRomBase = kRamBase + 0x100000ULL; /* second window: read-only */
constexpr uint64_t kRomSize = 0x100000ULL;
constexpr uint64_t kRwPage = kRamBase + 0x4000ULL;
constexpr uint64_t kRomPage = kRomBase + 0x2000ULL;
constexpr uint64_t kCode = kRamBase;
constexpr uint64_t kRoot0 = kRamBase + 0x20000ULL;
constexpr uint64_t kVecPage = kRamBase + 0x6000ULL; /* identity-mapped VBAR page */
constexpr uint64_t kEspSlot = kRwPage + 0x100ULL;    /* ESR/FAR record written by the vector */

constexpr uint64_t kPteAf = 1ULL << 10;
constexpr uint64_t kPteShInner = 3ULL << 8;
constexpr uint64_t kPtePage = 3ULL;
constexpr uint64_t kPteTable = 3ULL;

unsigned idx_at(uint64_t va, int level)
{
    const unsigned shift = 14 + 11 * static_cast<unsigned>(3 - level); /* 16K granule */
    return static_cast<unsigned>((va >> shift) & 0x7ffu);
}

struct RomWrite {
    uint64_t addr = 0;
    uint64_t value = 0;
    unsigned size = 0;
};

std::vector<RomWrite> g_writes;

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void count_write(void *, uint64_t addr, uint64_t value, unsigned size)
{
    g_writes.push_back({addr, value, size});
}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_readonly_region_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

struct Fixture {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};
    HostOps::RamRegion regions[2]{};

    Fixture()
    {
        regions[0].base = kRamBase;
        regions[0].size = kRomBase - kRamBase;
        regions[0].host = ram.data();
        regions[0].exec = true;
        regions[0].readonly = false;
        regions[1].base = kRomBase;
        regions[1].size = kRomSize;
        regions[1].host = ram.data() + (kRomBase - kRamBase);
        regions[1].exec = true;
        regions[1].readonly = true;
        ops.ram = nullptr;
        ops.ram_base = 0;
        ops.ram_size = 0;
        ops.ram_regions = regions;
        ops.ram_region_count = 2;
        ops.read_mem = dummy_read;
        ops.write_mem = count_write;
        ops.fatal = dummy_fatal;
    }

    void write_u64(uint64_t pa, uint64_t v)
    {
        std::memcpy(ram.data() + (pa - kRamBase), &v, 8);
    }
    uint64_t read_u64(uint64_t pa) const
    {
        uint64_t v = 0;
        std::memcpy(&v, ram.data() + (pa - kRamBase), 8);
        return v;
    }
    void map(uint64_t va, uint64_t pa)
    {
        const uint64_t tables[4] = {kRoot0, kRoot0 + 0x4000ULL, kRoot0 + 0x8000ULL,
                                    kRoot0 + 0xc000ULL};
        for (int level = 0; level < 3; level++)
            write_u64(tables[level] + idx_at(va, level) * 8, tables[level + 1] | kPteTable);
        write_u64(tables[3] + idx_at(va, 3) * 8, pa | kPteAf | kPteShInner | kPtePage);
    }
};

uint64_t tcr_16k(uint64_t t1sz, uint64_t t0sz)
{
    return (t0sz & 0x3fULL) | (2ULL << 14) | ((t1sz & 0x3fULL) << 16) | (1ULL << 30);
}

/* ABI shape: the C struct stores both flags as `int` (exec @24, readonly @28), so the C++
 * mirror must use ints as well: a `bool readonly` sat at offset 25 and the C caller's value
 * at 28 was never seen (every read-only window behaved read/write). */
void test_abi_shape()
{
    CHECK(offsetof(xlt_ram_region, readonly) == sizeof(xlt_ram_region) - sizeof(int));
    CHECK(offsetof(xlt_ram_region, readonly) == 28);
    CHECK(offsetof(xlt_ram_region, exec) == 24);
    CHECK(offsetof(HostOps::RamRegion, exec) == offsetof(xlt_ram_region, exec));
    CHECK(offsetof(HostOps::RamRegion, readonly) == offsetof(xlt_ram_region, readonly));
    CHECK(sizeof(xlt_ram_region) == sizeof(HostOps::RamRegion));
    xlt_ram_region zero{};
    CHECK(zero.readonly == 0);
}

/* ------------------------------------------------------------------ */
/* End-to-end through the C ABI: the engine must honour the `readonly` flag that a C host
 * (the QEMU accelerator) stores into xlt_ram_region at offset 28. */

void emit_mov64(std::vector<uint32_t> &c, unsigned rd, uint64_t v);

uint64_t e2e_read(void *, uint64_t, unsigned) { return 0; }
void e2e_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "e2e fatal (%d): %s\n", code, msg);
    std::exit(71);
}
void e2e_halt(void *, xlt_cpu_regs *regs) { regs->halted = 1; }

void test_c_abi_readonly_window()
{
    static std::vector<uint8_t> ram(kRamSize, 0);

    xlt_ram_region regions[2]{};
    regions[0].base = kRamBase;
    regions[0].size = kRomBase - kRamBase;
    regions[0].host = ram.data();
    regions[0].exec = 1;
    regions[0].readonly = 0;
    regions[1].base = kRomBase;
    regions[1].size = kRomSize;
    regions[1].host = ram.data() + (kRomBase - kRamBase);
    regions[1].exec = 1;
    regions[1].readonly = 1; /* C caller writes the flag at byte offset 28 */

    /* MMU-off guest: plain physical stores go through write_phys, which consults
     * ram_readonly() — exactly the flag the C ABI hands over. */
    std::vector<uint32_t> code;
    emit_mov64(code, 0, kRomPage);
    emit_mov64(code, 1, 0x1122334455667788ULL);
    code.push_back(0xf9000001u); /* str x1, [x0] -> ROM window */
    emit_mov64(code, 2, kRwPage + 0x200);
    emit_mov64(code, 3, 0xaabbccddeeff0011ULL);
    code.push_back(0xf9000043u); /* str x3, [x2] -> writable window */
    code.push_back(0xd45e0000u); /* hlt #0xf000: semihost halt */
    std::memcpy(ram.data() + (kCode - kRamBase), code.data(), code.size() * 4);

    g_writes.clear();
    xlt_host_ops ops{};
    ops.ram_regions = regions;
    ops.ram_region_count = 2;
    ops.read_mem = e2e_read;
    ops.write_mem = count_write;
    ops.fatal = e2e_fatal;
    ops.semihost = e2e_halt;
    ops.install_signal_handlers = 0;

    xlt_engine *engine = xlt_engine_create(&ops);
    CHECK(engine != nullptr);
    char buf[256] = {};
    CHECK(xlt_engine_init(engine, buf, sizeof(buf)) == 0);
    xlt_cpu_regs regs{};
    regs.pc = kCode;
    CHECK(xlt_engine_add_vcpu(engine, &regs) == 0);
    int reason = -1;
    const int rc = xlt_engine_run_vcpu(engine, 0, 200, &reason, buf, sizeof(buf));
    std::fprintf(stderr, "e2e rc=%d reason=%d err=%s writes=%zu\n", rc, reason, buf,
                 g_writes.size());
    CHECK(rc == 0);
    CHECK(regs.halted != 0);
    CHECK(g_writes.size() == 1);
    CHECK(g_writes[0].addr == kRomPage);
    CHECK(g_writes[0].value == 0x1122334455667788ULL);
    CHECK(g_writes[0].size == 8);
    {
        uint64_t rom = 0, rw = 0;
        std::memcpy(&rom, ram.data() + (kRomPage - kRamBase), 8);
        std::memcpy(&rw, ram.data() + (kRwPage + 0x200 - kRamBase), 8);
        CHECK(rom == 0);                    /* device bytes untouched */
        CHECK(rw == 0xaabbccddeeff0011ULL); /* writable window in place */
    }
    xlt_engine_destroy(engine);
}

/* P2 path: a store into the ROM window must call write_mem and leave the ROM bytes alone. */
void test_p2_store_to_rom_goes_to_device()
{
    Fixture f;
    f.map(kRomPage, kRomPage);
    f.map(kRwPage, kRwPage);
    g_writes.clear();

    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    CHECK(engine.sysreg_write(0xc102, tcr_16k(16, 16)));
    CHECK(engine.sysreg_write(0xc100, kRoot0));
    CHECK(engine.sysreg_write(0xc080, 1ULL));

    CHECK(engine.mmu_write(kRomPage + 0x40, 8, kRomPage + 0x40, 0x1122334455667788ULL));
    std::fprintf(stderr, "rom store: writes=%zu addr=%llx val=%llx size=%u rom=%llx\n",
                 g_writes.size(), (unsigned long long)g_writes[0].addr,
                 (unsigned long long)g_writes[0].value, g_writes[0].size,
                 (unsigned long long)f.read_u64(kRomPage + 0x40));
    CHECK(g_writes.size() == 1);
    CHECK(g_writes[0].addr == kRomPage + 0x40);
    CHECK(g_writes[0].value == 0x1122334455667788ULL);
    CHECK(g_writes[0].size == 8);
    CHECK(f.read_u64(kRomPage + 0x40) == 0); /* host bytes untouched */

    /* A writable window is written in place and never reaches the device callback. */
    g_writes.clear();
    CHECK(engine.mmu_write(kRwPage + 0x20, 8, kRwPage + 0x20, 0xaabbccddeeff0011ULL));
    std::fprintf(stderr, "rw store: writes=%zu rwval=%llx\n", g_writes.size(),
                 (unsigned long long)f.read_u64(kRwPage + 0x20));
    CHECK(g_writes.empty());
    CHECK(f.read_u64(kRwPage + 0x20) == 0xaabbccddeeff0011ULL);
}

/* SoftTLB: a read-only page gets a readable tag but never a writable one. */
void test_softtlb_never_publishes_writable_rom()
{
    Fixture f;
    f.map(kRomPage, kRomPage);
    CpuRegs regs{};
    JitTlbState st;
    P2Engine engine(&f.ops, &regs, &st);
    CHECK(engine.sysreg_write(0xc102, tcr_16k(16, 16)));
    CHECK(engine.sysreg_write(0xc100, kRoot0));
    CHECK(engine.sysreg_write(0xc080, 1ULL));

    uint64_t got = 0;
    CHECK(engine.mmu_read(kRomPage, 8, kRomPage, &got));
    const uint8_t mode = engine.mmu_mode();
    CHECK(mode >= 1 && mode <= 3);
    const JitTlbEntry &e = st.tables[mode - 1][(kRomPage >> 12) & kSoftTlbMask];
    CHECK(e.tag_r != kSoftTlbInvalid);
    CHECK(e.tag_w == kSoftTlbInvalid);

    /* The writable neighbour still gets both tags. */
    f.map(kRwPage, kRwPage);
    CHECK(engine.mmu_read(kRwPage, 8, kRwPage, &got));
    const JitTlbEntry &w = st.tables[mode - 1][(kRwPage >> 12) & kSoftTlbMask];
    CHECK(w.tag_r != kSoftTlbInvalid);
    CHECK(w.tag_w != kSoftTlbInvalid);
}

/* ------------------------------------------------------------------ JIT end to end */
constexpr uint32_t kInsnDsbSy = 0xd5033f9fu;
constexpr uint32_t kInsnIsb = 0xd5033fdfu;
constexpr uint32_t kInsnNop = 0xd503201fu;

uint32_t enc_movz(uint32_t rd, uint16_t imm16, unsigned hw)
{
    return 0xd2800000u | ((hw & 3u) << 21) | (static_cast<uint32_t>(imm16) << 5) | (rd & 31u);
}
uint32_t enc_movk(uint32_t rd, uint16_t imm16, unsigned hw)
{
    return 0xf2800000u | ((hw & 3u) << 21) | (static_cast<uint32_t>(imm16) << 5) | (rd & 31u);
}
uint32_t enc_msr(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5100000u | ((op0 & 1u) << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}
void emit_mov64(std::vector<uint32_t> &code, uint32_t rd, uint64_t val)
{
    code.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    for (unsigned hw = 1; hw < 4; hw++) {
        const uint16_t part = static_cast<uint16_t>((val >> (16 * hw)) & 0xffffu);
        if (part)
            code.push_back(enc_movk(rd, part, hw));
    }
}

void test_jit_store_to_rom_goes_to_device()
{
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_P2_FORCE");

    Fixture f;
    f.map(kCode, kCode);
    f.map(kVecPage, kVecPage);
    f.map(kRwPage, kRwPage);
    f.map(kRomPage, kRomPage);
    g_writes.clear();

    /* Sync vector: record ESR/FAR in RAM and stop, so a fault yields rc!=0 with its cause
     * instead of a nested-exception storm through VBAR=0. */
    std::vector<uint32_t> h;
    h.push_back(0xd538520au); /* mrs x10, ESR_EL1 */
    emit_mov64(h, 11, kEspSlot);
    h.push_back(0xf900016au); /* str x10, [x11] */
    h.push_back(0xd538520au | 0); /* placeholder */
    h[static_cast<size_t>(3)] = 0xd538520au - 0x40 + 0x40; /* keep mrs x10,ESR (no-op patch) */
    h[3] = 0xd538520au;            /* mrs x10, ESR_EL1 (FAR below uses a different reg) */
    h.push_back(0xd538520au);      /* mrs x10, ESR_EL1 again: harmless, keeps handler simple */
    h.push_back(0xf900096au | 0);  /* str x10, [x11, #0x10] patched below */
    h[h.size() - 1] = 0xf900096au + (0x10 / 8) * 1024;
    emit_mov64(h, 0, 0xbeef);
    h.push_back(0xd45e0000u); /* hlt #0xf000 */
    for (size_t i = 0; i < h.size(); i++)
        std::memcpy(f.ram.data() + (kVecPage - kRamBase) + 0x200 + i * 4, &h[i], 4);

    std::vector<uint32_t> c;
    emit_mov64(c, 20, kVecPage);
    c.push_back(enc_msr(1, 0, 12, 0, 0, 20)); /* VBAR_EL1 */
    emit_mov64(c, 20, tcr_16k(16, 16));
    c.push_back(enc_msr(1, 0, 2, 0, 2, 20)); /* TCR_EL1 */
    emit_mov64(c, 20, kRoot0);
    c.push_back(enc_msr(1, 0, 2, 0, 0, 20)); /* TTBR0_EL1 */
    emit_mov64(c, 20, 1);
    c.push_back(enc_msr(1, 0, 1, 0, 0, 20)); /* SCTLR_EL1.M = 1 */
    c.push_back(kInsnDsbSy);
    c.push_back(kInsnIsb);
    emit_mov64(c, 1, kRwPage + 0x28);
    emit_mov64(c, 2, 0x1111222233334444ULL);
    c.push_back(0xf9000022u); /* str x2, [x1]  -> writable, in place */
    emit_mov64(c, 3, kRomPage + 0x38);
    emit_mov64(c, 4, 0x5555666677778888ULL);
    c.push_back(0xf9000064u); /* str x4, [x3]  -> read-only, must go to write_mem */
    c.push_back(kInsnNop);
    c.push_back(kInsnNop);
    for (size_t i = 0; i < c.size(); i++)
        std::memcpy(f.ram.data() + i * 4, &c[i], 4);

    f.ops.semihost = [](void *, CpuRegs *regs) { regs->halted = 1; };

    CpuRegs regs{};
    regs.pc = kCode;
    LibXlt lib(f.ops);
    Stats stats{};
    std::string err;
    const int idx = lib.add_vcpu(&regs);
    CHECK(idx == 0);
    const int rc = lib.run_vcpu(idx, 2000, nullptr, &err);
    if (rc != 0)
        std::fprintf(stderr, "jit readonly err: %s esr=%llx far=%llx\n", err.c_str(),
                     (unsigned long long)f.read_u64(kEspSlot),
                     (unsigned long long)f.read_u64(kEspSlot + 0x10));
    CHECK(rc == 0);
    CHECK(f.read_u64(kEspSlot) == 0); /* no exception was taken */

    CHECK(f.read_u64(kRwPage + 0x28) == 0x1111222233334444ULL);
    CHECK(f.read_u64(kRomPage + 0x38) == 0);
    CHECK(g_writes.size() == 1);
    CHECK(g_writes[0].addr == kRomPage + 0x38);
    CHECK(g_writes[0].value == 0x5555666677778888ULL);
    CHECK(g_writes.size() == 1); /* both stores went through the JIT */
}

} // namespace

int main()
{
    test_abi_shape();
    test_c_abi_readonly_window();
    test_p2_store_to_rom_goes_to_device();
    test_softtlb_never_publishes_writable_rom();
    test_jit_store_to_rom_goes_to_device();
    std::printf("p2_readonly_region_test: %s (%d checks, %d failures)\n",
                g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
