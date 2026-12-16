// SPDX-License-Identifier: MIT
/*
 * lift_last_pcs_test — the JIT block-entry LAST-PCS record must carry the block's
 * real first instruction word.
 *
 * t96l forensics showed every JIT block entry in the 4096-entry LAST-PCS ring as
 * w=0xd503201f (NOP): buildEntry() read the word as `ram + (entry_pc - page_base)`,
 * i.e. relative to the 4K page base instead of the host buffer's ram_base_addr
 * (and, under MMU-on, instead of the translated physical page r.pa_page).  The
 * interpreter-recorded entries were correct, so only JIT entries were wrong.
 *
 * This test runs a JIT block whose entry page (0x40001000) is far from the RAM
 * region base (0x40000000), so the wrong indexing lands on an unrelated zero word,
 * and checks the recorded LAST-PCS word equals the instruction at the entry PC:
 *   1) MMU-off flat JIT: entry word at entry_pc - ram_base_addr;
 *   2) MMU-on JIT:        entry word at r.pa_page | (entry_pc & 0xfff) == PA.
 */
#include "libxlt.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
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

uint64_t no_read(void *, uint64_t, unsigned)
{
    return 0;
}
void no_write(void *, uint64_t, uint64_t, unsigned) {}
void test_semihost(void *, CpuRegs *regs)
{
    regs->halted = 1;
    regs->exit_code = regs->x[0];
}
[[noreturn]] void test_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "UNEXPECTED FATAL (%d): %s\n", code, msg);
    std::exit(code != 0 ? code : 70);
}

constexpr uint32_t kInsnHltSemi = 0xd45e0000u; /* hlt #0xf000 */

uint32_t enc_movz(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xd2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_movk(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xf2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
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

void emit_mov64(std::vector<uint32_t> &code, uint32_t rd, uint64_t val)
{
    code.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    if ((val >> 16) & 0xffffu)
        code.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 16) & 0xffffu), 1));
    if ((val >> 32) & 0xffffu)
        code.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 32) & 0xffffu), 2));
    if ((val >> 48) & 0xffffu)
        code.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 48) & 0xffffu), 3));
}

constexpr uint64_t kBase = 0x40000000ULL;
constexpr uint64_t kSize = 8ULL << 20;
constexpr uint64_t kCodeAddr = kBase + 0x1000ULL;
constexpr uint64_t kVbarAddr = kBase + 0x8000ULL;
constexpr uint64_t kL1Addr = kBase + 0x10000ULL;
constexpr uint64_t kL2Addr = kBase + 0x11000ULL;
constexpr uint64_t kL3Addr = kBase + 0x12000ULL;
constexpr uint64_t kStackTop = kBase + 0x30000ULL;

struct Fixture {
    std::vector<uint8_t> ram;
    HostOps ops{};

    Fixture() : ram(kSize, 0)
    {
        ops.ram = ram.data();
        ops.ram_base = kBase;
        ops.ram_size = kSize;
        ops.read_mem = no_read;
        ops.write_mem = no_write;
        ops.semihost = test_semihost;
        ops.fatal = test_fatal;
    }

    void write_u64(uint64_t addr, uint64_t v)
    {
        std::memcpy(ram.data() + (addr - kBase), &v, 8);
    }
    void write_code(uint64_t addr, const std::vector<uint32_t> &insns)
    {
        for (size_t i = 0; i < insns.size(); i++) {
            uint32_t w = insns[i];
            std::memcpy(ram.data() + (addr - kBase) + i * 4, &w, 4);
        }
    }
    uint32_t read_word(uint64_t addr) const
    {
        uint32_t w = 0;
        std::memcpy(&w, ram.data() + (addr - kBase), 4);
        return w;
    }

    /* 4 KiB granule, 39-bit VA (T0SZ=25, start at L1). */
    void setup_tables()
    {
        write_u64(kL1Addr + 0 * 8, 0x00000000ULL | (1ULL << 10) | (1ULL << 2) | 1ULL);
        write_u64(kL1Addr + 1 * 8, kL2Addr | 3ULL);
        write_u64(kL2Addr + 0 * 8, kL3Addr | 3ULL);
        for (uint64_t i = 0; i < 512; i++) {
            uint64_t pa = kBase + i * 0x1000ULL;
            uint64_t desc = pa | (1ULL << 10) | (3ULL << 8) | 3ULL;
            write_u64(kL3Addr + i * 8, desc);
        }
    }

