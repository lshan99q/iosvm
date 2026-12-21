// SPDX-License-Identifier: MIT
/*
 * p2_ldp_q_test.cpp — 128-bit ldp/stp (vector pair) test.
 *
 * The engine's kLdp/kStp used the scalar GPR path, so `ldp qN,qM` / `stp qN,qM`
 * (corecrypto's 16-byte copies and compares use them) were silently dropped.  These cases
 * pin the vector-pair semantics through the interpreter and the JIT: the two 16-byte operands,
 * the writeback forms, and the swapped-register store.
 */
#include "libxlt.h"
#include "p2.h"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace xlt;
namespace {

constexpr uint64_t KB = 0x100000000ull;
constexpr size_t KS = 1u << 20;
constexpr uint64_t KC = KB + 0x1000;   /* code */
constexpr uint64_t DATA = KB + 0x8000; /* data */

int g_fail = 0;
#define CHECK(c)                                                                                   \
    do {                                                                                           \
        if (!(c)) {                                                                                \
            std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c);                                   \
            ++g_fail;                                                                              \
        }                                                                                          \
    } while (0)

std::vector<uint8_t> g_ram;
uint64_t rd(void *, uint64_t addr, unsigned n)
{
    uint64_t v = 0;
    if (addr < KB || addr - KB + n > KS)
        return 0;
    for (unsigned i = 0; i < n; ++i)
        v |= (uint64_t)g_ram[(addr - KB) + i] << (8 * i);
    return v;
}
void wr(void *, uint64_t addr, uint64_t v, unsigned n)
{
    if (addr < KB || addr - KB + n > KS)
        return;
    for (unsigned i = 0; i < n; ++i)
        g_ram[(addr - KB) + i] = (uint8_t)(v >> (8 * i));
}

struct Out {
    uint64_t v[2][2];
    uint64_t x[5];
};

/* Runs `code` (terminated by the caller) at KC with x2=[DATA], x3=[DATA+0x100], x4=[DATA+0x200]
 * and returns the vector registers 0/1 and x2..x4. */
Out run(const uint32_t *code, unsigned n, const std::vector<uint8_t> &data)
{
    g_ram.assign(KS, 0);
    std::memcpy(g_ram.data() + (DATA - KB), data.data(), data.size());
    std::memcpy(g_ram.data() + (KC - KB), code, n * 4);

    HostOps ops{};
    ops.ram = g_ram.data();
    ops.ram_base = KB;
    ops.ram_size = KS;
    ops.read_mem = rd;
    ops.write_mem = wr;
    CpuRegs regs{};
    regs.pc = KC;
    regs.x[2] = DATA;
    regs.x[3] = DATA + 0x100;
    regs.x[4] = DATA + 0x200;
    P2Engine e(&ops, &regs);
    e.activate();
    e.set_slice_mode(true);
    std::string err;
    uint64_t steps = 0;
    (void)e.run(n, &steps, &err);
    Out o{};
    o.v[0][0] = regs.v[0].lo;
    o.v[0][1] = regs.v[0].hi;
    o.v[1][0] = regs.v[1].lo;
    o.v[1][1] = regs.v[1].hi;
    for (int i = 2; i <= 4; ++i)
        o.x[i] = regs.x[i];
    return o;
}

uint64_t get64(unsigned off)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i)
        v |= (uint64_t)g_ram[off + i] << (8 * i);
    return v;
}

std::vector<uint8_t> pattern()
{
    std::vector<uint8_t> m(0x300);
    for (unsigned i = 0; i < m.size(); ++i)
        m[i] = (uint8_t)(i * 3u + 1u);
    return m;
}

void case_pair(bool slice)
{
    /* ldp q0,q1,[x2]; stp q0,q1,[x3]; b . - the stored bytes must equal the loaded bytes. */
    static const uint32_t code[] = {0xAD400440u, 0xAD000460u, 0x14000000u};
    const std::vector<uint8_t> m = pattern();
    const Out o = run(code, 3, m);
    CHECK(get64(0x8100) == get64(0x8000));
    CHECK(get64(0x8108) == get64(0x8008));
    CHECK(get64(0x8110) == get64(0x8010));
    CHECK(get64(0x8118) == get64(0x8018));
    CHECK(o.x[2] == DATA);
    (void)slice;
}

void case_swap()
{
    /* ldp q0,q1,[x2]; stp q1,q0,[x3]; b . */
    static const uint32_t code[] = {0xAD400440u, 0xAD000061u, 0x14000000u};
    const std::vector<uint8_t> m = pattern();
    const Out o = run(code, 3, m);
    CHECK(get64(0x8100) == get64(0x8010));
    CHECK(get64(0x8110) == get64(0x8000));
    CHECK(o.x[3] == DATA + 0x100);
}

void case_post_index()
{
    /* ldp q0,q1,[x4],#32; b . - post-index advances x4 by 32. */
    static const uint32_t code[] = {0xACC10480u, 0xAD000460u, 0x14000000u};
    const std::vector<uint8_t> m = pattern();
    const Out o = run(code, 3, m);
    CHECK(o.x[4] == DATA + 0x200 + 32);
    CHECK(get64(0x8100) == get64(0x8000 + 0x200));
    CHECK(get64(0x8110) == get64(0x8000 + 0x210));
}

