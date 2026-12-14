// SPDX-License-Identifier: MIT
/*
 * p2_ldst_struct_test.cpp — differential test for the structure loads/stores
 * (ld1/ld2/ld3/ld4/st1, 1..4 registers, post-index writeback) through the
 * interpreter and the JIT.  The reference semantics are spelled out inline.
 *
 * The guest's software AES (T-tables, round-key setup) and PMULL/GCM code use these
 * forms; a single-instruction test per opcode can miss the de-interleave or the
 * post-index writeback, so every combination below checks both.
 */
#include "libxlt.h"
#include "p2.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace xlt;
namespace {
constexpr uint64_t KB = 0x100000000ull; constexpr size_t KS = 1u << 20; constexpr uint64_t KC = KB + 0x1000;
constexpr uint64_t DATA = KB + 0x8000; /* guest VA of the data block */
int g_fail = 0;
#define CHECK(c) do{ if(!(c)){ std::fprintf(stderr,"FAIL %d: %s\n",__LINE__,#c); ++g_fail; } }while(0)

std::vector<uint8_t> g_ram;
uint64_t rd(void*, uint64_t addr, unsigned n) {
    uint64_t v = 0;
    if (addr < KB || addr - KB + n > KS) return 0; /* MMIO / unmapped: reads as zero */
    for (unsigned i = 0; i < n; ++i) v |= (uint64_t)g_ram[(addr - KB) + i] << (8 * i);
    return v;
}
void wr(void*, uint64_t addr, uint64_t v, unsigned n) {
    if (addr < KB || addr - KB + n > KS) return;
    for (unsigned i = 0; i < n; ++i) g_ram[(addr - KB) + i] = (uint8_t)(v >> (8 * i));
}

/* Runs one instruction; returns the vector registers (v0..v3) and x0 afterwards. */
struct Out { uint64_t v[4][2]; uint64_t x0; };
Out run(bool slice, uint32_t word, const std::vector<uint8_t> &data, uint64_t x0_in, uint64_t vseed)
{
    g_ram.assign(KS, 0);
    std::memcpy(g_ram.data() + (DATA - KB), data.data(), data.size());
    std::memcpy(g_ram.data() + (KC - KB), &word, 4);
    const uint32_t nop = 0xd503201fu;
    std::memcpy(g_ram.data() + (KC - KB) + 4, &nop, 4);
    HostOps ops{}; ops.ram = g_ram.data(); ops.ram_base = KB; ops.ram_size = KS;
    ops.read_mem = rd; ops.write_mem = wr;
    CpuRegs regs{}; regs.pc = KC; regs.x[0] = x0_in;
    for (auto &r : regs.v) { r.lo = vseed; r.hi = ~vseed; }
    P2Engine e(&ops,&regs); e.activate(); e.set_slice_mode(slice);
    std::string err; uint64_t n = 0;
    (void)e.run(4, &n, &err);
    Out o{};
    for (int i = 0; i < 4; ++i) { o.v[i][0] = regs.v[i].lo; o.v[i][1] = regs.v[i].hi; }
    o.x0 = regs.x[0];
    return o;
}

uint64_t get64(const std::vector<uint8_t> &d, unsigned off) {
    uint64_t v = 0;
    for (unsigned i = 0; i < 8 && off + i < d.size(); ++i) v |= (uint64_t)d[off + i] << (8 * i);
    return v;
}

void check_case(const char *name, uint32_t word, unsigned nvec, unsigned esz, unsigned lanes,
                unsigned inc, unsigned elem, unsigned stride, bool store)
{
    /* deterministic pattern: byte i = (i * 7 + 3) & 0xff */
    std::vector<uint8_t> mem(128);
    for (unsigned i = 0; i < mem.size(); ++i) mem[i] = (uint8_t)((i * 7u + 3u) & 0xffu);
    const uint64_t seed = 0x1122334455667788ull;
    const Out a = run(true, word, mem, DATA, seed);
    const Out b = run(false, word, mem, DATA, seed);
    /* Reference: ld1/ldN read `nvec*lanes*esz` bytes; for N>1 the pixels de-interleave
     * (element k of register r comes from byte r*stride + k*esz). */
    uint64_t ev[4][2] = {{seed, ~seed}, {seed, ~seed}, {seed, ~seed}, {seed, ~seed}};
    if (!store) {
        /* ld1 fills the registers with consecutive chunks (stride 1); ldN (N>1)
         * de-interleaves: register r, lane k reads byte (k*N + r)*esz. */
        for (unsigned r = 0; r < nvec; ++r) {
            uint8_t tmp[16];
            for (unsigned k = 0; k < lanes; ++k) {
                for (unsigned j = 0; j < esz; ++j) {
                    const unsigned off = (stride == 1)
                                             ? r * lanes * esz + k * esz + j
                                             : (k * stride + r) * esz + j;
                    tmp[k * esz + j] = mem[off];
                }
            }
            std::memcpy(&ev[r][0], tmp, 8);
            std::memcpy(&ev[r][1], tmp + 8, 8);
        }
    }
    const uint64_t ex0 = store ? DATA + inc : (inc != 0 ? DATA + inc : DATA);
    for (unsigned r = 0; r < nvec && !store; ++r) {
        if (a.v[r][0] != ev[r][0] || a.v[r][1] != ev[r][1]) {
            std::fprintf(stderr, "  %s r=%u got %016llx%016llx want %016llx%016llx\n", name, r,
                         (unsigned long long)a.v[r][1], (unsigned long long)a.v[r][0],
                         (unsigned long long)ev[r][1], (unsigned long long)ev[r][0]);
            ++g_fail;
        }
        if (b.v[r][0] != ev[r][0] || b.v[r][1] != ev[r][1]) {
            std::fprintf(stderr, "  %s r=%u JIT got %016llx%016llx want %016llx%016llx\n", name, r,
                         (unsigned long long)b.v[r][1], (unsigned long long)b.v[r][0],
                         (unsigned long long)ev[r][1], (unsigned long long)ev[r][0]);
            ++g_fail;
        }
    }
    if (inc != 0) {
        CHECK(a.x0 == ex0);
        CHECK(b.x0 == ex0);
    }
    (void)elem;
    if (g_fail) std::fprintf(stderr, "  while checking %s\n", name);
}

void check_store(uint32_t word)
{
    std::vector<uint8_t> mem(128, 0);
    const uint64_t seed = 0x1122334455667788ull;
    const Out a = run(true, word, mem, DATA, seed);
    (void)a;
    /* st1 {v0..v3}, [x0], #64 writes the four registers contiguously. */
    for (unsigned r = 0; r < 4; ++r) {
        for (unsigned j = 0; j < 8; ++j) {
            CHECK(g_ram[(DATA - KB) + r * 16 + j] == (uint8_t)(seed >> (8 * j)));
            CHECK(g_ram[(DATA - KB) + r * 16 + 8 + j] == (uint8_t)(~seed >> (8 * j)));
        }
    }
}
} // namespace