    void emit_enable_mmu(std::vector<uint32_t> &c)
    {
        emit_mov64(c, 20, kVbarAddr);
        c.push_back(enc_msr(1, 0, 12, 0, 0, 20)); /* VBAR_EL1 */
        emit_mov64(c, 20, 0x00000000000000ffULL);
        c.push_back(enc_msr(1, 0, 10, 2, 0, 20)); /* MAIR_EL1 */
        emit_mov64(c, 20, 25ULL);                 /* T0SZ=25, TG0=4K */
        c.push_back(enc_msr(1, 0, 2, 0, 2, 20));  /* TCR_EL1 */
        emit_mov64(c, 20, kL1Addr);
        c.push_back(enc_msr(1, 0, 2, 0, 0, 20));  /* TTBR0_EL1 */
        c.push_back(0xd5033f9fu);                 /* dsb sy */
        c.push_back(0xd5033fdfu);                 /* isb */
        c.push_back(enc_mrs(1, 0, 1, 0, 0, 20));  /* x20 = SCTLR_EL1 */
        emit_mov64(c, 21, 1ULL);
        c.push_back(0xaa150294u);                 /* orr x20, x20, x21 */
        c.push_back(enc_msr(1, 0, 1, 0, 0, 20));  /* SCTLR_EL1.M = 1 */
        c.push_back(0xd5033fdfu);                 /* isb */
    }

    int run(CpuRegs *regs, Stats *stats, std::string *err, uint64_t start_pc = kCodeAddr)
    {
        regs->pc = start_pc;
        regs->sp = kStackTop;
        regs->halted = 0;
        LibXlt lib(ops);
        if (!lib.init(err))
            return -1;
        return lib.run(regs, 500000, false, stats, err);
    }
};

/* Call xlt_last_pcs_dump_vcpu() and capture what it writes to stderr. */
std::string capture_last_pcs(unsigned vcpu, unsigned last_n)
{
    int fds[2];
    if (pipe(fds) != 0)
        return std::string();
    std::fflush(stderr);
    const int saved = dup(2);
    if (saved < 0) {
        close(fds[0]);
        close(fds[1]);
        return std::string();
    }
    dup2(fds[1], 2);
    close(fds[1]);
    xlt_last_pcs_dump_vcpu(vcpu, last_n);
    std::fflush(stderr);
    dup2(saved, 2);
    close(saved);
    std::string out;
    char buf[512];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof(buf))) > 0)
        out.append(buf, static_cast<size_t>(n));
    close(fds[0]);
    return out;
}

/* Find every "pc=<entry_pc> w=<word>" line for entry_pc in the dump.  Returns the number
 * of matching entries and (through words) each word found. */
unsigned find_words_for_pc(const std::string &dump, uint64_t entry_pc, std::vector<uint32_t> *words)
{
    char needle[64];
    std::snprintf(needle, sizeof(needle), "pc=%016llx w=",
                  static_cast<unsigned long long>(entry_pc));
    unsigned count = 0;
    size_t pos = 0;
    const std::string needle_s(needle);
    while ((pos = dump.find(needle_s, pos)) != std::string::npos) {
        const size_t wpos = pos + needle_s.size();
        if (wpos + 8 <= dump.size()) {
            unsigned long w = 0;
            if (std::sscanf(dump.c_str() + wpos, "%8lx", &w) == 1) {
                words->push_back(static_cast<uint32_t>(w));
                count++;
            }
        }
        pos = wpos;
    }
    return count;
}

