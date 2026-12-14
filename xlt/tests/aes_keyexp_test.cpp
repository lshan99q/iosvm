// SPDX-License-Identifier: MIT
/*
 * aes_keyexp_test.cpp — the AES-128 key expansion sequence corecrypto uses in
 * cccmac's key derivation (ccmode "ccz" key schedule, kernelcache 0x8c6af70):
 *
 *   ldr q0,[x0]; ld1 {v3.4s,v4.4s,v5.4s},[x2]; movi v2.2d,#0; mov w2,#10
 *   str q0,[x1],#16
 * loop:
 *   ext v1.16b, v0.16b, v4.16b, #12
 *   aese v1.16b, v2.16b            ; v2 = 0: ShiftRows+SubBytes
 *   tbl v1.16b, {v1.16b}, v5.16b   ; gather the rotated/S-boxed word
 *   eor v0.16b, v0.16b, v1.16b
 *   mov b1, v3.b[0]                ; Rcon byte (DUP element, scalar dest: 0x5e010461)
 *   ext v3.16b, v3.16b, v3.16b, #1 ; rotate the Rcon vector
 *   eor v0.16b, v0.16b, v1.16b
 *   ext v1.16b, v2.16b, v0.16b, #12
 *   eor v0.16b, v0.16b, v1.16b
 *   ext v1.16b, v2.16b, v0.16b, #8
 *   eor v0.16b, v0.16b, v1.16b
 *   str q0,[x1],#16
 *   subs w2, w2, #1
 *   b.hi loop
 *
 * `mov b1, v3.b[0]` is the scalar DUP (element) encoding 0101 1110 000 imm5 000001 Rn Rd;
 * capstone reports it as a plain two-vector MOV.  Decoding it as the ORR `mov vD,vN`
 * copies the whole Rcon vector into v1 instead of zero-extending the selected lane, and
 * every round key after rk0 comes out wrong (rk1 388bae02.. instead of 3889aa0a..).  That
 * made AES_K(0) = 1c1c302a.. instead of 51671cb5.. in the iOS FIPS POST AES-CMAC KAT.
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

uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "aes_keyexp_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}

const uint8_t kKey[16] = {0xe4, 0xb7, 0x64, 0x5b, 0x2f, 0x7d, 0x63, 0xb4,
                          0x67, 0x4c, 0xd0, 0x19, 0x70, 0xc9, 0xd1, 0xec};

/* Standard AES-128 key expansion of kKey (FIPS-197), rk0..rk10. */
const uint8_t kRoundKeys[11][16] = {
    {0xe4, 0xb7, 0x64, 0x5b, 0x2f, 0x7d, 0x63, 0xb4, 0x67, 0x4c, 0xd0, 0x19, 0x70, 0xc9, 0xd1,
     0xec},
    {0x38, 0x89, 0xaa, 0x0a, 0x17, 0xf4, 0xc9, 0xbe, 0x70, 0xb8, 0x19, 0xa7, 0x00, 0x71, 0xc8,
     0x4b},
    {0x99, 0x61, 0x19, 0x69, 0x8e, 0x95, 0xd0, 0xd7, 0xfe, 0x2d, 0xc9, 0x70, 0xfe, 0x5c, 0x01,
     0x3b},
    {0xd7, 0x1d, 0xfb, 0xd2, 0x59, 0x88, 0x2b, 0x05, 0xa7, 0xa5, 0xe2, 0x75, 0x59, 0xf9, 0xe3,
     0x4e},
    {0x46, 0x0c, 0xd4, 0x19, 0x1f, 0x84, 0xff, 0x1c, 0xb8, 0x21, 0x1d, 0x69, 0xe1, 0xd8, 0xfe,
     0x27},
    {0x37, 0xb7, 0x18, 0xe1, 0x28, 0x33, 0xe7, 0xfd, 0x90, 0x12, 0xfa, 0x94, 0x71, 0xca, 0x04,
     0xb3},
    {0x63, 0x45, 0x75, 0x42, 0x4b, 0x76, 0x92, 0xbf, 0xdb, 0x64, 0x68, 0x2b, 0xaa, 0xae, 0x6c,
     0x98},
    {0xc7, 0x15, 0x33, 0xee, 0x8c, 0x63, 0xa1, 0x51, 0x57, 0x07, 0xc9, 0x7a, 0xfd, 0xa9, 0xa5,
     0xe2},
    {0x94, 0x13, 0xab, 0xba, 0x18, 0x70, 0x0a, 0xeb, 0x4f, 0x77, 0xc3, 0x91, 0xb2, 0xde, 0x66,
     0x73},
    {0x92, 0x20, 0x24, 0x8d, 0x8a, 0x50, 0x2e, 0x66, 0xc5, 0x27, 0xed, 0xf7, 0x77, 0xf9, 0x8b,
     0x84},
    {0x3d, 0x1d, 0x7b, 0x78, 0xb7, 0x4d, 0x55, 0x1e, 0x72, 0x6a, 0xb8, 0xe9, 0x05, 0x93, 0x33,
     0x6d},
};

