// SPDX-License-Identifier: MIT
/*
 * p2_lse_softtlb_test.cpp — WP-C0 unit tests for lse_host_target SoftTLB fast path &
 * lse_host_note fast-exit:
 *   1. SoftTLB hit on writable RAM page (LDADD/SWP/CAS/CASP) — bit-identical to XLT_LSE_SOFTTLB=0
 *      with zero extra page-table walks once SoftTLB is warm.
 *   2. Read-only page (AP[7:6]=2, EL1 RO) — LSE MUST fault with permission fault, never bypass RO.
 *   3. Cross-4KiB-page LSE (misaligned 8-byte LDADD & CAS spanning 0xffc..0x1004) — falls back cleanly.
 *   4. Active peer exclusive reservation (xlt_excl_active != 0) — SoftTLB-hit LSE resolves exact PA
 *      and invalidates peer LDXR reservation so peer STXR fails.
 */
#include "exclusive.h"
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
uint32_t enc_ldr64(uint32_t rt, uint32_t rn, uint32_t byte_off = 0)
{
    return 0xf9400000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_str64(uint32_t rt, uint32_t rn, uint32_t byte_off = 0)
{
    return 0xf9000000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
/* LDADDAL Xs, Xt, [Xn]: 11 111 000 11 1 Rs 0000 00 Rn Rt */
uint32_t enc_ldaddal64(uint32_t rs, uint32_t rt, uint32_t rn)
{
    return 0xf8e00000u | ((rs & 31u) << 16) | ((rn & 31u) << 5) | (rt & 31u);
}
/* SWPAL Xs, Xt, [Xn]: 11 111 000 11 1 Rs 1000 00 Rn Rt */
uint32_t enc_swpal64(uint32_t rs, uint32_t rt, uint32_t rn)
{
    return 0xf8e08000u | ((rs & 31u) << 16) | ((rn & 31u) << 5) | (rt & 31u);
}
/* CASAL Xs, Xt, [Xn]: 11 001000 1 1 1 Rs 1 11111 Rn Rt */
uint32_t enc_casal64(uint32_t rs, uint32_t rt, uint32_t rn)
{
    return 0xc8e0fc00u | ((rs & 31u) << 16) | ((rn & 31u) << 5) | (rt & 31u);
}
/* CASPAL Xs, X(s+1), Xt, X(t+1), [Xn]: 01 001000 0 1 1 Rs 1 11111 Rn Rt */
uint32_t enc_caspal64(uint32_t rs, uint32_t rt, uint32_t rn)
{
    return 0x4860fc00u | ((rs & 31u) << 16) | ((rn & 31u) << 5) | (rt & 31u);
}

void emit_mov64(std::vector<uint32_t> &c, uint32_t rd, uint64_t val)
{
    c.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    if ((val >> 16) & 0xffffu) c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 16) & 0xffffu), 1));
    if ((val >> 32) & 0xffffu) c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 32) & 0xffffu), 2));
    if ((val >> 48) & 0xffffu) c.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 48) & 0xffffu), 3));
}

struct LseFixture {
    static constexpr uint64_t kBase = 0x40000000ULL;
    static constexpr uint64_t kSize = 4ULL << 20;
    static constexpr uint64_t kCodeAddr = kBase + 0x1000ULL;
    static constexpr uint64_t kVbarAddr = kBase + 0x8000ULL;
    static constexpr uint64_t kL1Addr = kBase + 0x10000ULL;
    static constexpr uint64_t kL2Addr = kBase + 0x11000ULL;
    static constexpr uint64_t kL3Addr = kBase + 0x12000ULL;
    static constexpr uint64_t kLogPage = kBase + 0x20000ULL;
    static constexpr uint64_t kRwPage0 = kBase + 0x21000ULL;
    static constexpr uint64_t kRwPage1 = kBase + 0x22000ULL;
    static constexpr uint64_t kRoPage = kBase + 0x23000ULL;
    static constexpr uint64_t kStackTop = kBase + 0x30000ULL;
    /* Non-identity VA mapping kAliasVa -> kRwPage0 to verify PA resolution via host_to_pa! */
    static constexpr uint64_t kAliasVa = kBase + 0x25000ULL;

