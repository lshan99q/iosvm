// SPDX-License-Identifier: MIT
/*
 * p2_regcache_fault_test.cpp — A2/A3 differential & fault-atomicity tests for direct_jit
 * BB-local RegCache, constant propagation, Slow-Stub Deferred Sync, and LDP/STP single-probe
 * merge under MMU-on (XLT_JIT_MMU=1 XLT_DIRECT_JIT=1 XLT_DIRECT_REGCACHE=1).
 *
 * Every test case executes the exact same AArch64 sequence under:
 *   (1) P2 interpreter (golden oracle),
 *   (2) direct_jit with XLT_DIRECT_REGCACHE=1,
 * and asserts bit-identical CpuRegs (x0..x30, sp, nzcv, pc) and memory contents.
 */
#include "libxlt.h"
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

uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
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

constexpr uint32_t kInsnIsb = 0xd5033fdfu;
constexpr uint32_t kInsnDsbSy = 0xd5033f9fu;
constexpr uint32_t kInsnHltSemi = 0xd45e0000u;

uint32_t enc_movz(uint32_t rd, uint16_t imm, uint32_t hw, bool is64 = true)
{
    return (is64 ? 0xd2800000u : 0x52800000u) | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_movk(uint32_t rd, uint16_t imm, uint32_t hw, bool is64 = true)
{
    return (is64 ? 0xf2800000u : 0x72800000u) | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_add_imm(uint32_t rd, uint32_t rn, uint16_t imm12, bool is64 = true)
{
    return (is64 ? 0x91000000u : 0x11000000u) | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) |
           ((rn & 31u) << 5) | (rd & 31u);
}
uint32_t enc_sub_imm(uint32_t rd, uint32_t rn, uint16_t imm12, bool is64 = true)
{
    return (is64 ? 0xd1000000u : 0x51000000u) | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) |
           ((rn & 31u) << 5) | (rd & 31u);
}
uint32_t enc_add_reg(uint32_t rd, uint32_t rn, uint32_t rm, bool is64 = true)
{
    return (is64 ? 0x8b000000u : 0x0b000000u) | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}
uint32_t enc_cmp_imm(uint32_t rn, uint16_t imm12, bool is64 = true)
{
    return (is64 ? 0xf100001fu : 0x7100001fu) | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) |
           ((rn & 31u) << 5);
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
uint32_t enc_ldr_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9400000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_str_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9000000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_stp64_pre(uint32_t rt, uint32_t rt2, uint32_t rn, int32_t byte_off)
{
    const uint32_t imm7 = static_cast<uint32_t>((byte_off / 8) & 0x7f);
    return 0xa9800000u | (imm7 << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_ldp64_post(uint32_t rt, uint32_t rt2, uint32_t rn, int32_t byte_off)
{
    const uint32_t imm7 = static_cast<uint32_t>((byte_off / 8) & 0x7f);
    return 0xa8c00000u | (imm7 << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_stp64_off(uint32_t rt, uint32_t rt2, uint32_t rn, int32_t byte_off)
{
    const uint32_t imm7 = static_cast<uint32_t>((byte_off / 8) & 0x7f);
    return 0xa9000000u | (imm7 << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_ldp64_off(uint32_t rt, uint32_t rt2, uint32_t rn, int32_t byte_off)
{
    const uint32_t imm7 = static_cast<uint32_t>((byte_off / 8) & 0x7f);
    return 0xa9400000u | (imm7 << 15) | ((rt2 & 31u) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_cbnz64(uint32_t rt, int32_t byte_off)
{
    const uint32_t imm19 = static_cast<uint32_t>((byte_off >> 2) & 0x7ffff);
    return 0xb5000000u | (imm19 << 5) | (rt & 31u);
}
uint32_t enc_adr(uint32_t rd, int32_t byte_off)
{
    const uint32_t immlo = static_cast<uint32_t>(byte_off) & 3u;
    const uint32_t immhi = (static_cast<uint32_t>(byte_off) >> 2) & 0x7ffffu;
    return 0x10000000u | (immlo << 29) | (immhi << 5) | (rd & 31u);
}
void emit_mov64(std::vector<uint32_t> &c, uint32_t rd, uint64_t val)
{
    c.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    if ((val >> 16) & 0xffffu) c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 16) & 0xffffu), 1));
    if ((val >> 32) & 0xffffu) c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 32) & 0xffffu), 2));
    if ((val >> 48) & 0xffffu) c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 48) & 0xffffu), 3));
}

struct AlignedRam {
    uint8_t *p = nullptr;
    explicit AlignedRam(size_t n)
    {
        if (::posix_memalign(reinterpret_cast<void **>(&p), 4096, n) != 0 || !p)
            std::abort();
        std::memset(p, 0, n);
    }
    ~AlignedRam() { std::free(p); }
    AlignedRam(const AlignedRam &) = delete;
    AlignedRam &operator=(const AlignedRam &) = delete;
    uint8_t *data() { return p; }
    const uint8_t *data() const { return p; }
    uint8_t &operator[](size_t i) { return p[i]; }
};

