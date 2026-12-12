// SPDX-License-Identifier: MIT
/*
 * p2_pcfault_test — a store that faults must leave PC at the guest vector.
 *
 * P2.6 12G regression: the tier0 interpreter ran the SIMD/FP store (`kVecSt`) with an unchecked
 * `write_data()`.  When the store faulted, `write_data` -> `deliver_fault` -> `take_exception`
 * already pointed `regs->pc` at VBAR_EL1 + 0x200/0x400 and switched to EL1h, but `step_one()`
 * then applied its "next instruction" rule (`regs->pc = cur_pc + 4`) because `*pc_written` had
 * stayed false.  The dispatcher resumed at the *user* address with the handler's EL/PSTATE, so
 * the next user instruction executed at EL1h and the guest kernel panicked with
 * "Synchronous exception taken while SP1 selected".
 *
 * The contract pinned here: after a step that delivers a synchronous fault, `regs->pc` is the
 * guest vector entry (not `faulting_pc + 4`), and the engine reports EL1.
 */
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace
{

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

constexpr uint64_t kRamBase = 0x40000000ULL;
constexpr uint64_t kRamSize = 64ULL * 1024ULL;
constexpr uint64_t kCode = kRamBase;
constexpr uint64_t kVector = 0x40080000ULL; /* outside the 64 KiB RAM: never fetched */
constexpr uint64_t kUnmapped = 0x30000000ULL;
constexpr uint32_t kHlt = 0xd45e0000u;

uint64_t host_read_mem(void *, uint64_t, unsigned)
{
    return 0;
}
void host_write_mem(void *, uint64_t, uint64_t, unsigned) {}
void host_fatal(void *, const char *, int)
{
    std::abort();
}

struct Machine {
    uint8_t *ram = nullptr;
    xlt::HostOps ops;
    xlt::CpuRegs regs{};
    xlt::P2Engine *engine = nullptr;

    Machine()
    {
        ram = static_cast<uint8_t *>(std::calloc(1, kRamSize));
        if (ram == nullptr)
            std::abort();
        ops.ram = ram;
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = host_read_mem;
        ops.write_mem = host_write_mem;
        ops.fatal = host_fatal;
        engine = new xlt::P2Engine(&ops, &regs);
    }
    ~Machine()
    {
        delete engine;
        std::free(ram);
    }

    void load(const uint32_t *words, size_t count)
    {
        std::memcpy(ram + (kCode - kRamBase), words, count * sizeof(uint32_t));
    }

    bool setup_vector()
    {
        return engine->sysreg_write(0xc600, kVector); /* VBAR_EL1 */
    }

    bool step()
    {
        std::string error;
        if (engine->step_one(&error) != 0) {
            std::fprintf(stderr, "step failed: %s\n", error.c_str());
            return false;
        }
        return true;
    }
};

/* x1 = kUnmapped; <store>; hlt.  The store faults (phys range check), which delivers a data abort. */
void check_store_fault(uint32_t store)
{
    const uint32_t movz_x1 = 0xd2a60001u; /* movz x1, #0x3000, lsl #16 = 0x30000000 */
    const uint32_t code[] = {movz_x1, store, kHlt};

    Machine m;
    m.load(code, sizeof(code) / sizeof(code[0]));
    m.regs.pc = kCode;
    CHECK(m.setup_vector());

    CHECK(m.step()); /* movz x1, #0x30000000 */
    CHECK(m.regs.x[1] == kUnmapped);
    const uint64_t store_pc = m.regs.pc;
    CHECK(store_pc == kCode + 4);

    CHECK(m.step()); /* the faulting store */
    /* take_exception pointed PC at the vector; step_one must not advance past the store. */
    CHECK(m.regs.pc != store_pc + 4);
    CHECK(m.regs.pc == kVector + 0x200); /* EL1h -> synchronous SP1 vector */
    CHECK(m.engine->guest_el() == 1);
}

/* SIMD/FP store: the case that clobbered PC in the 12G run (kVecSt). */
void test_vecst_fault()
{
    check_store_fault(0x3d800020u); /* str q0, [x1] */
}

/* Scalar store: already handled before the fix, guard against regression. */
void test_str_fault()
{
    check_store_fault(0xf9000020u); /* str x0, [x1] */
}

/* STZERO-style zeroing store: checked explicitly after the fix (kStzero). */
void test_stzero_fault()
{
    /* DC ZVA on an unmapped address faults through the same write path. */
    const uint32_t movz_x1 = 0xd2a60001u; /* movz x1, #0x3000, lsl #16 */
    const uint32_t dc_zva = 0xd50b7421u;  /* dc zva, x1 */
    const uint32_t code[] = {movz_x1, dc_zva, kHlt};

    Machine m;
    m.load(code, sizeof(code) / sizeof(code[0]));
    m.regs.pc = kCode;
    CHECK(m.setup_vector());

    CHECK(m.step());
    const uint64_t zva_pc = m.regs.pc;
    CHECK(zva_pc == kCode + 4);
    CHECK(m.step());
    CHECK(m.regs.pc != zva_pc + 4);
    CHECK(m.regs.pc == kVector + 0x200);
}

} // namespace

int main()
{
    test_vecst_fault();
    test_str_fault();
    test_stzero_fault();

    if (g_failures != 0) {
        std::fprintf(stderr, "p2_pcfault_test: %d/%d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("p2_pcfault_test: %d checks passed\n", g_checks);
    return 0;
}
