/*
 * ram_regions_test.cpp — M1.4a: guest RAM as a sparse region table.
 *
 * The engine historically had one flat host-RAM window, which is enough for firmware but makes
 * iBoot/XNU's jump into DRAM fail with `bad PC 0x70000000` even though the DRAM bytes are a
 * perfectly valid host buffer. `xlt_host_ops.ram_regions` replaces that window with a table of
 * disjoint ranges, so this test builds the smallest shape that reproduces the machine layout:
 *
 *   firmware  0x00100000  1 MiB   exec      code that stores a magic and branches to DRAM
 *   DRAM      0x70000000 32 MiB   exec      code that reads back the magic, writes both
 *                                           regions, prints a banner through the UART MMIO
 *                                           callback and powers off through HVC (PSCI
 *                                           SYSTEM_OFF equivalent)
 *   scratch   0x41000000 64 KiB  data-only  readable, but branching into it must be refused
 *                                           ("bad PC") because exec == false
 *
 * Covered cases:
 *   1) JIT: execution starts in firmware, branches into DRAM, reads/writes across regions,
 *      prints "XLT-RAM-REGIONS-OK" through the host write_mem callback and halts with exit
 *      code 0 — the freestanding equivalent of the QEMU smoke payload reaching SYSTEM_OFF.
 *   2) Same program through the C ABI (xlt_engine_create/xlt_engine_run), i.e. exactly the
 *      path the QEMU accelerator uses, to prove xlt_host_ops.ram_regions crosses the ABI.
 *   3) P2 interpreter: same regions, execution and cross-region memory ops.
 *   4) exec == false: data-only windows stay readable but are not a valid PC.
 *   5) Regression: the legacy single window (no region table) still runs unchanged.
 */
#include "code_cache.h"
#include "libxlt.h"
#include "libxlt_c.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

constexpr uint64_t kFwBase = 0x00100000ULL;
constexpr uint64_t kFwSize = 0x100000ULL;      /* 1 MiB: reset vector window */
constexpr uint64_t kDramBase = 0x70000000ULL;
constexpr uint64_t kDramSize = 0x2000000ULL;   /* 32 MiB: VR_MEM DRAM */
constexpr uint64_t kScratchBase = 0x41000000ULL;
constexpr uint64_t kScratchSize = 0x10000ULL;  /* 64 KiB: data-only window */
constexpr uint64_t kUartBase = 0x20010000ULL;
constexpr uint64_t kStackTop = 0x70200000ULL;
constexpr uint64_t kMagic = 0x56781234ULL;

/* AArch64 encoders for the self-contained guest programs. */
constexpr uint32_t kInsnHvc0 = 0xd4000002u;
constexpr uint32_t kInsnWfi = 0xd503207fu;