void check_entry_word(uint64_t entry_pc, uint32_t expected, const char *label)
{
    std::vector<uint32_t> words;
    const std::string dump = capture_last_pcs(0, 0);
    const unsigned n = find_words_for_pc(dump, entry_pc, &words);
    CHECK(n >= 1);
    bool all_ok = true;
    for (uint32_t w : words) {
        if (w != expected) {
            all_ok = false;
            std::fprintf(stderr, "  %s: LAST-PCS pc=%016llx w=%08x expected=%08x\n", label,
                         static_cast<unsigned long long>(entry_pc), w, expected);
        }
    }
    CHECK(all_ok);
}

void test_mmu_off_entry_word()
{
    unsetenv("XLT_JIT_MMU");
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_P2_FORCE");

    Fixture f;
    const std::vector<uint32_t> c = {
        enc_movz(0, 0x1234, 0), /* 0xd2824680: distinct first word */
        kInsnHltSemi,
    };
    f.write_code(kCodeAddr, c);

    CpuRegs regs{};
    Stats stats{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err);
    CHECK(rc == 0);
    CHECK(regs.halted == 1);
    CHECK(regs.x[0] == 0x1234ULL);
    CHECK(stats.blocks_executed >= 1);

    check_entry_word(kCodeAddr, 0xd2824680u, "mmu-off");
}

void test_mmu_on_entry_word()
{
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_JIT_THRESHOLD", "1", 1);
    unsetenv("XLT_P2_FORCE");

    Fixture f;
    f.setup_tables();

    /* VA 0x40006000 aliases PA 0x40002000: the VA page holds a different first word
     * (movz x0,#0x7777) than the PA page (movz x0,#0x4321), so a LAST-PCS read that
     * uses the VA / page base instead of the translated physical page is detectably wrong. */
    const uint64_t va_alias = kBase + 0x6000ULL;
    const uint64_t pa_alias = kBase + 0x2000ULL;
    const uint64_t l3_idx = (va_alias - kBase) >> 12;
    f.write_u64(kL3Addr + l3_idx * 8, pa_alias | (1ULL << 10) | (3ULL << 8) | 3ULL);

    /* Distinct entry page+offset from the MMU-off test so the process-global LAST-PCS ring
     * does not mix entries recorded for the same PC by an earlier scenario. */
    const uint64_t code_addr = kBase + 0x1800ULL;
    std::vector<uint32_t> c;
    f.emit_enable_mmu(c);
    emit_mov64(c, 10, va_alias);
    c.push_back(0xd61f0140u); /* br x10: leave the flat block, re-enter at the alias VA */
    f.write_code(code_addr, c);

    const uint32_t pa_word = enc_movz(0, 0x4321, 0);
    f.write_code(pa_alias, {pa_word, kInsnHltSemi});
    f.write_code(va_alias, {enc_movz(0, 0x7777, 0), kInsnHltSemi});

    CpuRegs regs{};
    Stats stats{};
    std::string err;
    const int rc = f.run(&regs, &stats, &err, code_addr);
    CHECK(rc == 0);
    CHECK(regs.halted == 1);
    CHECK(regs.x[0] == 0x4321ULL);
    CHECK(stats.blocks_executed >= 2);

    /* Block at the alias VA was translated with MMU on: the recorded entry word must be
     * the PA page's first instruction (0xd2886420), not the VA page's (0xd28eeee0). */
    check_entry_word(va_alias, enc_movz(0, 0x4321, 0), "mmu-on-alias");

    /* The flat prologue block at kCodeAddr must also show its real first instruction
     * (emit_mov64(kVbarAddr) -> movz x20, ...), not the ram_base-0 word (zero). */
    const uint32_t prologue_word = f.read_word(code_addr);
    CHECK(prologue_word != 0);
    check_entry_word(code_addr, prologue_word, "mmu-on-prologue");
}

} // namespace

int main()
{
    /* Arm the LAST-PCS ring before any translation caches the translate-time gate. */
    setenv("XLT_LAST_PCS", "1", 1);
    test_mmu_off_entry_word();
    test_mmu_on_entry_word();

    if (g_failures != 0) {
        std::fprintf(stderr, "lift_last_pcs_test: %d/%d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::fprintf(stdout, "lift_last_pcs_test: %d checks passed\n", g_checks);
    return 0;
}