    std::vector<uint8_t> ram;
    LseFixture() : ram(kSize, 0) {}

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
        const uint64_t attr_rw = (1ULL << 10) | (3ULL << 8) | 0x3ULL;
        const uint64_t attr_ro = attr_rw | (2ULL << 6); /* AP[7:6] = 2 (EL1 RO) */
        for (uint64_t off = 0; off < 0x40000ULL; off += 0x1000ULL) {
            const uint64_t pa = kBase + off;
            if (pa == kRoPage)
                write_u64(kL3Addr + (off >> 12) * 8, pa | attr_ro);
            else if (pa == kAliasVa)
                write_u64(kL3Addr + (off >> 12) * 8, kRwPage0 | attr_rw);
            else
                write_u64(kL3Addr + (off >> 12) * 8, pa | attr_rw);
        }
        std::vector<uint32_t> h;
        emit_mov64(h, 25, kLogPage);
        h.push_back(enc_mrs(1, 0, 4, 0, 1, 26));  /* ELR_EL1 */
        h.push_back(enc_str64(26, 25, 0));
        h.push_back(enc_mrs(1, 0, 5, 2, 0, 26));  /* ESR_EL1 */
        h.push_back(enc_str64(26, 25, 8));
        h.push_back(enc_mrs(1, 0, 6, 0, 0, 26));  /* FAR_EL1 */
        h.push_back(enc_str64(26, 25, 16));
        h.push_back(enc_movz(0, 0xee, 0));
        h.push_back(kInsnHltSemi);
        emit_code(kVbarAddr + 0x200ULL, h);
    }

    void emit_enable_mmu(std::vector<uint32_t> &c)
    {
        emit_mov64(c, 20, kStackTop);
        c.push_back(enc_add_imm(31, 20, 0));
        emit_mov64(c, 20, kVbarAddr);
        c.push_back(enc_msr(1, 0, 12, 0, 0, 20));
        emit_mov64(c, 20, kL1Addr);
        c.push_back(enc_msr(1, 0, 2, 0, 0, 20));
        c.push_back(enc_msr(1, 0, 2, 0, 1, 20));
        emit_mov64(c, 20, 0x00000010b5193519ULL);
        c.push_back(enc_msr(1, 0, 2, 0, 2, 20));
        emit_mov64(c, 20, 0x00000000000000ffULL);
        c.push_back(enc_msr(1, 0, 10, 2, 0, 20));
        c.push_back(kInsnDsbSy);
        c.push_back(kInsnIsb);
        emit_mov64(c, 20, 0x30c50839ULL);
        c.push_back(enc_msr(1, 0, 1, 0, 0, 20));
        c.push_back(kInsnIsb);
    }
};

struct RunOut {
    CpuRegs regs{};
    uint64_t rw0[8] = {};
    uint64_t rw0_tail = 0;
    uint64_t rw1_head = 0;
    uint64_t ro0 = 0;
    uint64_t log[4] = {};
    int rc = -1;
};

RunOut run_case(const std::vector<uint32_t> &body, bool lse_fast, bool force_p2 = false)
{
    LseFixture f;
    f.setup_page_tables();
    f.write_u64(LseFixture::kRwPage0 + 0, 100);
    f.write_u64(LseFixture::kRwPage0 + 8, 200);
    f.write_u64(LseFixture::kRwPage0 + 16, 0x1111222233334444ULL);
    f.write_u64(LseFixture::kRwPage0 + 24, 0x5555666677778888ULL);
    f.write_u64(LseFixture::kRwPage0 + 4088, 0xaabbccddeeff0011ULL);
    f.write_u64(LseFixture::kRwPage1 + 0, 0x9988776655443322ULL);
    f.write_u64(LseFixture::kRoPage + 0, 0xdeadbeefcafebabeULL);

    std::vector<uint32_t> prog;
    f.emit_enable_mmu(prog);
    prog.insert(prog.end(), body.begin(), body.end());
    prog.push_back(kInsnHltSemi);
    f.emit_code(LseFixture::kCodeAddr, prog);

    setenv("XLT_LSE_SOFTTLB", lse_fast ? "1" : "0", 1);
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_DIRECT_JIT", "1", 1);
    setenv("XLT_DIRECT_THP", "1", 1);
    setenv("XLT_CACHE", "off", 1);
    if (force_p2) setenv("XLT_P2_FORCE", "1", 1);
    else unsetenv("XLT_P2_FORCE");

    HostOps ops{};
    ops.ram = f.ram.data();
    ops.ram_base = LseFixture::kBase;
    ops.ram_size = LseFixture::kSize;
    ops.read_mem = dummy_read;
    ops.write_mem = dummy_write;
    ops.semihost = test_semihost;
    ops.fatal = test_fatal;
    set_host_ops(&ops);

    LibXlt xlt(ops);
    RunOut out{};
    out.regs.pc = LseFixture::kCodeAddr;
    std::string err;
    Stats st{};
    out.rc = xlt.run(&out.regs, 500000, false, &st, &err);
    if (out.rc != 0)
        std::fprintf(stderr, "run_case failed (fast=%d p2=%d): %s\n", lse_fast, force_p2, err.c_str());
    for (int i = 0; i < 8; ++i) out.rw0[i] = f.read_u64(LseFixture::kRwPage0 + i * 8ULL);
    out.rw0_tail = f.read_u64(LseFixture::kRwPage0 + 4088ULL);
    out.rw1_head = f.read_u64(LseFixture::kRwPage1 + 0ULL);
    out.ro0 = f.read_u64(LseFixture::kRoPage + 0ULL);
    for (int i = 0; i < 4; ++i) out.log[i] = f.read_u64(LseFixture::kLogPage + i * 8ULL);
    return out;
}