/* The constant table at kernelcache 0x8c6af40: v3 = Rcon bytes, v4 = 0x52 fill (the
 * "ext" partner that turns aese into a plain SubBytes), v5 = tbl gather indices. */
const uint8_t kConst[48] = {
    0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36, 0, 0, 0, 0, 0, 0,
    0x52, 0x52, 0x52, 0x52, 0x52, 0x52, 0x52, 0x52, 0x52, 0x52, 0x52, 0x52, 0x52, 0x52, 0x52, 0x52,
    0x0d, 0x0a, 0x07, 0x00, 0x04, 0x01, 0x0e, 0x0b, 0x08, 0x05, 0x02, 0x0f, 0x0c, 0x09, 0x06, 0x03,
};

void put32(std::vector<uint8_t> &ram, uint64_t pa, uint32_t w)
{
    std::memcpy(ram.data() + (pa - kRamBase), &w, 4);
}

} // namespace

int main()
{
    /* 1. The scalar DUP-element alias decodes as DUP, not a whole-vector MOV. */
    {
        const Insn d = decode(0x1000, 0x5e010461u); /* mov b1, v3.b[0] */
        CHECK(!d.unsupported);
        CHECK(d.opcode == Opcode::kDup);
        CHECK(d.vec_op == 1);
        CHECK(d.access_width == 1);
        CHECK(d.access_count == 1);
        CHECK(d.operand_count == 2);
        if (d.operand_count == 2) {
            CHECK(d.operands[0].vec == 1);
            CHECK(d.operands[1].vec == 3);
            CHECK(d.operands[1].vec_index == 0);
        }
    }

    /* 2. Run the kernel's ten-round expansion on the engine. */
    std::vector<uint8_t> ram(kRamSize, 0);
    std::memcpy(ram.data() + 0x100, kKey, 16);
    std::memcpy(ram.data() + 0x200, kConst, 48);

    HostOps ops{};
    ops.ram = ram.data();
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = dummy_read;
    ops.write_mem = dummy_write;
    ops.fatal = dummy_fatal;

    CpuRegs regs{};
    regs.pc = kCode;
    regs.x[0] = kRamBase + 0x100; /* key */
    regs.x[1] = kRamBase + 0x400; /* round-key buffer */
    regs.x[2] = kRamBase + 0x200; /* constants */

    P2Engine engine(&ops, &regs);
    engine.activate();
    engine.set_slice_mode(true);

    uint32_t pc = static_cast<uint32_t>(kCode);
    auto emit = [&](uint32_t w) {
        put32(ram, pc, w);
        pc += 4;
    };
    emit(0x3dc00000); /* ldr q0, [x0] */
    emit(0x4c406843); /* ld1 {v3.4s, v4.4s, v5.4s}, [x2] */
    emit(0x6f00e402); /* movi v2.2d, #0 */
    emit(0x52800142); /* mov w2, #0xa */
    emit(0x3c810420); /* str q0, [x1], #0x10 */
    const uint32_t loop = pc;
    emit(0x6e046001); /* ext v1.16b, v0.16b, v4.16b, #0xc */
    emit(0x4e284841); /* aese v1.16b, v2.16b */
    emit(0x4e050021); /* tbl v1.16b, {v1.16b}, v5.16b */
    emit(0x6e211c00); /* eor v0.16b, v0.16b, v1.16b */
    emit(0x5e010461); /* mov b1, v3.b[0] */
    emit(0x6e030863); /* ext v3.16b, v3.16b, v3.16b, #1 */
    emit(0x6e211c00); /* eor v0.16b, v0.16b, v1.16b */
    emit(0x6e006041); /* ext v1.16b, v2.16b, v0.16b, #0xc */
    emit(0x6e211c00); /* eor v0.16b, v0.16b, v1.16b */
    emit(0x6e004041); /* ext v1.16b, v2.16b, v0.16b, #8 */
    emit(0x6e211c00); /* eor v0.16b, v0.16b, v1.16b */
    emit(0x3c810420); /* str q0, [x1], #0x10 */
    emit(0x71000442); /* subs w2, w2, #1 */
    const int32_t off = static_cast<int32_t>((static_cast<int64_t>(loop) - pc) / 4);
    emit(0x54000008u | ((static_cast<uint32_t>(off) & 0x7ffffu) << 5)); /* b.hi loop */
    emit(0xd503205f); /* hint #0 */

    std::string err;
    uint64_t executed = 0;
    const int rc = engine.run(1000000, &executed, &err);
    CHECK(rc == 0);
    if (rc != 0)
        std::fprintf(stderr, "DBG rc=%d err=%s\n", rc, err.c_str());

    for (unsigned r = 0; r < 11; ++r)
        CHECK(std::memcmp(ram.data() + 0x400 + r * 16, kRoundKeys[r], 16) == 0);

    std::printf("aes_keyexp_test: %d checks, %d failure(s)\n", g_checks, g_failures);
    if (g_failures != 0) {
        std::fprintf(stderr, "aes_keyexp_test: FAILED (%d)\n", g_failures);
        return 1;
    }
    std::printf("aes_keyexp_test: PASS\n");
    return 0;
}