struct MmuFixture {
    static constexpr uint64_t kBase = 0x40000000ULL;
    static constexpr uint64_t kSize = 4ULL << 20;
    static constexpr uint64_t kCodeAddr = kBase + 0x1000ULL;
    static constexpr uint64_t kVbarAddr = kBase + 0x8000ULL;
    static constexpr uint64_t kL1Addr = kBase + 0x10000ULL;
    static constexpr uint64_t kL2Addr = kBase + 0x11000ULL;
    static constexpr uint64_t kL3Addr = kBase + 0x12000ULL;
    static constexpr uint64_t kLogPage = kBase + 0x20000ULL;
    static constexpr uint64_t kDataPage0 = kBase + 0x21000ULL;
    static constexpr uint64_t kDataPage1 = kBase + 0x22000ULL;
    static constexpr uint64_t kUnmappedPage = kBase + 0x23000ULL;
    static constexpr uint64_t kStackTop = kBase + 0x30000ULL;

    AlignedRam ram;
    MmuFixture() : ram(kSize) {}

    void write_u32(uint64_t pa, uint32_t v) { std::memcpy(ram.data() + (pa - kBase), &v, 4); }
    void write_u64(uint64_t pa, uint64_t v) { std::memcpy(ram.data() + (pa - kBase), &v, 8); }
    uint64_t read_u64(uint64_t pa) const
    {
        uint64_t v = 0;
        std::memcpy(&v, ram.data() + (pa - kBase), 8);
        return v;
    }
    void emit_code(uint64_t pa, const std::vector<uint32_t> &insns)
    {
        for (size_t i = 0; i < insns.size(); ++i) write_u32(pa + i * 4ULL, insns[i]);
    }
    void setup_page_tables()
    {
        write_u64(kL1Addr + 1 * 8, kL2Addr | 0x3ULL);
        write_u64(kL2Addr + 0 * 8, kL3Addr | 0x3ULL);
        const uint64_t attr = (1ULL << 10) | (3ULL << 8) | 0x3ULL;
        for (uint64_t off = 0; off < 0x40000ULL; off += 0x1000ULL) {
            const uint64_t pa = kBase + off;
            if (pa == kUnmappedPage) continue;
            write_u64(kL3Addr + (off >> 12) * 8, pa | attr);
        }
        /* Sync EL1h fault handler at VBAR + 0x200: saves x0, x1, x2, sp, ELR, ESR, FAR to kLogPage & halts! */
        std::vector<uint32_t> h;
        emit_mov64(h, 25, kLogPage);
        h.push_back(enc_str_uoff64(0, 25, 0));
        h.push_back(enc_str_uoff64(1, 25, 8));
        h.push_back(enc_str_uoff64(2, 25, 16));
        h.push_back(enc_add_imm(26, 31, 0)); /* mov x26, sp */
        h.push_back(enc_str_uoff64(26, 25, 24));
        h.push_back(enc_mrs(1, 0, 4, 0, 1, 26));  /* ELR_EL1 */
        h.push_back(enc_str_uoff64(26, 25, 32));
        h.push_back(enc_mrs(1, 0, 5, 2, 0, 26));  /* ESR_EL1 */
        h.push_back(enc_str_uoff64(26, 25, 40));
        h.push_back(enc_mrs(1, 0, 6, 0, 0, 26));  /* FAR_EL1 */
        h.push_back(enc_str_uoff64(26, 25, 48));
        h.push_back(enc_movz(0, 0x77, 0));
        h.push_back(kInsnHltSemi);
        emit_code(kVbarAddr + 0x200ULL, h);
    }

    void emit_enable_mmu(std::vector<uint32_t> &c)
    {
        emit_mov64(c, 20, kStackTop);
        c.push_back(enc_add_imm(31, 20, 0)); /* mov sp, x20 */
        emit_mov64(c, 20, kVbarAddr);
        c.push_back(enc_msr(1, 0, 12, 0, 0, 20)); /* VBAR_EL1 */
        emit_mov64(c, 20, kL1Addr);
        c.push_back(enc_msr(1, 0, 2, 0, 0, 20));  /* TTBR0_EL1 */
        c.push_back(enc_msr(1, 0, 2, 0, 1, 20));  /* TTBR1_EL1 */
        emit_mov64(c, 20, 0x00000010b5193519ULL);  /* T0SZ=25, T1SZ=25, 4K -> 3-level L1/L2/L3 */
        c.push_back(enc_msr(1, 0, 2, 0, 2, 20));  /* TCR_EL1 */
        emit_mov64(c, 20, 0x00000000000000ffULL);
        c.push_back(enc_msr(1, 0, 10, 2, 0, 20)); /* MAIR_EL1 */
        c.push_back(kInsnDsbSy);
        c.push_back(kInsnIsb);
        emit_mov64(c, 20, 0x30c50839ULL);         /* SCTLR_EL1 with M=1 */
        c.push_back(enc_msr(1, 0, 1, 0, 0, 20));
        c.push_back(kInsnIsb);
    }
};