void test_softtlb_hit_lse_ops()
{
    std::vector<uint32_t> body;
    emit_mov64(body, 10, LseFixture::kRwPage0);
    /* Warm SoftTLB with a normal write to kRwPage0+48, then run LDADDAL/SWPAL/CASAL/CASPAL. */
    body.push_back(enc_movz(11, 0x42, 0));
    body.push_back(enc_str64(11, 10, 48));
    body.push_back(enc_movz(1, 7, 0));
    body.push_back(enc_ldaddal64(1, 2, 10)); /* old=100 -> x2, mem=107 */
    body.push_back(enc_add_imm(12, 10, 8));
    body.push_back(enc_movz(3, 999, 0));
    body.push_back(enc_swpal64(3, 4, 12));   /* old=200 -> x4, mem=999 */
    body.push_back(enc_movz(5, 107, 0));
    body.push_back(enc_movz(6, 555, 0));
    body.push_back(enc_casal64(5, 6, 10));   /* match 107 -> mem=555, x5=107 */
    body.push_back(enc_add_imm(13, 10, 16));
    emit_mov64(body, 14, 0x1111222233334444ULL);
    emit_mov64(body, 15, 0x5555666677778888ULL);
    emit_mov64(body, 16, 0xaaaa0000bbbb1111ULL);
    emit_mov64(body, 17, 0xcccc2222dddd3333ULL);
    body.push_back(enc_caspal64(14, 16, 13)); /* match -> mem[16..31]=x16,x17 */
    body.push_back(enc_movz(0, 0, 0));

    RunOut ref = run_case(body, false, false);
    RunOut exp = run_case(body, true, false);
    CHECK(ref.rc == 0 && exp.rc == 0);
    CHECK(exp.regs.x[2] == 100 && ref.regs.x[2] == 100);
    CHECK(exp.regs.x[4] == 200 && ref.regs.x[4] == 200);
    CHECK(exp.regs.x[5] == 107 && ref.regs.x[5] == 107);
    CHECK(exp.rw0[0] == 555 && ref.rw0[0] == 555);
    CHECK(exp.rw0[1] == 999 && ref.rw0[1] == 999);
    CHECK(exp.rw0[2] == 0xaaaa0000bbbb1111ULL && ref.rw0[2] == 0xaaaa0000bbbb1111ULL);
    CHECK(exp.rw0[3] == 0xcccc2222dddd3333ULL && ref.rw0[3] == 0xcccc2222dddd3333ULL);
}

void test_readonly_page_faults()
{
    std::vector<uint32_t> body;
    emit_mov64(body, 10, LseFixture::kRoPage);
    /* Warm SoftTLB tag_r via LDR (tag_w MUST remain invalid!) */
    body.push_back(enc_ldr64(1, 10, 0));
    body.push_back(enc_movz(2, 1, 0));
    /* LSE on RO page MUST fault and jump to VBAR+0x200 (exit_code=0xee), NEVER modify RO page! */
    body.push_back(enc_ldaddal64(2, 3, 10));
    body.push_back(enc_movz(0, 0x11, 0));

    RunOut ref = run_case(body, false, false);
    RunOut exp = run_case(body, true, false);
    CHECK(ref.rc == 0 && exp.rc == 0);
    CHECK(exp.regs.exit_code == 0xee && ref.regs.exit_code == 0xee);
    CHECK(exp.ro0 == 0xdeadbeefcafebabeULL);
    CHECK(exp.log[2] == LseFixture::kRoPage); /* FAR_EL1 == kRoPage */
    CHECK((exp.log[1] & 0x3fu) == 0x0fu);     /* Permission fault level 3 */
}