uint32_t enc_movz(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xd2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_movk(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xf2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_br(uint32_t rn)
{
    return 0xd61f0000u | ((rn & 31u) << 5);
}
uint32_t enc_str_x_imm(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9000000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_ldr_x_imm(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9400000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_add_imm(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0x91000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_ldrb_post(uint32_t rt, uint32_t rn)
{
    return 0x38401400u | ((rn & 31u) << 5) | (rt & 31u); /* ldrb wt, [xn], #1 */
}
uint32_t enc_strb(uint32_t rt, uint32_t rn)
{
    return 0x39000000u | ((rn & 31u) << 5) | (rt & 31u); /* strb wt, [xn] */
}
uint32_t enc_cbz_w(uint32_t rt, int32_t insn_offset)
{
    return 0x34000000u | ((static_cast<uint32_t>(insn_offset) & 0x7ffffu) << 5) | (rt & 31u);
}
uint32_t enc_b(int32_t insn_offset)
{
    return 0x14000000u | (static_cast<uint32_t>(insn_offset) & 0x03ffffffu);
}

/* The host side of the test: three sparse RAM buffers plus the bits of the machine the guest
 * observes (UART through the MMIO callback, SYSTEM_OFF through HVC). */
struct Host
{
    std::vector<uint8_t> fw = std::vector<uint8_t>(kFwSize, 0);
    std::vector<uint8_t> dram = std::vector<uint8_t>(kDramSize, 0);
    std::vector<uint8_t> scratch = std::vector<uint8_t>(kScratchSize, 0);
    std::vector<HostOps::RamRegion> regions;
    std::string serial;
    int hvc_calls = 0;
};

uint64_t host_read_mem(void *, uint64_t, unsigned)
{
    return 0;
}

void host_write_mem(void *opaque, uint64_t addr, uint64_t value, unsigned)
{
    auto *host = static_cast<Host *>(opaque);
    if (addr >= kUartBase && addr - kUartBase < 0x1000ULL) {
        host->serial.push_back(static_cast<char>(value & 0xffu));
    }
}

void host_hvc(void *opaque, CpuRegs *regs, uint32_t)
{
    auto *host = static_cast<Host *>(opaque);
    host->hvc_calls++;
    /* PSCI SYSTEM_OFF: the machine goes away and the run ends with success. */
    regs->halted = 1;
    regs->exit_code = 0;
}

[[noreturn]] void host_fatal(void *, const char *message, int code)
{
    std::fprintf(stderr, "ram_regions_test fatal (%d): %s\n", code, message);
    std::exit(code != 0 ? code : 70);
}

void put_u32(std::vector<uint8_t> &image, uint64_t off, uint32_t insn)
{
    std::memcpy(image.data() + off, &insn, 4);
}

void put_u64(std::vector<uint8_t> &image, uint64_t off, uint64_t value)
{
    std::memcpy(image.data() + off, &value, 8);
}

uint64_t get_u64(const std::vector<uint8_t> &image, uint64_t off)
{
    uint64_t value = 0;
    std::memcpy(&value, image.data() + off, 8);
    return value;
}

/* Firmware image: store the magic into its own region, set up the UART pointer, jump to DRAM. */
void build_firmware(Host &host)
{
    std::vector<uint32_t> code;
    code.push_back(enc_movz(10, 0x0010, 1));    /* x10 = 0x00100000 (this region) */
    code.push_back(enc_movz(8, 0x1234, 0));     /* x8 = 0x56781234 */
    code.push_back(enc_movk(8, 0x5678, 1));
    code.push_back(enc_str_x_imm(8, 10, 0x100)); /* firmware magic */
    code.push_back(enc_movz(1, 0x2001, 1));     /* x1 = 0x20010000 (UART) */
    code.push_back(enc_movz(9, 0x7000, 1));     /* x9 = 0x70000000 (DRAM) */
    code.push_back(enc_br(9));                  /* leave this RAM region entirely */
    code.push_back(kInsnWfi);
    for (std::size_t i = 0; i < code.size(); i++)
        put_u32(host.fw, i * 4, code[i]);
}

/* DRAM image: prove execution is running from DRAM, read across into firmware, write back
 * into both regions, print the banner over the UART window, then SYSTEM_OFF. */
void build_dram(Host &host)
{
    std::vector<uint32_t> code;
    code.push_back(enc_movz(11, 0x7000, 1));     /* x11 = 0x70000000 (this region) */
    code.push_back(enc_ldr_x_imm(2, 11, 0x100)); /* own-region read */
    code.push_back(enc_ldr_x_imm(3, 10, 0x100)); /* cross-region read: firmware magic */
    code.push_back(enc_add_imm(2, 2, 1));        /* bump it so the write is observable */
    code.push_back(enc_str_x_imm(2, 11, 0x100)); /* own-region write */
    code.push_back(enc_str_x_imm(3, 10, 0x108)); /* cross-region write into firmware */
    code.push_back(enc_add_imm(12, 11, 0x800));  /* x12 = banner string in DRAM */
    const std::size_t loop = code.size();
    code.push_back(enc_ldrb_post(13, 12));       /* banner: ldrb wt, [x12], #1 */
    code.push_back(enc_cbz_w(13, 3));            /* empty byte -> the hvc below */
    code.push_back(enc_strb(13, 1));             /* UARTDR */
    code.push_back(enc_b(-3));                   /* back to the ldrb */
    code.push_back(kInsnHvc0);                   /* SYSTEM_OFF */
    code.push_back(kInsnWfi);
    code.push_back(enc_b(-1));
    (void)loop;
    for (std::size_t i = 0; i < code.size(); i++)
        put_u32(host.dram, i * 4, code[i]);

    const char banner[] = "XLT-RAM-REGIONS-OK\r\n";
    std::memcpy(host.dram.data() + 0x800, banner, sizeof(banner));

    /* Pre-fill the two data slots the program touches. */
    put_u64(host.dram, 0x100, 0xaa);
    put_u64(host.scratch, 0x10, 0x5a5a5a5a5a5a5a5aULL);
}

/* Firmware image for the data-only case: read the scratch window (allowed) then branch into
 * it, which must be refused because the region is not executable. */
void build_firmware_data_only(Host &host)
{
    put_u64(host.scratch, 0x10, 0x5a5a5a5a5a5a5a5aULL);
    std::vector<uint32_t> code;
    code.push_back(enc_movz(10, 0x0010, 1));   /* x10 = 0x00100000 */
    code.push_back(enc_movz(5, 0x4100, 1));    /* x5 = 0x41000000 */
    code.push_back(enc_ldr_x_imm(7, 5, 0x10)); /* data-only read is legal */
    code.push_back(enc_str_x_imm(7, 10, 0x110));
    code.push_back(enc_br(5));                 /* ...but not a PC: exec == false */
    code.push_back(kInsnWfi);
    for (std::size_t i = 0; i < code.size(); i++)
        put_u32(host.fw, i * 4, code[i]);
}

void make_regions(Host &host)
{
    host.regions.clear();
    host.regions.push_back({kFwBase, kFwSize, host.fw.data(), true});
    host.regions.push_back({kDramBase, kDramSize, host.dram.data(), true});
    host.regions.push_back({kScratchBase, kScratchSize, host.scratch.data(), false});
}

HostOps make_ops(Host &host)
{
    HostOps ops{};
    ops.opaque = &host;
    /* The legacy fields stay set: the engine must ignore them once the table is installed,
     * and they are the documented fallback for PCs outside every region. */
    ops.ram = host.fw.data();
    ops.ram_base = kFwBase;
    ops.ram_size = kFwSize;
    ops.read_mem = host_read_mem;
    ops.write_mem = host_write_mem;
    ops.hvc = host_hvc;
    ops.fatal = host_fatal;
    ops.ram_regions = host.regions.data();
    ops.ram_region_count = static_cast<unsigned>(host.regions.size());
    return ops;
}

const HostOps::MmioRegion kWindows[] = {{kUartBase, 0x1000}};

struct Run
{
    int rc = -1;
    std::string error;
    std::string serial;
    int hvc_calls = 0;
    CpuRegs regs{};
};

/* Case 1: LibXlt (JIT) with the region table. */
Run run_libxlt(Host &host)
{
    make_regions(host);
    HostOps ops = make_ops(host);
    ops.mmio_regions = kWindows;
    ops.mmio_region_count = 1;
    unsetenv("XLT_P2_FORCE");

    Run run;
    run.regs = CpuRegs{};
    run.regs.pc = kFwBase;
    run.regs.sp = kStackTop;
    LibXlt lib(ops);
    if (!lib.init(&run.error)) {
        run.rc = -1;
        return run;
    }
    run.rc = lib.run(&run.regs, 200000, false, nullptr, &run.error);
    run.serial = host.serial;
    run.hvc_calls = host.hvc_calls;
    return run;
}

/* Case 2: the same program through the C ABI the QEMU accelerator uses. */
Run run_c_abi(Host &host)
{
    make_regions(host);
    std::vector<xlt_ram_region> abi_regions;
    for (const HostOps::RamRegion &r : host.regions)
        abi_regions.push_back(xlt_ram_region{r.base, r.size, r.host, r.exec ? 1 : 0});

    xlt_host_ops cops{};
    std::memset(&cops, 0, sizeof(cops));
    cops.opaque = &host;
    cops.ram = host.fw.data();
    cops.ram_base = kFwBase;
    cops.ram_size = kFwSize;
    cops.write_mem = [](void *opaque, uint64_t addr, uint64_t value, unsigned size) {
        host_write_mem(opaque, addr, value, size);
    };
    cops.hvc = [](void *opaque, xlt_cpu_regs *regs, uint32_t imm) {
        auto *h = static_cast<Host *>(opaque);
        h->hvc_calls++;
        regs->halted = 1;
        regs->exit_code = 0;
        (void)imm;
    };
    cops.fatal = [](void *, const char *message, int code) { host_fatal(nullptr, message, code); };
    cops.mmio_regions = reinterpret_cast<const xlt_mmio_region *>(kWindows);
    cops.mmio_region_count = 1;
    cops.ram_regions = abi_regions.data();
    cops.ram_region_count = static_cast<unsigned>(abi_regions.size());

    Run run;
    unsetenv("XLT_P2_FORCE");
    xlt_engine *engine = xlt_engine_create(&cops);
    CHECK(engine != nullptr);
    char error[512] = {0};
    if (engine == nullptr)
        return run;
    if (xlt_engine_init(engine, error, sizeof(error)) != 0) {
        run.error = error;
        xlt_engine_destroy(engine);
        return run;
    }
    xlt_cpu_regs regs{};
    regs.pc = kFwBase;
    regs.sp = kStackTop;
    run.rc = xlt_engine_run(engine, &regs, 200000, error, sizeof(error));
    run.error = error;
    std::memcpy(&run.regs, &regs, sizeof(regs));
    run.serial = host.serial;
    run.hvc_calls = host.hvc_calls;
    xlt_engine_destroy(engine);
    return run;
}

void check_banner_and_memory(Host &host, const Run &run)
{
    CHECK(run.rc == 0);
    if (run.rc != 0)
        std::fprintf(stderr, "  run error: %s\n", run.error.c_str());
    CHECK(run.regs.halted == 1);
    CHECK(run.regs.exit_code == 0);
    CHECK(run.hvc_calls == 1);
    CHECK(run.serial == std::string("XLT-RAM-REGIONS-OK\r\n"));
    /* Firmware region: the guest's own store, then the cross-region store from DRAM. */
    CHECK(get_u64(host.fw, 0x100) == kMagic);
    CHECK(get_u64(host.fw, 0x108) == kMagic);
    /* DRAM region: executed-in-region read-modify-write of the pre-filled slot. */
    CHECK(get_u64(host.dram, 0x100) == 0xab);
    CHECK(std::memcmp(host.dram.data() + 0x800, "XLT-RAM-REGIONS-OK", 18) == 0);
    /* The data-only window was untouched by case 1. */
    CHECK(get_u64(host.scratch, 0x10) == 0x5a5a5a5a5a5a5a5aULL);
}

void test_jit_cross_region_execution()
{
    Host host;
    build_firmware(host);
    build_dram(host);
    const Run run = run_libxlt(host);
    check_banner_and_memory(host, run);
}

/* Case 3: the P2 interpreter over the same region table. */
void test_p2_cross_region_execution()
{
    Host host;
    build_firmware(host);
    build_dram(host);
    make_regions(host);
    HostOps ops = make_ops(host);
    ops.mmio_regions = kWindows;
    ops.mmio_region_count = 1;

    CpuRegs regs{};
    regs.pc = kFwBase;
    regs.sp = kStackTop;
    std::string error;
    P2Engine engine(&ops, &regs);
    uint64_t executed = 0;
    engine.activate(); /* direct P2Engine::run() caller: SCTLR.M stays 0 in flat mode */
    const int rc = engine.run(200000, &executed, &error);

    Run run;
    run.rc = rc;
    run.error = error;
    run.regs = regs;
    run.serial = host.serial;
    run.hvc_calls = host.hvc_calls;
    check_banner_and_memory(host, run);
}

void test_c_abi_cross_region_execution()
{
    Host host;
    build_firmware(host);
    build_dram(host);
    const Run run = run_c_abi(host);
    check_banner_and_memory(host, run);
}

void test_data_only_region_is_not_a_pc()
{
    Host host;
    build_firmware_data_only(host);
    const Run run = run_libxlt(host);
    /* The read from the data-only window succeeded... */
    CHECK(get_u64(host.fw, 0x110) == 0x5a5a5a5a5a5a5a5aULL);
    /* ...and the branch into it was refused with a bad-PC diagnostic, not a decode of data. */
    CHECK(run.rc == -1);
    CHECK(run.error.find("bad PC") != std::string::npos);
    CHECK(run.regs.halted == 0);
}

/* Case 5: no region table at all — the legacy single window must behave exactly as before. */
void test_legacy_single_window()
{
    Host host;
    build_firmware(host);
    build_dram(host);
    HostOps ops{};
    ops.opaque = &host;
    ops.ram = host.fw.data();
    ops.ram_base = kFwBase;
    ops.ram_size = kFwSize;
    ops.write_mem = host_write_mem;
    ops.hvc = host_hvc;
    ops.fatal = host_fatal;
    ops.mmio_regions = kWindows;
    ops.mmio_region_count = 1;
    /* No ops.ram_regions: the DRAM branch is outside the window, so it must still be a bad PC. */
    unsetenv("XLT_P2_FORCE");
    CpuRegs regs{};
    regs.pc = kFwBase;
    regs.sp = kStackTop;
    std::string error;
    LibXlt lib(ops);
    CHECK(lib.init(&error));
    const int rc = lib.run(&regs, 200000, false, nullptr, &error);
    CHECK(rc == -1);
    CHECK(error.find("bad PC") != std::string::npos);
    CHECK(host.serial.empty());
    /* Firmware-side store before the branch still happened. */
    CHECK(get_u64(host.fw, 0x100) == kMagic);
}

} // namespace

int main()
{
    test_jit_cross_region_execution();
    test_p2_cross_region_execution();
    test_c_abi_cross_region_execution();
    test_data_only_region_is_not_a_pc();
    test_legacy_single_window();

    if (g_failures == 0) {
        std::printf("ram regions (M1.4a): %d checks passed\n", g_checks);
        return 0;
    }
    std::fprintf(stderr, "ram regions (M1.4a): %d/%d checks FAILED\n", g_failures, g_checks);
    return 1;
}
