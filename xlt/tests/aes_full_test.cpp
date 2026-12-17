// SPDX-License-Identifier: MIT
/*
 * aes_full_test.cpp — full AES-128 encryption built from the engine's aese/aesmc
 * (M1.25).  FIPS-197 appendix C.1: key 000102...0f, plaintext 0011223344556677
 * 8899aabbccddeeff -> 69c4e0d86a7b0430d8cdb78070b4c55a.
 *
 * This is the strongest check of the AES round semantics: if AddRoundKey were
 * applied after SubBytes/ShiftRows (or the byte order were off), the 10-round
 * result would not match the standard ciphertext.
 */
#include "decode.h"
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "aes_full_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

const uint64_t kRoundKeys[11][2] = {
    {0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL},
    {0xfa72afd2fd74aad6ULL, 0xfe76abd6f178a6daULL},
    {0xf1bd3d640bcf92b6ULL, 0xfeb3306800c59bbeULL},
    {0xbfc9c2d24e74ffb6ULL, 0x41bf6904bf0c596cULL},
    {0x033e3595bcf7f747ULL, 0xfd8d05fdbc326cf9ULL},
    {0xeb9d9fa9e8a3aa3cULL, 0xaa22f6ad57aff350ULL},
    {0x9692a6f77d0f395eULL, 0x6b1fa30ac13d55a7ULL},
    {0x8ce25fe31a70f914ULL, 0x26c0a94e4ddf0a44ULL},
    {0xb9651ca435874347ULL, 0xd27abfaef4ba16e0ULL},
    {0x685785f0d1329954ULL, 0x4e972cbe9ced9310ULL},
    {0x174a94e37f1d1113ULL, 0xc5302b4d8ba707f3ULL},
};

void put32(std::vector<uint8_t> &ram, uint64_t pa, uint32_t w)
{
    std::memcpy(ram.data() + (pa - kRamBase), &w, 4);
}

} // namespace

int main()
{
    std::vector<uint8_t> ram(kRamSize, 0);
    for (uint64_t off = 0; off < 0x1000; off += 4)
        put32(ram, kCode + off, 0xd503201fu);

    HostOps ops{};
    ops.ram = ram.data();
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = dummy_read;
    ops.write_mem = dummy_write;
    ops.fatal = dummy_fatal;

    CpuRegs regs{};
    regs.pc = kCode;
    /* v0 = plaintext (little-endian bytes 00 11 22 ... ff) */
    regs.v[0].lo = 0x7766554433221100ULL;
    regs.v[0].hi = 0xffeeddccbbaa9988ULL;

    P2Engine engine(&ops, &regs);
    engine.activate();
    engine.set_slice_mode(true);

    std::string err;
    uint64_t executed = 0;
    uint32_t pc = static_cast<uint32_t>(kCode);
    auto emit = [&](uint32_t w) {
        put32(ram, pc, w);
        pc += 4;
    };
    /* aese v0.16b, vK ; aesmc v0.16b, v0.16b for rounds 0..8, aese for round 9.
     * The round key lives in v16..v26 (16 = key0). */
    for (unsigned r = 0; r < 10; ++r) {
        emit(0x4e284800u | ((16 + r) << 5)); /* aese v0.16b, v(16+r).16b */
        if (r != 9)
            emit(0x4e286800u); /* aesmc v0.16b, v0.16b */
    }
    emit(0x6e3a1c00u); /* eor v0.16b, v0.16b, v26.16b — the final AddRoundKey */
    emit(0xd503205fu); /* hint #0 */

    for (unsigned r = 0; r < 11; ++r) {
        regs.v[16 + r].lo = kRoundKeys[r][0];
        regs.v[16 + r].hi = kRoundKeys[r][1];
    }

    const int rc = engine.run(500, &executed, &err);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "DBG rc=%d err=%s\n", rc, err.c_str());

    /* ciphertext 69c4e0d8 6a7b0430 d8cdb780 70b4c55a (bytes) */
    const uint64_t want_lo = 0x30047b6ad8e0c469ULL;
    const uint64_t want_hi = 0x5ac5b47080b7cdd8ULL;
    std::fprintf(stderr, "got lo=%016llx hi=%016llx\n", (unsigned long long)regs.v[0].lo,
                 (unsigned long long)regs.v[0].hi);
    CHECK(regs.v[0].lo == want_lo);
    CHECK(regs.v[0].hi == want_hi);

    std::printf("aes_full_test: %d checks, %d failure(s)\n", g_checks, g_failures);
    if (g_failures != 0) {
        std::fprintf(stderr, "aes_full_test: FAILED (%d)\n", g_failures);
        return 1;
    }
    std::printf("aes_full_test: PASS\n");
    return 0;
}
