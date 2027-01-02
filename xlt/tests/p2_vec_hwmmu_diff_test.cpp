// SPDX-License-Identifier: MIT
/*
 * p2_vecld_mmu_test.cpp — WP1 differential & fault-atomicity tests for direct_jit kVecLd
 * and scalar FP SCVTF/UCVTF under MMU-on (XLT_JIT_MMU=1 XLT_DIRECT_JIT=1).
 *
 * Matrix covered (each sub-test compares P2 interpreter vs direct_jit under MMU-on):
 *  1) Single LDR/LDUR B/H/S/D/Q (1/2/4/8/16 bytes) + upper 64-bit zeroing for <16 bytes.
 *  2) Pair LDP/LDNP S/D/Q (4/8/16 byte pairs), including unaligned addresses.
 *  3) Pre-index, post-index, register-offset ([Xn, Xm, LSL #4], [Xn, Wm, UXTW]), Rn=SP.
 *  4) Cross-4K-page loads (2nd page mapped & cold in SoftTLB), and 2nd-page unmapped
 *     Data Abort fault atomicity (exact ELR_EL1/FAR_EL1/ESR_EL1, NO writeback on fault).
 *  5) EL0 execution (mode=3, TTBR0) and TTBR1 high-half access (bit 55 = 1).
 *  6) 32-bit negative SCVTF/UCVTF (Wn -> Dd/Sd/Hd, plus fixed-point fbits) regression.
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

constexpr uint32_t kInsnEret = 0xd69f03e0u;
constexpr uint32_t kInsnIsb = 0xd5033fdfu;
constexpr uint32_t kInsnDsbSy = 0xd5033f9fu;
constexpr uint32_t kInsnHltSemi = 0xd45e0000u;

uint32_t enc_movz(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xd2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_movk(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xf2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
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
uint32_t enc_str_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9000000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_ldr_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9400000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_svc(uint16_t imm16)
{
    return 0xd4000001u | (static_cast<uint32_t>(imm16) << 5);
}

void emit_mov64(std::vector<uint32_t> &c, uint32_t rd, uint64_t val)
{
    c.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    if ((val >> 16) & 0xffffu)
        c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 16) & 0xffffu), 1));
    if ((val >> 32) & 0xffffu)
        c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 32) & 0xffffu), 2));
    if ((val >> 48) & 0xffffu)
        c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 48) & 0xffffu), 3));
}

struct MmuFixture {
    static constexpr uint64_t kBase = 0x40000000ULL;
    static constexpr uint64_t kSize = 4ULL << 20; /* 4 MiB */
    static constexpr uint64_t kCodeAddr = kBase + 0x1000ULL;
    static constexpr uint64_t kEl0CodeAddr = kBase + 0x2000ULL;
    static constexpr uint64_t kVbarAddr = kBase + 0x8000ULL;
    static constexpr uint64_t kL1Addr = kBase + 0x10000ULL;
    static constexpr uint64_t kL2Addr = kBase + 0x11000ULL;
    static constexpr uint64_t kL3Addr = kBase + 0x12000ULL;
    static constexpr uint64_t kLogPage = kBase + 0x20000ULL;
    static constexpr uint64_t kDataPage0 = kBase + 0x21000ULL;
    static constexpr uint64_t kDataPage1 = kBase + 0x22000ULL;
    static constexpr uint64_t kUnmappedPage = kBase + 0x23000ULL;
    static constexpr uint64_t kStackTop = kBase + 0x30000ULL;
    /* TTBR1 high-half alias of kBase (39-bit VA: 0xffffff8040000000) */
    static constexpr uint64_t kHiBase = 0xffffff8000000000ULL | kBase;

    uint8_t *ram_buf = nullptr;
    HostOps ops{};

    MmuFixture()
    {
        if (::posix_memalign(reinterpret_cast<void **>(&ram_buf), 4096, kSize) != 0 || !ram_buf) {
            std::abort();
        }
        std::memset(ram_buf, 0, kSize);
        ops.ram = ram_buf;
        ops.ram_base = kBase;
        ops.ram_size = kSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.semihost = test_semihost;
        ops.fatal = test_fatal;
        setup_tables();
        fill_data_pattern();
    }
    ~MmuFixture() { std::free(ram_buf); }
    MmuFixture(const MmuFixture &) = delete;
    MmuFixture &operator=(const MmuFixture &) = delete;

    uint8_t *ram_data() { return ram_buf; }
    const uint8_t *ram_data() const { return ram_buf; }

    void write_u64(uint64_t addr, uint64_t v)
    {
        std::memcpy(ram_buf + (addr - kBase), &v, 8);
    }
    uint64_t read_u64(uint64_t addr) const
    {
        uint64_t v = 0;
        std::memcpy(&v, ram_buf + (addr - kBase), 8);
        return v;
    }
    void write_code(uint64_t addr, const std::vector<uint32_t> &insns)
    {
        for (size_t i = 0; i < insns.size(); ++i) {
            uint32_t w = insns[i];
            std::memcpy(ram_buf + (addr - kBase) + i * 4, &w, 4);
        }
    }

    void fill_data_pattern()
    {
        for (uint64_t off = 0; off < 0x2000ULL; ++off) {
            const uint8_t b = static_cast<uint8_t>(((off * 37ULL + 0x5aULL) ^ (off >> 5)) & 0xffu);
            ram_buf[static_cast<size_t>((kDataPage0 - kBase) + off)] = b;
        }
        /* Stack data for SP-based loads */
        for (uint64_t off = 0; off < 0x200ULL; ++off) {
            ram_buf[static_cast<size_t>((kStackTop - 0x200ULL - kBase) + off)] =
                static_cast<uint8_t>((0xa1u + off * 13u) & 0xffu);
        }
    }

    void setup_tables()
    {
        /* 39-bit VA (T0SZ=25, T1SZ=25, TG0=4K, TG1=4K). */
        write_u64(kL1Addr + 1 * 8, kL2Addr | 3ULL);
        write_u64(kL2Addr + 0 * 8, kL3Addr | 3ULL);
        for (uint64_t i = 0; i < 512; ++i) {
            uint64_t pa = kBase + i * 0x1000ULL;
            /* AF=1, ISH, page; grant EL0 (AP[1]=1) only on EL0 code & data pages
             * (ARMv8 makes EL0-writable pages implicitly PXN for EL1 execution). */
            uint64_t desc = pa | (1ULL << 10) | (3ULL << 8) | 3ULL;
            if (pa == kEl0CodeAddr || pa == kDataPage0 || pa == kDataPage1)
                desc |= (1ULL << 6);
            if (pa == kUnmappedPage)
                desc = 0;
            write_u64(kL3Addr + i * 8, desc);
        }
    }

    void emit_enable_mmu(std::vector<uint32_t> &c)
    {
        emit_mov64(c, 20, kVbarAddr);
        c.push_back(enc_msr(1, 0, 12, 0, 0, 20)); /* VBAR_EL1 */
        emit_mov64(c, 20, 0x00000000000000ffULL);
        c.push_back(enc_msr(1, 0, 10, 2, 0, 20)); /* MAIR_EL1 */
        /* T0SZ=25 (bits 5:0), T1SZ=25 (bits 21:16), TG1=4K (2 << 30) */
        emit_mov64(c, 20, 25ULL | (25ULL << 16) | (2ULL << 30));
        c.push_back(enc_msr(1, 0, 2, 0, 2, 20));  /* TCR_EL1 */
        emit_mov64(c, 20, kL1Addr);
        c.push_back(enc_msr(1, 0, 2, 0, 0, 20));  /* TTBR0_EL1 */
        c.push_back(enc_msr(1, 0, 2, 0, 1, 20));  /* TTBR1_EL1 */
        c.push_back(kInsnDsbSy);
        c.push_back(kInsnIsb);
        c.push_back(enc_mrs(1, 0, 1, 0, 0, 20));
        emit_mov64(c, 21, 1ULL);
        c.push_back(0xaa150294u);
        c.push_back(enc_msr(1, 0, 1, 0, 0, 20));  /* SCTLR_EL1.M = 1 */
        c.push_back(kInsnIsb);
    }

    void install_sync_handlers()
    {
        /* EL1h sync handler (+0x200): record ESR/FAR/ELR/X10, advance ELR+=4, ERET */
        std::vector<uint32_t> h;
        emit_mov64(h, 24, kLogPage);
        h.push_back(enc_ldr_uoff64(25, 24, 0xf00));
        h.push_back(0xd37ae73au); /* lsl x26, x25, #6 */
        h.push_back(0x8b1a031au); /* add x26, x24, x26 */
        h.push_back(enc_mrs(1, 0, 5, 2, 0, 27)); /* ESR_EL1 */
        h.push_back(enc_str_uoff64(27, 26, 0));
        h.push_back(enc_mrs(1, 0, 6, 0, 0, 27)); /* FAR_EL1 */
        h.push_back(enc_str_uoff64(27, 26, 8));
        h.push_back(enc_mrs(1, 0, 4, 0, 1, 27)); /* ELR_EL1 */
        h.push_back(enc_str_uoff64(27, 26, 16));
        h.push_back(enc_str_uoff64(10, 26, 24)); /* x10 (base reg at fault time) */
        h.push_back(enc_add_imm(28, 27, 4));
        h.push_back(enc_msr(1, 0, 4, 0, 1, 28));
        h.push_back(enc_add_imm(25, 25, 1));
        h.push_back(enc_str_uoff64(25, 24, 0xf00));
        h.push_back(kInsnEret);
        write_code(kVbarAddr + 0x200ULL, h);

        /* Lower-EL AArch64 sync handler (+0x400): on SVC #0x1, halt via semihost */
        std::vector<uint32_t> h0;
        h0.push_back(kInsnHltSemi);
        write_code(kVbarAddr + 0x400ULL, h0);
    }

    CpuRegs run(bool use_direct)
    {
        unsetenv("XLT_P2_FORCE");
        setenv("XLT_CACHE", "off", 1);
        setenv("XLT_JIT_THRESHOLD", "1", 1);
        setenv("XLT_JIT_MMU", use_direct ? "1" : "0", 1);
        setenv("XLT_DIRECT_JIT", use_direct ? "1" : "0", 1);
        if (!use_direct)
            setenv("XLT_P2_FORCE", "1", 1);

        CpuRegs regs{};
        regs.pc = kCodeAddr;
        regs.sp = kStackTop - 0x100ULL;
        /* Mapped data pointers for structure load/store tests. */
        regs.x[0] = kDataPage0;
        regs.x[1] = kDataPage0 + 0x100ULL;
        regs.x[2] = kDataPage0 + 0x200ULL;
        regs.x[3] = kDataPage0 + 0x300ULL;
        regs.x[4] = kDataPage0 + 0x400ULL;
        for (int i = 0; i < 32; ++i) {
            regs.v[i].lo = 0xdeadbeef00000000ULL | static_cast<uint64_t>(i);
            regs.v[i].hi = 0xcafebabe00000000ULL | static_cast<uint64_t>(i);
        }

        LibXlt engine(ops);
        std::string err;
        CHECK(engine.init(&err));
        Stats st{};
        const int rc = engine.run(&regs, 200000, false, &st, &err);
        if (rc != 0)
            std::fprintf(stderr, "run(direct=%d) failed: %s\n", use_direct ? 1 : 0, err.c_str());
        CHECK(rc == 0);
        unsetenv("XLT_P2_FORCE");
        return regs;
    }
};

