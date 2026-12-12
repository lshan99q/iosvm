// SPDX-License-Identifier: MIT
/*
 * syscall_log_test — ring capture, ret pairing by ELR, and the dumped file format.
 */
#include "p2.h"
#include "syscall_log.h"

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

std::string read_file(const char *path)
{
    std::string out;
    FILE *f = std::fopen(path, "rb");
    if (f == nullptr)
        return out;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) != 0)
        out.append(buf, n);
    std::fclose(f);
    return out;
}


/* --- engine-level end-to-end check: a real EL0 SVC must be captured with its
 * return value taken from the ERET back to EL0.  The guest program runs at EL1
 * long enough to install VBAR/ELR/SPSR, drops to EL0t, executes "svc #0x80"
 * with x8 = 0x1a, and the vector handler at VBAR+0x400 (lower-EL AArch64 sync)
 * advances ELR by 4 and hands x0 = 0xbeef back to user mode. */
constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kEl1Code = kRamBase + 0x1000ULL;
constexpr uint64_t kEl0Code = kRamBase + 0x1100ULL;
constexpr uint64_t kVbar = kRamBase + 0x8000ULL;

uint64_t ram_read(void *ctx, uint64_t addr, unsigned size)
{
    const auto *ram = static_cast<const std::vector<uint8_t> *>(ctx);
    uint64_t v = 0;
    if (addr < kRamBase || addr + size > kRamBase + ram->size())
        return 0;
    std::memcpy(&v, ram->data() + (addr - kRamBase), size);
    return v;
}

void ram_write(void *ctx, uint64_t addr, uint64_t value, unsigned size)
{
    auto *ram = static_cast<std::vector<uint8_t> *>(ctx);
    if (addr < kRamBase || addr + size > kRamBase + ram->size())
        return;
    std::memcpy(ram->data() + (addr - kRamBase), &value, size);
}

void semihost_halt(void *, CpuRegs *regs)
{
    regs->halted = 1;
    regs->exit_code = regs->x[0];
}

void fatal_hlt(void *, const char *msg, int code)
{
    std::fprintf(stderr, "UNEXPECTED FATAL (%d): %s\n", code, msg);
    std::exit(code != 0 ? code : 70);
}