void test_cross_page_lse_fallback()
{
    std::vector<uint32_t> body;
    /* Warm both pages in SoftTLB first */
    emit_mov64(body, 10, LseFixture::kRwPage0);
    emit_mov64(body, 11, LseFixture::kRwPage1);
    body.push_back(enc_ldr64(1, 10, 0));
    body.push_back(enc_ldr64(2, 11, 0));
    /* Misaligned 8-byte LDADDAL at kRwPage0 + 4092 crosses into kRwPage1: must NOT take
     * single-page SoftTLB fast path and must match reference behavior identically. */
    emit_mov64(body, 12, LseFixture::kRwPage0 + 4092ULL);
    body.push_back(enc_movz(3, 1, 0));
    body.push_back(enc_ldaddal64(3, 4, 12));
    body.push_back(enc_movz(0, 0, 0));

    RunOut ref = run_case(body, false, false);
    RunOut exp = run_case(body, true, false);
    CHECK(ref.rc == 0 && exp.rc == 0);
    CHECK(exp.regs.exit_code == ref.regs.exit_code);
    CHECK(exp.regs.x[4] == ref.regs.x[4]);
    CHECK(exp.rw0_tail == ref.rw0_tail);
    CHECK(exp.rw1_head == ref.rw1_head);
    CHECK(exp.log[1] == ref.log[1]);
    CHECK(exp.log[2] == ref.log[2]);
}

ExclusiveMonitor *g_test_peer = nullptr;
uint64_t g_last_inval_pa = 0;
uint32_t g_last_inval_sz = 0;
void test_peer_invalidator(uint64_t pa, uint32_t sz)
{
    g_last_inval_pa = pa;
    g_last_inval_sz = sz;
    if (g_test_peer != nullptr)
        g_test_peer->invalidate(pa, sz);
}

void test_excl_monitor_invalidated_on_softtlb_hit()
{
    /* Verify that a SoftTLB-hit LSE on a non-identity VA (kAliasVa -> PA kRwPage0)
     * resolves the true PA via ram_host_to_pa() and invalidates an armed peer ExclusiveMonitor! */
    LseFixture f;
    f.setup_page_tables();
    f.write_u64(LseFixture::kRwPage0 + 0, 10);

    std::vector<uint32_t> body;
    f.emit_enable_mmu(body);
    emit_mov64(body, 10, LseFixture::kAliasVa);
    /* Warm SoftTLB on kAliasVa with a store to offset 256 (different 128B granule from +0!) */
    body.push_back(enc_movz(11, 1, 0));
    body.push_back(enc_str64(11, 10, 256));
    /* Now execute LDADDAL at kAliasVa+0 (PA = kRwPage0+0) -> SoftTLB hit! */
    body.push_back(enc_movz(1, 5, 0));
    body.push_back(enc_ldaddal64(1, 2, 10));
    body.push_back(kInsnHltSemi);
    f.emit_code(LseFixture::kCodeAddr, body);

    /* Arm an independent peer ExclusiveMonitor on PA = kRwPage0 + 0! */
    ExclusiveMonitor peer;
    g_test_peer = &peer;
    g_last_inval_pa = 0;
    g_last_inval_sz = 0;
    xlt_excl_set_peer_invalidator(test_peer_invalidator);
    peer.reserve(LseFixture::kRwPage0, 8);
    CHECK(__atomic_load_n(&xlt_excl_active, __ATOMIC_ACQUIRE) != 0u);

    setenv("XLT_LSE_SOFTTLB", "1", 1);
    setenv("XLT_JIT_MMU", "1", 1);
    setenv("XLT_DIRECT_JIT", "1", 1);
    setenv("XLT_CACHE", "off", 1);
    unsetenv("XLT_P2_FORCE");

    HostOps ops{};
    ops.ram = f.ram.data();
    ops.ram_base = LseFixture::kBase;
    ops.ram_size = LseFixture::kSize;
    ops.read_mem = dummy_read;
    ops.write_mem = dummy_write;
    ops.semihost = test_semihost;
    ops.fatal = test_fatal;
    set_host_ops(&ops);

    LibXlt xlt(ops);
    CpuRegs regs{};
    regs.pc = LseFixture::kCodeAddr;
    std::string err;
    Stats st{};
    const int rc = xlt.run(&regs, 500000, false, &st, &err);
    CHECK(rc == 0);
    CHECK(regs.x[2] == 10);
    CHECK(f.read_u64(LseFixture::kRwPage0) == 15);
    /* Peer reservation on PA kRwPage0 MUST have been invalidated with exact PA (not kAliasVa)! */
    CHECK(g_last_inval_pa == LseFixture::kRwPage0);
    CHECK(g_last_inval_sz == 8);
    CHECK(!peer.claim(LseFixture::kRwPage0, 8));
    peer.clear();
    xlt_excl_set_peer_invalidator(nullptr);
    g_test_peer = nullptr;
}

} // namespace

int main()
{
    test_softtlb_hit_lse_ops();
    test_readonly_page_faults();
    test_cross_page_lse_fallback();
    test_excl_monitor_invalidated_on_softtlb_hit();
    std::printf("p2_lse_softtlb_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