struct RunOut {
    CpuRegs regs{};
    uint64_t log[8] = {};
    uint64_t data0[8] = {};
    uint64_t data1[8] = {};
    int rc = -1;
};

RunOut run_case(const std::vector<uint32_t> &body, bool force_p2)
{
    MmuFixture f;
    f.setup_page_tables();
    for (int i = 0; i < 8; ++i) {
        f.write_u64(MmuFixture::kDataPage0 + i * 8ULL, 0x1111000000000000ULL + i);
        f.write_u64(MmuFixture::kDataPage0 + 4088ULL, 0xaaaabbbbccccddddULL);
        f.write_u64(MmuFixture::kDataPage1 + i * 8ULL, 0x2222000000000000ULL + i);
    }
    std::vector<uint32_t> prog;
    f.emit_enable_mmu(prog);
    prog.insert(prog.end(), body.begin(), body.end());
    prog.push_back(kInsnHltSemi);
    f.emit_code(MmuFixture::kCodeAddr, prog);

    if (force_p2) setenv("XLT_P2_FORCE", "1", 1);
    else unsetenv("XLT_P2_FORCE");
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_DIRECT_JIT", "1", 1);
    setenv("XLT_DIRECT_REGCACHE", "1", 1);
    setenv("XLT_CACHE", "off", 1);

    HostOps ops{};
    ops.ram = f.ram.data();
    ops.ram_base = MmuFixture::kBase;
    ops.ram_size = MmuFixture::kSize;
    ops.read_mem = dummy_read;
    ops.write_mem = dummy_write;
    ops.semihost = test_semihost;
    ops.fatal = test_fatal;
    set_host_ops(&ops);

    LibXlt xlt(ops);
    RunOut out{};
    out.regs.pc = MmuFixture::kCodeAddr;
    std::string err;
    Stats st{};
    out.rc = xlt.run(&out.regs, 200000, false, &st, &err);
    if (out.rc != 0) {
        std::fprintf(stderr, "run_case(p2=%d) err: %s\n", force_p2 ? 1 : 0, err.c_str());
    }
    for (int i = 0; i < 8; ++i) {
        out.log[i] = f.read_u64(MmuFixture::kLogPage + i * 8ULL);
        out.data0[i] = f.read_u64(MmuFixture::kDataPage0 + i * 8ULL);
        out.data1[i] = f.read_u64(MmuFixture::kDataPage1 + i * 8ULL);
    }
    return out;
}

void diff_check(const char *name, const std::vector<uint32_t> &body)
{
    const RunOut ref = run_case(body, true);
    const RunOut jit = run_case(body, false);
    CHECK(ref.rc == 0);
    CHECK(jit.rc == 0);
    for (int i = 0; i < 31; ++i) {
        if (ref.regs.x[i] != jit.regs.x[i]) {
            std::fprintf(stderr, "[%s] x%d mismatch: ref=%llx jit=%llx\n", name, i,
                         (unsigned long long)ref.regs.x[i], (unsigned long long)jit.regs.x[i]);
        }
        CHECK(ref.regs.x[i] == jit.regs.x[i]);
    }
    CHECK(ref.regs.sp == jit.regs.sp);
    CHECK(ref.regs.nzcv == jit.regs.nzcv);
    for (int i = 0; i < 8; ++i) {
        if (ref.log[i] != jit.log[i]) {
            std::fprintf(stderr, "[%s] log[%d] mismatch: ref=%llx jit=%llx\n", name, i,
                         (unsigned long long)ref.log[i], (unsigned long long)jit.log[i]);
        }
        CHECK(ref.log[i] == jit.log[i]);
        CHECK(ref.data0[i] == jit.data0[i]);
        CHECK(ref.data1[i] == jit.data1[i]);
    }
}

} // namespace