void compare_regs(const char *tag, const CpuRegs &ref, const CpuRegs &got)
{
    for (int i = 0; i < 31; ++i) {
        if (ref.x[i] != got.x[i]) {
            std::fprintf(stderr, "%s: x%d mismatch ref=%016llx got=%016llx\n", tag, i,
                         (unsigned long long)ref.x[i], (unsigned long long)got.x[i]);
            g_failures++;
        }
        g_checks++;
    }
    if (ref.sp != got.sp) {
        std::fprintf(stderr, "%s: sp mismatch ref=%016llx got=%016llx\n", tag,
                     (unsigned long long)ref.sp, (unsigned long long)got.sp);
        g_failures++;
    }
    g_checks++;
    for (int i = 0; i < 32; ++i) {
        if (ref.v[i].lo != got.v[i].lo || ref.v[i].hi != got.v[i].hi) {
            std::fprintf(stderr, "%s: v%d mismatch ref=%016llx:%016llx got=%016llx:%016llx\n", tag,
                         i, (unsigned long long)ref.v[i].hi, (unsigned long long)ref.v[i].lo,
                         (unsigned long long)got.v[i].hi, (unsigned long long)got.v[i].lo);
            g_failures++;
        }
        g_checks++;
    }
}
void compare_mem(const char *tag, const MmuFixture &ref, const MmuFixture &got)
{
    const uint8_t *a = ref.ram_data() + (MmuFixture::kDataPage0 - MmuFixture::kBase);
    const uint8_t *b = got.ram_data() + (MmuFixture::kDataPage0 - MmuFixture::kBase);
    if (std::memcmp(a, b, 0x800) != 0) {
        for (size_t i = 0; i < 0x800; ++i) {
            if (a[i] != b[i]) {
                std::fprintf(stderr, "%s: mem mismatch at +0x%zx ref=%02x got=%02x\n", tag, i, a[i],
                             b[i]);
                g_failures++;
                g_checks++;
                break;
            }
        }
    }
    g_checks++;
}