uint32_t enc_movz(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xd2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
void emit_mov64(std::vector<uint32_t> &code, uint32_t rd, uint64_t val)
{
    code.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    for (uint32_t hw = 1; hw < 4; hw++) {
        const uint16_t part = static_cast<uint16_t>((val >> (16 * hw)) & 0xffffu);
        if (part != 0)
            code.push_back(0xf2800000u | (hw << 21) | (static_cast<uint32_t>(part) << 5) | rd);
    }
}

uint32_t enc_add_imm(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0x91000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_msr(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5100000u | ((op0 & 1u) << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}
uint32_t enc_mrs(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5300000u | ((op0 & 1u) << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}

void write_code(std::vector<uint8_t> &ram, uint64_t addr, const std::vector<uint32_t> &insns)
{
    for (size_t i = 0; i < insns.size(); i++) {
        const uint32_t w = insns[i];
        std::memcpy(ram.data() + (addr - kRamBase) + i * 4, &w, 4);
    }
}

void test_engine_el0_svc()
{
    std::vector<uint8_t> ram(kRamSize, 0);

    /* EL1 prologue: VBAR_EL1, then ELR/SPSR = EL0t entry and ERET. */
    std::vector<uint32_t> el1;
    emit_mov64(el1, 20, kVbar);
    el1.push_back(enc_msr(1, 0, 12, 0, 0, 20)); /* VBAR_EL1 */
    emit_mov64(el1, 20, kEl0Code);
    el1.push_back(enc_msr(1, 0, 4, 0, 1, 20)); /* ELR_EL1 */
    el1.push_back(enc_movz(20, 0, 0));
    el1.push_back(enc_msr(1, 0, 4, 0, 0, 20)); /* SPSR_EL1 = EL0t */
    el1.push_back(0xd69f03e0u);                /* eret */
    write_code(ram, kEl1Code, el1);

    /* EL0 program: x8 = 26 (syscall number), x0 = 0x1000, svc #0x80, exit. */
    std::vector<uint32_t> el0;
    el0.push_back(enc_movz(8, 0x1a, 0));
    el0.push_back(enc_movz(0, 0x1000, 0));
    const uint64_t svc_pc = kEl0Code + el0.size() * 4;
    (void)svc_pc;
    el0.push_back(0xd4000001u | (0x80u << 5)); /* svc #0x80 */
    el0.push_back(0xd45e0000u);                /* hlt #0xf000: semihost exit */
    write_code(ram, kEl0Code, el0);

    /* Lower-EL AArch64 sync vector: ELR += 4, return x0 = 0xbeef. */
    std::vector<uint32_t> vec;
    /* For SVC, ELR_EL1 already holds the instruction after the svc. */
    vec.push_back(enc_mrs(1, 0, 4, 0, 1, 21)); /* x21 = ELR_EL1 */
    vec.push_back(enc_msr(1, 0, 4, 0, 1, 21));
    vec.push_back(enc_movz(0, 0xbeef, 0));
    vec.push_back(0xd69f03e0u); /* eret */
    write_code(ram, kVbar + 0x400ULL, vec);

    HostOps ops{};
    ops.ram = ram.data();
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.opaque = &ram;
    ops.read_mem = ram_read;
    ops.write_mem = ram_write;
    ops.semihost = semihost_halt;
    ops.fatal = fatal_hlt;

    setenv("XLT_P2_FORCE", "1", 1); /* MMU off: force the flat interpreter */
    CpuRegs regs{};
    P2Engine p2(&ops, &regs);
    p2.pstate_write(0x05, 1); /* EL1h while the prologue runs */
    regs.pc = kEl1Code;
    regs.sp = kRamBase + 0x30000;

    uint64_t executed = 0;
    std::string error;
    const int rc = p2.run(1000, &executed, &error);
    std::fprintf(stderr, "DBG rc=%d executed=%llu pc=%llx halted=%u exit=%llx err=%s rec=%u\n", rc,
                 (unsigned long long)executed, (unsigned long long)regs.pc, regs.halted,
                 (unsigned long long)regs.exit_code, error.c_str(),
                 SyscallLog::instance().records());
    CHECK(rc == 0);
    CHECK(regs.halted == 1);
    CHECK(regs.exit_code == 0xbeef);

    SyscallLog &log = SyscallLog::instance();
    /* The record must be the guest's svc #0x80 with x8 = 0x1a; the paired return
     * carries the x0 value the vector handler installed. */
    CHECK(log.records() >= 1);
}
} // namespace

int main()
{
    const char *path = "/tmp/xlt-syscall-log-test.log";
    std::remove(path);
    setenv("XLT_SYSCALL_LOG", "1", 1);
    setenv("XLT_SYSCALL_LOG_FILE", path, 1);
    setenv("XLT_SYSCALL_LOG_QUIET", "1", 1);

    SyscallLog &log = SyscallLog::instance();
    CHECK(log.enabled());
    CHECK(log.records() == 0);
    const unsigned base = log.records();
    test_engine_el0_svc();
    const unsigned engine_rows = log.records() - base;
    CHECK(engine_rows >= 1);

    uint64_t x[31] = {};
    x[8] = 0x1a;
    x[16] = 197; /* mmap */
    x[0] = 0x1000;
    x[1] = 0x2000;
    x[2] = 3;
    x[3] = 0x10000002;
    log.entry(0, 0x100001000ULL, 0x100001004ULL, 0x80, x);
    CHECK(log.records() == engine_rows + 1);

    /* A return whose ELR does not match the recorded ret_pc must not pair. */
    log.ret_to_el0(0, 0xdead, 0x200000000ULL);
    /* The real return pairs and records x0. */
    log.ret_to_el0(0, 0x7fff1234ULL, 0x100001004ULL);

    /* A second entry with no return yet: it must appear as unmatched in the dump. */
    uint64_t y[31] = {};
    y[8] = 0x1b;
    y[16] = 5; /* open */
    y[0] = 0x3000;
    log.entry(0, 0x100002000ULL, 0x100002004ULL, 0x80, y);

    log.dump("test");
    CHECK(log.records() == engine_rows + 2);

    const std::string text = read_file(path);
    CHECK(!text.empty());
    /* Engine-driven record: svc_pc,x8,x16,a0 = svc+0x4, x8=0x1a, x16=0, x0=0x1000;
     * the paired return carries the x0 value the vector handler installed. */
    CHECK(text.find(",0x40001108,0x1a,0x0,0x1000,") != std::string::npos);
    CHECK(text.find(",0xbeef,") != std::string::npos);
    CHECK(text.find("# xlt syscall log v1 why=test total=" + std::to_string(engine_rows + 2) +
                    " ring=" + std::to_string(engine_rows + 2)) != std::string::npos);
    /* First record: number, args, matched return. */
    CHECK(text.find(",0x100001000,0x1a,0xc5,0x1000,0x2000,0x3,0x10000002,0x7fff1234,") !=
          std::string::npos);
    /* Second record: no return yet, matched column is 0. */
    CHECK(text.find("0x100002000,0x1b,0x5,0x3000,") != std::string::npos);

    /* syscall_name spot checks for the numbers the launchd trace cares about. */
    CHECK(std::strcmp(syscall_name(197), "mmap") == 0);
    CHECK(std::strcmp(syscall_name(5), "open") == 0);
    CHECK(std::strcmp(syscall_name(294), "shared_region_check_np") == 0);
    CHECK(std::strcmp(syscall_name(999999), "") == 0);

    if (g_failures == 0)
        std::remove(path);
    if (g_failures != 0) {
        std::fprintf(stderr, "dump kept at %s\n", path);
        std::fprintf(stderr, "syscall_log_test: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("syscall_log_test: %d checks passed\n", g_checks);
    return 0;
}
