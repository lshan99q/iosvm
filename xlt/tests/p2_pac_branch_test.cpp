// SPDX-License-Identifier: MIT
/*
 * p2_pac_branch_test.cpp — M1.28: PAC auth-branch strip guard.
 *
 * QEMU pauth_original_ptr() returns a canonical 55-bit VA unchanged and strips
 * the PAC bits only when they are set.  The first strip implementation was
 * unconditional and turned the bootROM's raw==authed blraaz targets into
 * non-canonical addresses (2439B "load failed" regression), so this pins the
 * guard: canonical pointers must branch verbatim; a pointer with PAC bits in
 * [63:55] must branch to its sextract64(ptr, 0, 55) value.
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

uint64_t read_mem(void *, uint64_t, unsigned) { return 0; }
void write_mem(void *, uint64_t, uint64_t, unsigned) {}
void semihost(void *, CpuRegs *regs) { regs->halted = 1; }
void fatal(void *, const char *, int) { std::abort(); }

struct Machine {
    uint8_t *ram = nullptr;
    HostOps ops;
    CpuRegs regs{};
    P2Engine *engine = nullptr;

    Machine()
    {
        ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
        ops = HostOps{};
        ops.ram = ram;
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = read_mem;
        ops.write_mem = write_mem;
        ops.semihost = semihost;
        ops.fatal = fatal;
        engine = new P2Engine(&ops, &regs);
        engine->set_slice_mode(true);
    }
    ~Machine() { delete engine; std::free(ram); }

    void w32(uint64_t at, uint32_t word) { std::memcpy(ram + (at - kRamBase), &word, 4); }

    bool step(uint64_t at, uint64_t src)
    {
        regs.x[0] = src;
        regs.pc = at;
        std::string error;
        return engine->step_one(&error) == 0;
    }
};

int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

}  // namespace

int main()
{
    Machine m;
    /* blraaz x0: 0xd63f081f?  Use the decoder-verified encoding 0xd63f081f (blraaz x0). */
    const uint32_t blraaz = 0xd63f081fu;
    m.w32(kRamBase, blraaz);
    /* Canonical 55-bit kernel VA: unchanged (bootROM's raw==authed case). */
    CHECK(m.step(kRamBase, 0xfffffe003f469800ull));
    CHECK(m.regs.pc == 0xfffffe003f469800ull);
    /* Canonical 48-bit user VA: unchanged. */
    CHECK(m.step(kRamBase, 0x0000000102345678ull));
    CHECK(m.regs.pc == 0x0000000102345678ull);
    /* PAC bits in [63:55]: strip to sextract64(ptr, 0, 55). */
    const uint64_t signed_ptr = 0x4056fe003f469800ull; /* top9 = 0x80: PAC bits in [63:55] */
    const uint64_t stripped = (uint64_t)((int64_t)(signed_ptr << 9) >> 9);
    CHECK(m.step(kRamBase, signed_ptr));
    CHECK(m.regs.pc == stripped);
    /* A plain BLR (no auth) keeps the raw target. */
    const uint32_t blr = 0xd63f0000u;
    m.w32(kRamBase, blr);
    CHECK(m.step(kRamBase, 0x4056fe003f469800ull));
    CHECK(m.regs.pc == 0x4056fe003f469800ull);
    std::printf("%s: pac branch guard\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