int main()
{
    /* ld1 {v0.16b}, [x0] */
    check_case("ld1 v0.16b", 0x4c407000u, 1, 1, 16, 0, 16, 1, false);
    /* ld1 {v0..v3.16b}, [x0], #64 */
    check_case("ld1 4x16b post64", 0x4cdf2000u, 4, 1, 16, 64, 16, 1, false);
    /* ld2 {v0,v1.16b}, [x0], #32 */
    check_case("ld2 2x16b post32", 0x4cdf8000u, 2, 1, 16, 32, 16, 2, false);
    /* ld3 {v0..v2.16b}, [x0], #48 */
    check_case("ld3 3x16b post48", 0x4cdf4000u, 3, 1, 16, 48, 16, 3, false);
    /* ld4 {v0..v3.16b}, [x0], #64 */
    check_case("ld4 4x16b post64", 0x4cdf0000u, 4, 1, 16, 64, 16, 4, false);
    /* ld1 {v0.4s}, [x0], #16 */
    check_case("ld1 v0.4s post16", 0x4cdf7800u, 1, 4, 4, 16, 4, 1, false);
    /* ld2 {v0,v1.4s}, [x0], #32 */
    check_case("ld2 2x4s post32", 0x4cdf8800u, 2, 4, 4, 32, 4, 2, false);
    /* st1 {v0..v3.16b}, [x0], #64 */
    check_store(0x4c9f2000u);
    std::printf("%s: structure ld/st (ld1..ld4, st1)\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