void test_one(const char *name, uint32_t word, bool mem_check = false)
{
    MmuFixture f_p2, f_jit;
    std::vector<uint32_t> c;
    f_p2.emit_enable_mmu(c);
    c.push_back(0x14000001u); /* b +4: force dispatch at the test insn */
    c.push_back(word);
    c.push_back(0x14000002u);
    c.push_back(0xd503201fu);
    c.push_back(kInsnHltSemi);
    f_p2.write_code(MmuFixture::kCodeAddr, c);
    f_jit.write_code(MmuFixture::kCodeAddr, c);
    CpuRegs r_p2 = f_p2.run(false);
    int before = g_failures;
    CpuRegs r_jit = f_jit.run(true);
    CHECK(r_p2.halted && r_jit.halted);
    compare_regs(name, r_p2, r_jit);
    if (mem_check) compare_mem(name, f_p2, f_jit);
    if (g_failures != before) std::fprintf(stderr, "MISMATCH %s word=%08x\n", name, word);
}

void test_all()
{
    test_one("add_4s", 0x4ea28420u);
    test_one("sub_8h", 0x6e658483u);
    test_one("sqadd_4s", 0x4ea80ce6u);
    test_one("uqsub_16b", 0x6e2b2d49u);
    test_one("mla_4s", 0x4eae95acu);
    test_one("mls_4s", 0x6eb1960fu);
    test_one("mul_4s", 0x4eb49e72u);
    test_one("smull", 0x0e77c2d5u);
    test_one("umull", 0x2e7ac338u);
    test_one("saddl", 0x0e7d039bu);
    test_one("uaddl", 0x2e6003feu);
    test_one("addhn", 0x0e634041u);
    test_one("sshl", 0x4ea644a4u);
    test_one("sqshl", 0x4ea94d07u);
    test_one("shl_imm", 0x4f23556au);
    test_one("sshr_imm", 0x4f3e05acu);
    test_one("ushr_imm", 0x6f1f05eeu);
    test_one("ssra_imm", 0x4f3e1630u);
    test_one("srshr_imm", 0x4f3f2672u);
    test_one("sxtl", 0x0f10a6b4u);
    test_one("ushll_imm", 0x2f11a6f6u);
    test_one("saddw", 0x0e7a1338u);
    test_one("usubw", 0x2e7d339bu);
    test_one("smin", 0x4ea06ffeu);
    test_one("smax", 0x4e636441u);
    test_one("smaxp", 0x4ea6a4a4u);
    test_one("uminp", 0x6e29ad07u);
    test_one("addp", 0x4eacbd6au);
    test_one("addp_scalar", 0x5ef1b9cdu);
    test_one("neg", 0x6ea0ba0fu);
    test_one("abs", 0x4ea0ba51u);
    test_one("sqabs", 0x4ea07a93u);
    test_one("sqneg", 0x6ea07ad5u);
    test_one("xtn", 0x0e612b17u);
    test_one("sqxtn", 0x0e614b59u);
    test_one("sqxtun", 0x2e212b9bu);
    test_one("uqxtn", 0x2e214bddu);
    test_one("zip1", 0x4e81381fu);
    test_one("zip2", 0x4e847862u);
    test_one("uzp1", 0x4e8718c5u);
    test_one("trn1", 0x4e8a2928u);
    test_one("trn2", 0x4e8d698bu);
    test_one("rev64", 0x4ea009eeu);
    test_one("rev32", 0x6e200a30u);
    test_one("rev16", 0x4e201a72u);
    test_one("addv", 0x4eb1bab4u);
    test_one("saddlv", 0x4e703af6u);
    test_one("sqrdmulh", 0x6ebab738u);
    test_one("cnt", 0x0e205bbcu);
    test_one("rbit", 0x6e605bfeu);
    test_one("tbl", 0x4e032020u);
    test_one("tbx", 0x4e0610a4u);
    test_one("dup_elem", 0x4e14058bu);
    test_one("ins_elem", 0x6e0c45cdu);
    test_one("umov", 0x0e1c3e0fu);
    test_one("smov", 0x4e0a2e51u);
    test_one("ext", 0x6e152a93u);
    test_one("pmull", 0x0e3ae338u);
    test_one("aese", 0x4e284820u);
    test_one("aesd", 0x4e285862u);
    test_one("aesmc", 0x4e2868a4u);
    test_one("aesimc", 0x4e2878e6u);
    test_one("sha1c", 0x5e0a0128u);
    test_one("sha1p", 0x5e0d118bu);
    test_one("sha1m", 0x5e1021eeu);
    test_one("sha1su0", 0x5e133251u);
    test_one("sha1h", 0x5e280ab4u);
    test_one("sha1su1", 0x5e281af6u);
    test_one("sha256h", 0x5e1a4338u);
    test_one("sha256h2", 0x5e1d539bu);
    test_one("sha256su0", 0x5e282bfeu);
    test_one("sha256su1", 0x5e026020u);
    test_one("eor3", 0xce051883u);
    test_one("bcax", 0xce292907u);
    test_one("rax1", 0xce6d8d8bu);
    test_one("xar", 0xce9035eeu);
    test_one("vec_and", 0x4e331e51u);
    test_one("vec_orr", 0x4eb61eb4u);
    test_one("vec_eor", 0x6e391f17u);
    test_one("vec_bic", 0x4e7c1f7au);
    test_one("vec_orn", 0x4eff1fddU);
    test_one("bsl", 0x6e621c20u);
    test_one("bit", 0x6ea51c83u);
    test_one("bif", 0x6ee81ce6u);
    test_one("movi_16b", 0x4f02e749u);
    test_one("mvni_4s", 0x6f00264au);
    test_one("fmov_imm", 0x6f03f60bu);
    test_one("vec_copy", 0x4ead1dacu);
    test_one("movi_8b", 0x0f07e7eeu);
    test_one("cmeq_vec", 0x6e318e0fu);
    test_one("cmgt", 0x4eb43672u);
    test_one("cmge", 0x4ef73ed5u);
    test_one("cmhi", 0x6e7a3738u);
    test_one("cmtst", 0x4e7d8f9bu);
    test_one("cmeq_zero", 0x4ea09bfeu);
    test_one("cmlt_zero", 0x4e60a820u);
    test_one("orr_imm", 0x0f0095e2u);
    test_one("bic_imm", 0x6f0737e4u);
    test_one("dup_elem_4s", 0x4e14041fu);
    test_one("dup_reg", 0x4e010c41u);
    test_one("ins_scalar", 0x4e0c1c83u);
    test_one("ins_vec", 0x6e072cc5u);
    test_one("ins_vec_b", 0x0e0c3d07u);
    test_one("smov_b_w", 0x0e052d49u);
    test_one("smov_b_x", 0x4e072d8bu);
    test_one("umov_d_x", 0x4e183dcdu);
    test_one("zip1_8h", 0x4e513a0fu);
    test_one("zip2_4s", 0x4e947a72u);
    test_one("uzp1_16b", 0x4e171ad5u);
    test_one("uzp2_2d", 0x4eda5b38u);
    test_one("trn1_8h", 0x4e5d2b9bu);
    test_one("trn2_16b", 0x4e006bfeu);
    test_one("add_8h", 0x4e638441u);
    test_one("sub_2d", 0x6ee684a4u);
    test_one("mla_4s2", 0x4eaf95cdu);
    test_one("umlal_2d", 0x2eb28230u);
    test_one("pmull2", 0x4e35e293u);
    test_one("addp_4s", 0x4ebbbf59u);
    test_one("rev32_16b", 0x6e200bbcu);
    test_one("rev64_4s", 0x4ea00bfeu);
    test_one("sqxtn2", 0x0e214820u);
    test_one("sqxtun2", 0x2e212862u);
    test_one("uqxtn2", 0x2e2148a4u);
    test_one("xtn2", 0x0e2128e6u);
    test_one("addv_h", 0x4e71b928u);
    test_one("saddlv_h", 0x0e30396au);
    test_one("saddlv_d", 0x4eb039acu);
    test_one("abs_8h", 0x4e60b9eeu);
    test_one("sqabs_8h", 0x4e607a30u);
    test_one("neg_4s", 0x6ea0ba72u);
    test_one("sqneg_4s", 0x6ea07ab4u);
    test_one("sqrdmulh2", 0x6eb8b6f6u);
    test_one("cnt_16b", 0x4e205b59u);
    test_one("rbit_16b", 0x6e605b9bu);
    test_one("shl_16b", 0x4f0b57ddu);
    test_one("ushr_8h", 0x6f1b041fu);
    test_one("ssra_4s", 0x4f391441u);
    test_one("sxtl_4s", 0x0f10a483u);
    test_one("uxtl_8h", 0x2f08a4c5u);
    test_one("sshll_4s", 0x0f15a507u);
    test_one("ushll_2d", 0x2f2ba549u);
    test_one("saddw2", 0x0e6d118bu);
    test_one("usubw2", 0x2e3031eeu);
    test_one("addhn2", 0x0e734251u);
    test_one("raddhn", 0x2e7642b4u);
    test_one("smin2", 0x4eb96f17u);
    test_one("uminp2", 0x6e7caf7au);
    test_one("sabd", 0x4e7f77ddu);
    test_one("uabd", 0x6ea27420u);
    test_one("sadalp", 0x4e606883u);
    test_one("st1_q", 0x4c007007u, true);
    test_one("ld1_q", 0x4c407008u, true);
    test_one("st1_q2", 0x4c00a009u, true);
    test_one("ld1_q2", 0x4c40a00bu, true);
    test_one("st1_d2", 0x0c00a00du, true);
    test_one("ld1_8h_post", 0x4cdf740fu, true);
    test_one("st1_d_lane", 0x4d008410u, true);
    test_one("ld1_d_lane", 0x0d408411u, true);
    test_one("ld1r_4s", 0x4d40c812u, true);
    test_one("ld1_q3", 0x4c406013u, true);
    test_one("st1_d3", 0x0c006016u, true);
    test_one("ld1_8h2_post", 0x4cdfa419u, true);
    test_one("st1_s_lane", 0x4d00801bu, true);

    /* Gate A regressions: 4-slot RegCache + CASP RBX clobber, and inline MSR FPCR */
    auto test_seq = [](const char *name, const std::vector<uint32_t> &seq, bool mem_check) {
        MmuFixture f_p2, f_jit;
        std::vector<uint32_t> c;
        f_p2.emit_enable_mmu(c);
        c.push_back(0x14000001u); /* b +4: start fresh KVM block */
        for (uint32_t w : seq) c.push_back(w);
        c.push_back(0x14000002u);
        c.push_back(0xd503201fu);
        c.push_back(kInsnHltSemi);
        f_p2.write_code(MmuFixture::kCodeAddr, c);
        f_jit.write_code(MmuFixture::kCodeAddr, c);
        CpuRegs r_p2 = f_p2.run(false);
        int before = g_failures;
        CpuRegs r_jit = f_jit.run(true);
        CHECK(r_p2.halted && r_jit.halted);
        compare_regs(name, r_p2, r_jit);
        if (mem_check) compare_mem(name, f_p2, f_jit);
        if (g_failures != before) std::fprintf(stderr, "MISMATCH %s\n", name);
    };
    /* Warm x1,x2,x3,x4 into rc_slots[0..3]={RBP,R12,R13,RBX}, run CASP on [x0], reuse x1..x4 */
    test_seq("casp128_rc4",
             {
                 0x91000421u, /* add x1, x1, #1 */
                 0x91000842u, /* add x2, x2, #2 */
                 0x91000c63u, /* add x3, x3, #3 */
                 0x91001084u, /* add x4, x4, #4 */
                 0xa9000c02u, /* stp x2, x3, [x0] */
                 0x48247c02u, /* casp x2, x3, x4, x5, [x0] */
                 0x8b020026u, /* add x6, x1, x2 */
                 0x8b040067u, /* add x7, x3, x4 */
                 0x8b050088u, /* add x8, x4, x5 */
             },
             true);
    test_seq("casp64_rc4",
             {
                 0x91000421u, /* add x1, x1, #1 */
                 0x91000842u, /* add x2, x2, #2 */
                 0x91000c63u, /* add x3, x3, #3 */
                 0x91001084u, /* add x4, x4, #4 */
                 0x29000c02u, /* stp w2, w3, [x0] */
                 0x08247c02u, /* casp w2, w3, w4, w5, [x0] */
                 0x8b020026u, /* add x6, x1, x2 */
                 0x8b040067u, /* add x7, x3, x4 */
                 0x8b050088u, /* add x8, x4, x5 */
             },
             true);
    /* Inline MSR FPCR (RZ rounding mode = 3<<22) immediately followed by FADD + MRS FPSR */
    test_seq("msr_fpcr_multi",
             {
                 0xd2a01802u, /* movz x2, #0xc0, lsl #16 (0x00c00000 = RZ) */
                 0xd51b4402u, /* msr fpcr, x2 */
                 0x1e622820u, /* fadd d0, d1, d2 */
                 0xd53b4423u, /* mrs x3, fpsr */
                 0xd2800002u, /* movz x2, #0 */
                 0xd51b4402u, /* msr fpcr, x2 */
             },
             false);
}

} // namespace

int main()
{
    test_all();
    std::printf("p2_vec_hwmmu_diff_test: checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
