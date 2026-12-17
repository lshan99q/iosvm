// SPDX-License-Identifier: MIT
/*
 * p2_imm_dup_ins_fuzz_test.cpp — M1.28: ORR/BIC vector immediates and the
 * DUP/INS index forms a bitsliced AES/decrypt path can use.
 *
 *   1. orr/bic v0.4s, #imm8 [lsl 0/8/16/24]: the expanded pattern and its
 *      complement, all 128 bits.
 *   2. dup v0.16b/8h/4s/2d, wN/xN: the value broadcast into every lane.
 *   3. ins v0.b/h/s/d[i], wN/xN: only lane i replaced, the rest stay zero
 *      (the destination is preloaded with zero).
 * The expected values come from a reference assembler for the same words.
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

struct Case { uint32_t word; uint64_t src, lo, hi, prelo, prehi; };

const Case kCases[] = {
    {0x4e010c20u, 0x0000000000000000ull, 0x0000000000000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e010c20u, 0x0000000000000011ull, 0x1111111111111111ull, 0x1111111111111111ull, 0ull, 0ull},
    {0x4e010c20u, 0x0000000000000022ull, 0x2222222222222222ull, 0x2222222222222222ull, 0ull, 0ull},
    {0x4e010c20u, 0x0000000000000033ull, 0x3333333333333333ull, 0x3333333333333333ull, 0ull, 0ull},
    {0x4e010c20u, 0x0000000000000044ull, 0x4444444444444444ull, 0x4444444444444444ull, 0ull, 0ull},
    {0x4e010c20u, 0x0000000000000055ull, 0x5555555555555555ull, 0x5555555555555555ull, 0ull, 0ull},
    {0x4e010c20u, 0x0000000000000066ull, 0x6666666666666666ull, 0x6666666666666666ull, 0ull, 0ull},
    {0x4e010c20u, 0x0000000000000077ull, 0x7777777777777777ull, 0x7777777777777777ull, 0ull, 0ull},
    {0x4e010c20u, 0x0000000000000088ull, 0x8888888888888888ull, 0x8888888888888888ull, 0ull, 0ull},
    {0x4e010c20u, 0x0000000000000099ull, 0x9999999999999999ull, 0x9999999999999999ull, 0ull, 0ull},
    {0x4e010c20u, 0x00000000000000aaull, 0xaaaaaaaaaaaaaaaaull, 0xaaaaaaaaaaaaaaaaull, 0ull, 0ull},
    {0x4e010c20u, 0x00000000000000bbull, 0xbbbbbbbbbbbbbbbbull, 0xbbbbbbbbbbbbbbbbull, 0ull, 0ull},
    {0x4e010c20u, 0x00000000000000ccull, 0xccccccccccccccccull, 0xccccccccccccccccull, 0ull, 0ull},
    {0x4e010c20u, 0x00000000000000ddull, 0xddddddddddddddddull, 0xddddddddddddddddull, 0ull, 0ull},
    {0x4e010c20u, 0x00000000000000eeull, 0xeeeeeeeeeeeeeeeeull, 0xeeeeeeeeeeeeeeeeull, 0ull, 0ull},
    {0x4e010c20u, 0x00000000000000ffull, 0xffffffffffffffffull, 0xffffffffffffffffull, 0ull, 0ull},
    {0x4e020c20u, 0x0000000000001234ull, 0x1234123412341234ull, 0x1234123412341234ull, 0ull, 0ull},
    {0x4e020c20u, 0x000000000000ffffull, 0xffffffffffffffffull, 0xffffffffffffffffull, 0ull, 0ull},
    {0x4e020c20u, 0x0000000000000001ull, 0x0001000100010001ull, 0x0001000100010001ull, 0ull, 0ull},
    {0x4e040c20u, 0x0000000012345678ull, 0x1234567812345678ull, 0x1234567812345678ull, 0ull, 0ull},
    {0x4e040c20u, 0x00000000deadbeefull, 0xdeadbeefdeadbeefull, 0xdeadbeefdeadbeefull, 0ull, 0ull},
    {0x4e080c20u, 0x0123456789abcdefull, 0x0123456789abcdefull, 0x0123456789abcdefull, 0ull, 0ull},
    {0x4e080c20u, 0xffffffffffffffffull, 0xffffffffffffffffull, 0xffffffffffffffffull, 0ull, 0ull},
    {0x4e011c20u, 0x000000000000005aull, 0x000000000000005aull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e011c20u, 0x00000000000000a5ull, 0x00000000000000a5ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e031c20u, 0x000000000000005aull, 0x0000000000005a00ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e031c20u, 0x00000000000000a5ull, 0x000000000000a500ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e051c20u, 0x000000000000005aull, 0x00000000005a0000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e051c20u, 0x00000000000000a5ull, 0x0000000000a50000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e071c20u, 0x000000000000005aull, 0x000000005a000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e071c20u, 0x00000000000000a5ull, 0x00000000a5000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e091c20u, 0x000000000000005aull, 0x0000005a00000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e091c20u, 0x00000000000000a5ull, 0x000000a500000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0b1c20u, 0x000000000000005aull, 0x00005a0000000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0b1c20u, 0x00000000000000a5ull, 0x0000a50000000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0d1c20u, 0x000000000000005aull, 0x005a000000000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0d1c20u, 0x00000000000000a5ull, 0x00a5000000000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0f1c20u, 0x000000000000005aull, 0x5a00000000000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0f1c20u, 0x00000000000000a5ull, 0xa500000000000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e111c20u, 0x000000000000005aull, 0x0000000000000000ull, 0x000000000000005aull, 0ull, 0ull},
    {0x4e111c20u, 0x00000000000000a5ull, 0x0000000000000000ull, 0x00000000000000a5ull, 0ull, 0ull},
    {0x4e131c20u, 0x000000000000005aull, 0x0000000000000000ull, 0x0000000000005a00ull, 0ull, 0ull},
    {0x4e131c20u, 0x00000000000000a5ull, 0x0000000000000000ull, 0x000000000000a500ull, 0ull, 0ull},
    {0x4e151c20u, 0x000000000000005aull, 0x0000000000000000ull, 0x00000000005a0000ull, 0ull, 0ull},
    {0x4e151c20u, 0x00000000000000a5ull, 0x0000000000000000ull, 0x0000000000a50000ull, 0ull, 0ull},
    {0x4e171c20u, 0x000000000000005aull, 0x0000000000000000ull, 0x000000005a000000ull, 0ull, 0ull},
    {0x4e171c20u, 0x00000000000000a5ull, 0x0000000000000000ull, 0x00000000a5000000ull, 0ull, 0ull},
    {0x4e191c20u, 0x000000000000005aull, 0x0000000000000000ull, 0x0000005a00000000ull, 0ull, 0ull},
    {0x4e191c20u, 0x00000000000000a5ull, 0x0000000000000000ull, 0x000000a500000000ull, 0ull, 0ull},
    {0x4e1b1c20u, 0x000000000000005aull, 0x0000000000000000ull, 0x00005a0000000000ull, 0ull, 0ull},
    {0x4e1b1c20u, 0x00000000000000a5ull, 0x0000000000000000ull, 0x0000a50000000000ull, 0ull, 0ull},
    {0x4e1d1c20u, 0x000000000000005aull, 0x0000000000000000ull, 0x005a000000000000ull, 0ull, 0ull},
    {0x4e1d1c20u, 0x00000000000000a5ull, 0x0000000000000000ull, 0x00a5000000000000ull, 0ull, 0ull},
    {0x4e1f1c20u, 0x000000000000005aull, 0x0000000000000000ull, 0x5a00000000000000ull, 0ull, 0ull},
    {0x4e1f1c20u, 0x00000000000000a5ull, 0x0000000000000000ull, 0xa500000000000000ull, 0ull, 0ull},
    {0x4e021c20u, 0x0000000000001234ull, 0x0000000000001234ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e021c20u, 0x000000000000abcdull, 0x000000000000abcdull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e061c20u, 0x0000000000001234ull, 0x0000000012340000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e061c20u, 0x000000000000abcdull, 0x00000000abcd0000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0a1c20u, 0x0000000000001234ull, 0x0000123400000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0a1c20u, 0x000000000000abcdull, 0x0000abcd00000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0e1c20u, 0x0000000000001234ull, 0x1234000000000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0e1c20u, 0x000000000000abcdull, 0xabcd000000000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e121c20u, 0x0000000000001234ull, 0x0000000000000000ull, 0x0000000000001234ull, 0ull, 0ull},
    {0x4e121c20u, 0x000000000000abcdull, 0x0000000000000000ull, 0x000000000000abcdull, 0ull, 0ull},
    {0x4e161c20u, 0x0000000000001234ull, 0x0000000000000000ull, 0x0000000012340000ull, 0ull, 0ull},
    {0x4e161c20u, 0x000000000000abcdull, 0x0000000000000000ull, 0x00000000abcd0000ull, 0ull, 0ull},
    {0x4e1a1c20u, 0x0000000000001234ull, 0x0000000000000000ull, 0x0000123400000000ull, 0ull, 0ull},
    {0x4e1a1c20u, 0x000000000000abcdull, 0x0000000000000000ull, 0x0000abcd00000000ull, 0ull, 0ull},
    {0x4e1e1c20u, 0x0000000000001234ull, 0x0000000000000000ull, 0x1234000000000000ull, 0ull, 0ull},
    {0x4e1e1c20u, 0x000000000000abcdull, 0x0000000000000000ull, 0xabcd000000000000ull, 0ull, 0ull},
    {0x4e041c20u, 0x0000000012345678ull, 0x0000000012345678ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e041c20u, 0x00000000deadbeefull, 0x00000000deadbeefull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0c1c20u, 0x0000000012345678ull, 0x1234567800000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e0c1c20u, 0x00000000deadbeefull, 0xdeadbeef00000000ull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e141c20u, 0x0000000012345678ull, 0x0000000000000000ull, 0x0000000012345678ull, 0ull, 0ull},
    {0x4e141c20u, 0x00000000deadbeefull, 0x0000000000000000ull, 0x00000000deadbeefull, 0ull, 0ull},
    {0x4e1c1c20u, 0x0000000012345678ull, 0x0000000000000000ull, 0x1234567800000000ull, 0ull, 0ull},
    {0x4e1c1c20u, 0x00000000deadbeefull, 0x0000000000000000ull, 0xdeadbeef00000000ull, 0ull, 0ull},
    {0x4e081c20u, 0x0123456789abcdefull, 0x0123456789abcdefull, 0x0000000000000000ull, 0ull, 0ull},
    {0x4e181c20u, 0x0123456789abcdefull, 0x0000000000000000ull, 0x0123456789abcdefull, 0ull, 0ull},
};

uint64_t read_mem(void *, uint64_t, unsigned) { return 0; }
void write_mem(void *, uint64_t, uint64_t, unsigned) {}
void semihost(void *, CpuRegs *regs) { regs->halted = 1; }
void fatal(void *, const char *, int) { std::abort(); }

}  // namespace

int main()
{
    uint8_t *ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
    HostOps ops{};
    ops.ram = ram;
    ops.ram_base = kRamBase;
    ops.ram_size = kRamSize;
    ops.read_mem = read_mem;
    ops.write_mem = write_mem;
    ops.semihost = semihost;
    ops.fatal = fatal;
    CpuRegs regs{};
    P2Engine engine(&ops, &regs);
    engine.set_slice_mode(true);
    int failures = 0;
    int count = 0;
    for (const Case &c : kCases) {
        std::memset(regs.v, 0, sizeof(regs.v));
        regs.v[0].lo = c.prelo;
        regs.v[0].hi = c.prehi;
        regs.x[1] = c.src;
        std::memcpy(ram, &c.word, sizeof(c.word));
        regs.pc = kRamBase;
        std::string error;
        if (engine.step_one(&error) != 0) {
            if (failures < 10)
                std::fprintf(stderr, "word 0x%08x: %s\n", c.word, error.c_str());
            ++failures;
            continue;
        }
        ++count;
        if (regs.v[0].lo != c.lo || regs.v[0].hi != c.hi) {
            if (failures < 10)
                std::fprintf(stderr, "word 0x%08x: got %016llx %016llx want %016llx %016llx\n",
                             c.word, (unsigned long long)regs.v[0].lo, (unsigned long long)regs.v[0].hi,
                             (unsigned long long)c.lo, (unsigned long long)c.hi);
            ++failures;
        }
    }
    std::printf("%s: %d/%d imm/dup/ins cases passed\n",
                failures ? "FAIL" : "PASS", count - failures, count);
    std::free(ram);
    return failures ? 1 : 0;
}