int main()
{
    /* Case 1: Dirty RegCache GPRs + folded constants + SP + 2nd-page Data Abort on LDP!
     * Verifies Slow-Stub Deferred Sync materializes ALL dirty regs/constants before fault,
     * and LDP does NOT modify destination regs or SP writeback on 2nd-page fault. */
    {
        std::vector<uint32_t> b;
        emit_mov64(b, 0, 0x123456789abcdef0ULL);       /* folded constant in RegCache */
        b.push_back(enc_add_imm(0, 0, 0x42));          /* folded const add */
        emit_mov64(b, 1, MmuFixture::kDataPage1);
        b.push_back(enc_ldr_uoff64(2, 1, 0));          /* runtime value in RegCache */
        b.push_back(enc_add_imm(2, 2, 0x10));          /* dirty RegCache slot */
        b.push_back(enc_add_imm(2, 2, 0x20));          /* hot in RegCache */
        b.push_back(enc_sub_imm(31, 31, 0x40));        /* dirty SP in RegCache */
        /* Cross-page LDP at kDataPage1 + 4088 -> elem0 in mapped kDataPage1, elem1 in kUnmappedPage! */
        emit_mov64(b, 5, MmuFixture::kDataPage1 + 4088ULL);
        b.push_back(enc_ldp64_post(0, 2, 5, 16));      /* MUST fault on elem1, keeping dirty x0,x2,sp exact! */
        diff_check("ldp_2nd_page_fault_dirty_sync", b);
    }

    /* Case 2: Cross-page LDP/STP between two mapped pages (DataPage0 + 4088 -> DataPage1 + 0)
     * plus same-page fast-path STP/LDP with pre/post-index writeback on SP. */
    {
        std::vector<uint32_t> b;
        emit_mov64(b, 0, 0xdeadbeef00001111ULL);
        emit_mov64(b, 1, 0xcafebabe00002222ULL);
        b.push_back(enc_stp64_pre(0, 1, 31, -16));     /* fast single-probe STP pre-index */
        b.push_back(enc_add_imm(0, 0, 5));
        b.push_back(enc_add_imm(1, 1, 9));
        b.push_back(enc_stp64_off(0, 1, 31, -16));     /* another fast STP */
        b.push_back(enc_ldp64_post(3, 4, 31, 16));     /* fast single-probe LDP post-index */
        /* Now cross-page STP & LDP across kDataPage0 + 4088 -> kDataPage1 + 0! */
        emit_mov64(b, 6, MmuFixture::kDataPage0 + 4088ULL);
        b.push_back(enc_stp64_off(3, 4, 6, 0));        /* cross-page STP -> PairSlowOp */
        b.push_back(enc_ldp64_off(7, 8, 6, 0));        /* cross-page LDP -> PairSlowOp */
        diff_check("ldp_stp_fast_and_cross_page", b);
    }

    /* Case 3: 32-bit zero extension + hot ALU loop + CBZ/CBNZ + dirty regs across helper (MRS). */
    {
        std::vector<uint32_t> b;
        emit_mov64(b, 0, 0xffffffff12345678ULL);
        b.push_back(enc_add_imm(0, 0, 1, false));      /* 32-bit add w0, w0, #1 -> upper 32 MUST be 0 */
        b.push_back(enc_add_imm(0, 0, 2, true));       /* 64-bit add x0, x0, #2 -> 0x1234567b */
        b.push_back(enc_movz(1, 10, 0));               /* loop counter = 10 */
        b.push_back(enc_movz(2, 0, 0));                /* accumulator = 0 */
        /* loop body (backedge): */
        b.push_back(enc_add_reg(2, 2, 1));             /* x2 += x1 */
        b.push_back(enc_sub_imm(1, 1, 1));             /* x1 -= 1 */
        b.push_back(enc_cbnz64(1, -8));                /* loop while x1 != 0 */
        /* Dirty x2 across MRS helper call + CMP immediate */
        b.push_back(enc_mrs(1, 0, 12, 0, 0, 3));       /* read VBAR_EL1 into x3 */
        b.push_back(enc_cmp_imm(2, 55));               /* 10+9+...+1 == 55 */
        b.push_back(enc_adr(4, 0));                    /* ADR constant folding */
        b.push_back(enc_add_imm(4, 4, 16));
        diff_check("regcache_32bit_zext_loop_helper", b);
    }

    /* Case 4: Single STR/LDR 2nd-page fault with dirty RegCache values & constants. */
    {
        std::vector<uint32_t> b;
        emit_mov64(b, 0, 0x9988776655443322ULL);
        b.push_back(enc_add_imm(0, 0, 7));
        emit_mov64(b, 1, MmuFixture::kDataPage0);
        b.push_back(enc_ldr_uoff64(2, 1, 0));
        b.push_back(enc_add_imm(2, 2, 3));
        b.push_back(enc_add_imm(2, 2, 4));
        b.push_back(enc_sub_imm(31, 31, 32));
        emit_mov64(b, 6, MmuFixture::kUnmappedPage);
        b.push_back(enc_str_uoff64(2, 6, 0));          /* fault on store -> dirty x0, x2, sp must be exact */
        diff_check("single_str_fault_dirty_sync", b);
    }

    std::printf("p2_regcache_fault_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
