/* M1.28: GCM primitive semantics — ext / rev64 / rev32 / pmull / pmull2 / tbl / eor /
 * pmull.8b, the instruction set corecrypto's GHASH and CTR rely on.  The expected values
 * come from an independent byte-level model (GF(2) carry-less multiply, byte rotates,
 * table lookups), so a wrong imm4 decode, operand half or lane width shows up here.
 * Both the interpreter and the LibXlt (JIT) path run the same code. */
#include <cstdio>
#include <cstring>
#include <vector>

#include "libxlt.h"
#include "p2.h"

using namespace xlt;

namespace {
constexpr uint64_t kBase = 0xfffffe0010000000ull;
constexpr uint64_t kCode = kBase + 0x1000;

struct Host {
    std::vector<uint8_t> ram = std::vector<uint8_t>(1 << 20, 0);
    HostOps ops() {
        HostOps h{};
        h.ram = ram.data();
        h.ram_base = kBase;
        h.ram_size = ram.size();
        return h;
    }
    void put(uint64_t va, uint32_t w) {
        const uint64_t idx = va - kBase;
        for (unsigned i = 0; i < 4; ++i) ram[idx + i] = static_cast<uint8_t>(w >> (8 * i));
    }
};

int failures = 0;
void check(const char *what, uint64_t got, uint64_t want) {
    if (got != want) {
        std::fprintf(stderr, "FAIL: %s = 0x%016llx want 0x%016llx\n", what,
                     (unsigned long long)got, (unsigned long long)want);
        ++failures;
    }
}
} // namespace

int main() {
    Host host;
    const uint32_t code[] = {
        0x6e024020, /* ext v0.16b, v1.16b, v2.16b, #8   */
        0x6e022029, /* ext v9.16b, v1.16b, v2.16b, #4   */
        0x6e02602a, /* ext v10.16b, v1.16b, v2.16b, #12 */
        0x4e200803, /* rev64 v3.16b, v0.16b             */
        0x6e20080b, /* rev32 v11.16b, v0.16b            */
        0x0ee6e0a4, /* pmull v4.1q, v5.1d, v6.1d        */
        0x4ee6e0ac, /* pmull2 v12.1q, v5.2d, v6.2d      */
        0x0e26e0ad, /* pmull v13.8h, v5.8b, v6.8b       */
        0x4e082027, /* tbl v7.16b, {v1,v2}, v8.16b      */
        0x6e211c0e, /* eor v14.16b, v0.16b, v1.16b      */
        0x14000000, /* b .                              */
    };
    for (unsigned i = 0; i < sizeof(code) / sizeof(code[0]); ++i) {
        host.put(kCode + 4 * i, code[i]);
    }

    CpuRegs regs{};
    regs.pc = kCode;
    regs.v[1] = {0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull}; /* bytes 00..0f */
    regs.v[2] = {0x1716151413121110ull, 0x1f1e1d1c1b1a1918ull}; /* bytes 10..1f */
    regs.v[5] = {0x0123456789abcdefull, 0xfedcba9876543210ull};
    regs.v[6] = {0x1112131415161718ull, 0x2122232425262728ull};
    regs.v[8] = {0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull}; /* indices 0..15 */

    auto verify = [&](const char *path) {
        check((std::string("ext8.lo ") + path).c_str(), regs.v[0].lo, 0x0f0e0d0c0b0a0908ull);
        check((std::string("ext8.hi ") + path).c_str(), regs.v[0].hi, 0x1716151413121110ull);
        check((std::string("ext4 ") + path).c_str(), regs.v[9].lo, 0x0b0a090807060504ull);
        check((std::string("ext12 ") + path).c_str(), regs.v[10].lo, 0x131211100f0e0d0cull);
        check((std::string("rev64 ") + path).c_str(), regs.v[3].lo, 0x08090a0b0c0d0e0full);
        check((std::string("rev32 ") + path).c_str(), regs.v[11].lo, 0x0c0d0e0f08090a0bull);
        check((std::string("pmull ") + path).c_str(), regs.v[4].lo, 0x290b0c4ee9cfcc88ull);
        check((std::string("pmull.hi ") + path).c_str(), regs.v[4].hi, 0x00130770849383f2ull);
        check((std::string("pmull2 ") + path).c_str(), regs.v[12].lo, 0xc9dc87c2ec9ba280ull);
        check((std::string("pmull2.hi ") + path).c_str(), regs.v[12].hi, 0x1f3b73037e381205ull);
        check((std::string("pmull8h ") + path).c_str(), regs.v[13].lo, 0x0a3d094a0eb30988ull);
        check((std::string("pmull8h.hi ") + path).c_str(), regs.v[13].hi, 0x00110276049f07ecull);
        check((std::string("tbl ") + path).c_str(), regs.v[7].lo, 0x0706050403020100ull);
        check((std::string("eor.lo ") + path).c_str(), regs.v[14].lo, 0x0808080808080808ull);
        check((std::string("eor.hi ") + path).c_str(), regs.v[14].hi, 0x1818181818181818ull);
    };

    /* Interpreter. */
    {
        HostOps ops = host.ops();
        P2Engine eng(&ops, &regs);
        eng.activate();
        eng.set_slice_mode(true);
        uint64_t steps = 0;
        std::string err;
        if (!eng.run(20, &steps, &err)) {
            std::fprintf(stderr, "FAIL: interpreter run: %s\n", err.c_str());
            ++failures;
        }
        verify("interp");
    }

    /* JIT. */
    {
        HostOps ops = host.ops();
        LibXlt lib(ops);
        std::string err;
        if (!lib.init(&err)) {
            std::fprintf(stderr, "FAIL: LibXlt init: %s\n", err.c_str());
            ++failures;
        } else {
            Stats stats{};
            (void)lib.run(&regs, 20, false, &stats, &err);
            verify("jit");
        }
    }

    if (failures == 0) {
        std::printf("p2_gcm_test: all checks passed\n");
        return 0;
    }
    return 1;
}