void case_pre_index()
{
    /* ldp q0,q1,[x4,#32]!; b . - pre-index writes x4 = x4 + 32 first. */
    static const uint32_t code[] = {0xADC10480u, 0xAD000460u, 0x14000000u};
    const std::vector<uint8_t> m = pattern();
    const Out o = run(code, 3, m);
    CHECK(o.x[4] == DATA + 0x200 + 32);
    CHECK(get64(0x8100) == get64(0x8000 + 0x220));
    CHECK(get64(0x8110) == get64(0x8000 + 0x230));
}

void case_same_reg_stp()
{
    /* ldr q0, [x2]; stp q0, q0, [x3]; b . — storing the same Q register twice must write 32 bytes. */
    static const uint32_t code[] = {0x3dc00040u, 0xad000060u, 0x14000000u};
    const std::vector<uint8_t> m = pattern();
    (void)run(code, 3, m);
    CHECK(get64(0x8100) == get64(0x8000));
    CHECK(get64(0x8108) == get64(0x8008));
    CHECK(get64(0x8110) == get64(0x8000));
    CHECK(get64(0x8118) == get64(0x8008));
}

void check_store_fault(const char *label, uint32_t store_insn, uint64_t init_x0,
                       uint64_t expected_far)
{
    constexpr uint64_t VEC = KB + 0x4000;
    g_ram.assign(KS, 0);
    /* Code at KC:
     *   msr vbar_el1, x10   (0xd518c00a)
     *   <store_insn>        (at KC + 4 — must fault and jump to VEC + 0x200)
     *   mov x14, #1         (0xd280002e — sentinel: must NEVER execute)
     *   b .                 (0x14000000)
     */
    const uint32_t code[] = {0xd518c00au, store_insn, 0xd280002eu, 0x14000000u};
    std::memcpy(g_ram.data() + (KC - KB), code, sizeof(code));
    /* Sync EL1h handler at VEC + 0x200:
     *   mrs x11, elr_el1    (0xd538402b)
     *   mrs x12, esr_el1    (0xd538520c)
     *   mrs x13, far_el1    (0xd538600d)
     *   b .                 (0x14000000)
     */
    const uint32_t handler[] = {0xd538402bu, 0xd538520cu, 0xd538600du, 0x14000000u};
    std::memcpy(g_ram.data() + (VEC + 0x200 - KB), handler, sizeof(handler));

    HostOps ops{};
    ops.ram = g_ram.data();
    ops.ram_base = KB;
    ops.ram_size = KS;
    ops.read_mem = rd;
    ops.write_mem = wr;
    CpuRegs regs{};
    regs.pc = KC;
    regs.x[0] = init_x0;
    regs.x[10] = VEC;
    regs.x[14] = 0;
    regs.v[2].lo = 0x1122334455667788ull;
    regs.v[2].hi = 0x99aabbccddeeff00ull;
    regs.v[3].lo = 0x0102030405060708ull;
    regs.v[3].hi = 0x090a0b0c0d0e0f10ull;
    P2Engine e(&ops, &regs);
    e.activate();
    e.set_slice_mode(true);
    std::string err;
    uint64_t steps = 0;
    (void)e.run(12, &steps, &err);
    if (regs.pc != VEC + 0x200 + 12 || regs.x[14] != 0 || regs.x[11] != KC + 4 ||
        (regs.x[12] >> 26) != 0x25u || regs.x[13] != expected_far || regs.x[0] != init_x0) {
        std::fprintf(stderr,
                     "FAIL %s: pc=%llx elr=%llx ec=%llx far=%llx x0=%llx x14=%llx\n", label,
                     (unsigned long long)regs.pc, (unsigned long long)regs.x[11],
                     (unsigned long long)(regs.x[12] >> 26), (unsigned long long)regs.x[13],
                     (unsigned long long)regs.x[0], (unsigned long long)regs.x[14]);
        ++g_fail;
    }
}

void case_store_fault_redirect()
{
    constexpr uint64_t kUnmapped = 0x20000000ull;
    /* stp q2, q3, [x0] (exact t178h faulting opcode) */
    check_store_fault("stp_q_unmapped", 0xad000c02u, kUnmapped, kUnmapped);
    /* stp q2, q3, [x0], #32 (post-index must not write back on fault) */
    check_store_fault("stp_q_post_unmapped", 0xac810c02u, kUnmapped, kUnmapped);
    /* stp q2, q3, [x0], #32 faulting on second 16-byte register */
    check_store_fault("stp_q_second_half", 0xac810c02u, KB + KS - 16, KB + KS);
    /* str q2, [x0], #16 (single vector store with writeback) */
    check_store_fault("str_q_post_unmapped", 0x3c810402u, kUnmapped, kUnmapped);
    /* stp x2, x3, [x0], #16 faulting on second 8-byte scalar register */
    check_store_fault("stp_x_second_half", 0xa8810c02u, KB + KS - 8, KB + KS);
    /* dc zva, x0 (kStzero) */
    check_store_fault("dc_zva_unmapped", 0xd50b7420u, kUnmapped, kUnmapped);
}

} // namespace

int main()
{
    case_pair(false);
    case_swap();
    case_post_index();
    case_pre_index();
    case_same_reg_stp();
    case_store_fault_redirect();
    std::fprintf(stderr, "p2_ldp_q_test: %d failures\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
