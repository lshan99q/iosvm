// SPDX-License-Identifier: MIT
/*
 * aes_round_test.cpp — Armv8 AES round instructions (M1.22).
 *
 * iBoot2's Image4 path executes `aese v1.16b, v2.16b` (0x4e284841) at
 * 0xfffffe0044dd2f9c; the engine had no AES opcodes at all.  The four round
 * instructions follow the architectural definitions:
 *
 *   AESE  Vd = SubBytes(ShiftRows(Vd ^ Vn))
 *   AESD  Vd = InvSubBytes(InvShiftRows(Vd ^ Vn))
 *   AESMC Vd = MixColumns(Vn)
 *   AESIMC Vd = InvMixColumns(Vn)
 *
 * Vectors are the FIPS-197 AES-128 round-1 values.
 */
#include "decode.h"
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

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 1ULL << 20;
constexpr uint64_t kCode = kRamBase + 0x10000ULL;

/* aese/aesd/aesmc/aesimc v1.16b, v2.16b */
constexpr uint32_t kAese = 0x4e284841u;
constexpr uint32_t kAesd = 0x4e285841u;
constexpr uint32_t kAesmc = 0x4e286841u;
constexpr uint32_t kAesimc = 0x4e287841u;

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "aes_round_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

struct Fixture {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};

    Fixture()
    {
        ops = HostOps{};
        ops.ram = ram.data();
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.fatal = dummy_fatal;
    }
    void fill_nops()
    {
        for (uint64_t off = 0; off < 0x1000; off += 4)
            put32(kCode + off, 0xd503201fu);
    }
    void put32(uint64_t pa, uint32_t w)
    {
        std::memcpy(ram.data() + (pa - kRamBase), &w, 4);
    }
};

/* Little-endian byte order inside the register: byte i is bit 8i of lo/hi. */
uint64_t pack_lo(const uint8_t b[16])
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i)
        v = (v << 8) | b[i];
    return v;
}
uint64_t pack_hi(const uint8_t b[16])
{
    uint64_t v = 0;
    for (int i = 15; i >= 8; --i)
        v = (v << 8) | b[i];
    return v;
}
void unpack(uint64_t lo, uint64_t hi, uint8_t b[16])
{
    for (int i = 0; i < 8; ++i)
        b[i] = static_cast<uint8_t>(lo >> (8 * i));
    for (int i = 0; i < 8; ++i)
        b[8 + i] = static_cast<uint8_t>(hi >> (8 * i));
}

void run_vec(uint32_t insn, const uint8_t vd[16], const uint8_t vn[16], uint8_t out[16])
{
    Fixture f;
    f.fill_nops();
    f.put32(kCode + 0x00, insn);
    f.put32(kCode + 0x04, 0xd503205fu); /* wfe */
    CpuRegs regs{};
    regs.pc = kCode;
    regs.v[1].lo = pack_lo(vd);
    regs.v[1].hi = pack_hi(vd);
    regs.v[2].lo = pack_lo(vn);
    regs.v[2].hi = pack_hi(vn);
    P2Engine engine(&f.ops, &regs);
    engine.activate();
    engine.set_slice_mode(true);
    std::string err;
    uint64_t executed = 0;
    const int rc = engine.run(50, &executed, &err);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "DBG run rc=%d err=%s\n", rc, err.c_str());
    unpack(regs.v[1].lo, regs.v[1].hi, out);
}

void test_decoder()
{
    const uint32_t words[] = {kAese, kAesd, kAesmc, kAesimc};
    for (uint32_t w : words) {
        const Insn in = decode(kCode, w);
        CHECK(!in.unsupported);
        CHECK(in.opcode == Opcode::kVecCrypto);
        CHECK(in.operand_count == 2);
        CHECK(in.access_width == 16);
    }
}

void test_rounds()
{
    const uint8_t pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                            0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    const uint8_t key[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                             0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    const uint8_t after_sb_sr[16] = {0x63, 0x53, 0xe0, 0x8c, 0x09, 0x60, 0xe1, 0x04,
                                     0xcd, 0x70, 0xb7, 0x51, 0xba, 0xca, 0xd0, 0xe7};
    const uint8_t after_mc[16] = {0x5f, 0x72, 0x64, 0x15, 0x57, 0xf5, 0xbc, 0x92,
                                  0xf7, 0xbe, 0x3b, 0x29, 0x1d, 0xb9, 0xf9, 0x1a};

    uint8_t out[16];

    /* aese: state = pt ^ key, then SubBytes+ShiftRows. */
    run_vec(kAese, pt, key, out);
    CHECK(std::memcmp(out, after_sb_sr, 16) == 0);

    /* aesd: like aese, the AddRoundKey comes first in the Arm definition —
     * Vd = InvSubBytes(InvShiftRows(Vd ^ Vn)) (QEMU crypto_aesd). */
    const uint8_t after_aesd[16] = {0x52, 0x60, 0x47, 0xd0, 0x72, 0x7c, 0xa0, 0xfc,
                                    0x3a, 0x6c, 0x54, 0x17, 0x1f, 0x96, 0x90, 0x08};
    run_vec(kAesd, pt, key, out);
    CHECK(std::memcmp(out, after_aesd, 16) == 0);

    /* aesmc / aesimc. */
    run_vec(kAesmc, pt, after_sb_sr, out);
    CHECK(std::memcmp(out, after_mc, 16) == 0);
    run_vec(kAesimc, pt, after_mc, out);
    CHECK(std::memcmp(out, after_sb_sr, 16) == 0);
}

} // namespace

int main()
{
    test_decoder();
    test_rounds();
    std::printf("aes_round_test: %d checks, %d failure(s)\n", g_checks, g_failures);
    if (g_failures != 0) {
        std::fprintf(stderr, "aes_round_test: FAILED (%d)\n", g_failures);
        return 1;
    }
    std::printf("aes_round_test: PASS\n");
    return 0;
}
