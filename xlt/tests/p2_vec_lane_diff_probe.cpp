// SPDX-License-Identifier: MIT
/*
 * p2_vec_lane_diff_test.cpp — differential: interpreter (slice) vs JIT (block)
 * for the byte/word-lane permutations the software AES decrypt path uses.
 *
 * The guest's decrypt KAT disagrees while the single-instruction probes agree, so
 * the suspicion is a lane-ordering primitive (tbl/tbx, zip/uzp/trn, ext) behaving
 * differently between the interpreter and the TB cache.  The engine runs the very
 * same block in both paths and the V registers must match exactly.
 */
#include "libxlt.h"
#include "p2.h"
#include "xlt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace xlt;

namespace
{

constexpr uint64_t kRamBase = 0x100000000ull;
constexpr size_t kRamSize = 1u << 20;
constexpr uint64_t kCode = kRamBase + 0x10000ULL;

uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}

struct V { uint64_t lo, hi; };

struct Result { V v[4]; };

Result run_block(const std::vector<uint32_t> &words, const V *init, bool slice)
{
    static std::vector<uint8_t> ram(kRamSize, 0);
    for (uint64_t off = 0; off < 0x2000; off += 4)
        std::memcpy(ram.data() + (kCode - kRamBase) + off, &words[0], 4); /* placeholder */
    for (unsigned i = 0; i < words.size(); ++i)
        std::memcpy(ram.data() + (kCode - kRamBase) + 4 * i, &words[i], 4);
    /* hint #0 terminates the block (as in aes_full_test) then nops. */
    for (uint64_t off = 4 * words.size(); off < 0x100; off += 4) {
        uint32_t w = off == 4 * words.size() ? 0xd503205fu : 0xd503201fu;
        std::memcpy(ram.data() + (kCode - kRamBase) + off, &w, 4);
    }

    HostOps ops{};
    ops.ram = ram.data();
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = dummy_read;
    ops.write_mem = dummy_write;

    CpuRegs regs{};
    regs.pc = kCode;
    for (int i = 0; i < 4; ++i) {
        regs.v[i].lo = init[i].lo;
        regs.v[i].hi = init[i].hi;
    }

    P2Engine engine(&ops, &regs);
    engine.activate();
    engine.set_slice_mode(slice);

    std::string err;
    uint64_t executed = 0;
    /* The run may end at the instruction limit after the block; the V state after the
     * block is what the comparison needs, so any rc is accepted. */
    (void)engine.run(500, &executed, &err);

    Result r{};
    for (int i = 0; i < 4; ++i) {
        r.v[i].lo = regs.v[i].lo;
        r.v[i].hi = regs.v[i].hi;
    }
    return r;
}

int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

} // namespace

int main()
{
    const V init[4] = {{0x0f0e0d0c0b0a0908ULL, 0x1716151413121110ULL},
                       {0x1f1e1d1c1b1a1918ULL, 0x2726252423222120ULL},
                       {0x2f2e2d2c2b2a2928ULL, 0x3736353433323130ULL},
                       {0x3f3e3d3c3b3a3938ULL, 0x4746454443424140ULL}};

    struct Case { const char *name; std::vector<uint32_t> words; };
    const std::vector<Case> cases = {
        {"ext12-alone", {0x6e026020u}},
        {"ext8-alone", {0x6e024020u}},
        {"zip1-alone", {0x4e023820u}},
        {"trn1-alone", {0x4e022820u}},
        {"tbl-alone", {0x4e023060u}},
        {"tbl+ext", {0x4e023060u, 0x6e024020u, 0x4e023820u}},   /* tbl v0,{v1,v2},v3; ext v0,v1,v2,#8; zip1 v0,v1,v2 */
        {"tbx+uzp", {0x4e023040u, 0x4e021800u, 0x4e027800u}},   /* tbx; uzp1; uzp2 */
        {"trn-alone-pair", {0x4e022820u, 0x4e026820u}},
        {"zip2-alone-pair", {0x4e027820u, 0x4e027820u}},
        {"trn+ext", {0x4e022820u, 0x4e026820u, 0x6e026020u}},   /* trn1; trn2; ext #12 */
        {"zip2+ext2", {0x4e027820u, 0x6e022020u, 0x6e027820u}}, /* zip2; ext #4; ... */
    };

    for (const Case &c : cases) {
        const Result a = run_block(c.words, init, true);  /* interpreter */
        Result b = run_block(c.words, init, false);       /* JIT (block cache) */
        bool same = true;
        std::fprintf(stderr, "CASE %s:", c.name);
        for (int i = 0; i < 4; ++i) {
            if (a.v[i].lo != b.v[i].lo || a.v[i].hi != b.v[i].hi) {
                same = false;
                std::fprintf(stderr, "DIFF %s v%d: slice lo=%016llx hi=%016llx  jit lo=%016llx hi=%016llx\n",
                             c.name, i, (unsigned long long)a.v[i].lo, (unsigned long long)a.v[i].hi,
                             (unsigned long long)b.v[i].lo, (unsigned long long)b.v[i].hi);
            }
        }
        std::fprintf(stderr, "\n  slice %016llx %016llx | jit %016llx %016llx\n",
                     (unsigned long long)a.v[0].lo, (unsigned long long)a.v[0].hi,
                     (unsigned long long)b.v[0].lo, (unsigned long long)b.v[0].hi);
        CHECK(same);
    }
    std::printf("%s: vec lane differential\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
