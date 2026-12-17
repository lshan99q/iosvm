// SPDX-License-Identifier: MIT
/*
 * p2_gxf_bank_isolation_test.cpp — M1.32at: per-vCPU GXF/GL bank auditing.
 *
 * t119a/t127: the second vCPU (vCPU1) in the vphone setup reaches SPTM bootstrap state
 * 0x15 and parks in the SPTM wait stub (link 0x2709d594).  Before blaming the vCPU1
 * engine, audit the engine-side invariants the TCG reference relies on:
 *
 *  1. Apple impdef C10_* (S3_6_C15_C10_0..7) reads/writes are per-engine state, never a
 *     host/CPU0 value.  Unguarded they alias the unguarded EL1 registers; guarded they
 *     address the GL1 bank.
 *  2. SP_EL0/SP_EL1/SPSel: exception entry from EL1t uses VBAR_EL1+0x000 and switches to
 *     the SP_EL1 bank; ERET to EL1t restores SP_EL0.
 *  3. In-band GENTER (0x00201420|tag) / GEXIT (0x00201400): GENTER saves ELR_GL11=pc+4,
 *     SPSR_GL11, ESR_GL11, sets GXF_STATUS_EL1 bit 0, switches to the GL1 stack bank and
 *     enters GXF_ENTER_EL1; GEXIT clears bit 0 and returns to ELR_GL11 with the saved
 *     SP bank restored.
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
constexpr uint64_t kEnter = kRamBase + 0x20000ULL;
constexpr uint64_t kVec = kRamBase + 0x80000ULL;
constexpr uint64_t kVecGl1 = kRamBase + 0x90000ULL;

/* Encodings (aarch64-linux-gnu-as). */
constexpr uint32_t kInbandGenter0 = 0x00201420u; /* 0x00201420 | tag0 */
constexpr uint32_t kInbandGexit = 0x00201400u;
constexpr uint32_t kMsrSpsel0 = 0xd50040bfu; /* msr spsel, #0 -> EL1t */
constexpr uint32_t kSvc0 = 0xd4000001u;
constexpr uint32_t kEret = 0xd69f03e0u;
constexpr uint32_t kHlt = 0xd4400000u;
constexpr uint32_t kMsrSpsel1 = 0xd50040ffu; /* msr spsel, #1 -> EL1h */
constexpr uint32_t kMrsSpsrEl1X10 = 0xd538400au;
constexpr uint32_t kMsrSpsrEl1X9 = 0xd5184009u;
constexpr uint32_t kMrsTpidrEl1X0 = 0xd538d080u;
constexpr uint32_t kMsrTpidrEl1X1 = 0xd518d081u;
constexpr uint32_t kMsrSpEl0X1 = 0xd5184101u;
constexpr uint32_t kMsrSpEl1X1 = 0xd51c4101u;
constexpr uint32_t kMrsSpEl0X0 = 0xd5384100u;
constexpr uint32_t kMsrS3_6C15C10_1X1 = 0xd51efa21u;
constexpr uint32_t kMsrS3_6C15C10_0X1 = 0xd51efa01u;
constexpr uint32_t kMrsX0S3_6C15C10_1 = 0xd53efa20u;
constexpr uint32_t kMsrS3_6C15C8_1X1 = 0xd51ef821u;
constexpr uint32_t kMrsX0S3_6C15C8_0 = 0xd53ef800u;
constexpr uint32_t kMrsX0S3_6C15C10_6 = 0xd53efac0u;
constexpr uint32_t kMrsX0S3_6C15C10_3 = 0xd53efa60u;
constexpr uint32_t kMrsX2S3_6C15C10_0 = 0xd53efa02u;
constexpr uint32_t kMovX2Sp = 0x910003e2u;
constexpr uint32_t kStrX2X3 = 0xf9000062u;
constexpr uint32_t kStrX0X3 = 0xf9000060u;
constexpr uint32_t kStrX0X3_8 = 0xf9000460u;
constexpr uint32_t kStrX0X3_10 = 0xf9000860u;
constexpr uint32_t kStrX0X3_18 = 0xf9000c60u;
constexpr uint32_t kStrX0X3_20 = 0xf9001060u;

constexpr uint32_t movz(uint32_t rt, uint16_t imm)
{
    return 0xd2800000u | (static_cast<uint32_t>(imm) << 5) | rt;
}
constexpr uint32_t movk(uint32_t rt, uint16_t imm, unsigned hw)
{
    return 0xf2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | rt;
}

void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_gxf_bank_isolation_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}
void halt(void *, CpuRegs *regs) { regs->halted = true; }
uint64_t dummy_read(void *, uint64_t, unsigned) { return 0; }
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}

struct Fixture {
    std::vector<uint8_t> ram = std::vector<uint8_t>(kRamSize, 0);
    HostOps ops{};

    Fixture()
    {
        ops.ram = ram.data();
        ops.ram_base = kRamBase;
        ops.ram_size = kRamSize;
        ops.read_mem = dummy_read;
        ops.write_mem = dummy_write;
        ops.fatal = dummy_fatal;
        ops.semihost = halt;
    }
    void put32(uint64_t pa, uint32_t w)
    {
        std::memcpy(ram.data() + (pa - kRamBase), &w, 4);
    }
};

void emit_mov64(Fixture &f, uint64_t &pc, uint32_t rt, uint64_t value)
{
    f.put32(pc, movz(rt, static_cast<uint16_t>(value & 0xffffu)));
    pc += 4;
    for (unsigned hw = 1; hw < 4; ++hw) {
        const uint16_t part = static_cast<uint16_t>((value >> (16 * hw)) & 0xffffu);
        if (part != 0) {
            f.put32(pc, movk(rt, part, hw));
            pc += 4;
        }
    }
}

/* C10_* unguarded aliases are per-engine and mirror EL1 state; engine B never sees
 * engine A's writes (per-vCPU isolation of the Apple SPRR/GXF bank). */
void test_c10_alias_per_engine_isolation()
{
    Fixture f;
    CpuRegs r1{}, r2{};
    P2Engine e1(&f.ops, &r1);
    P2Engine e2(&f.ops, &r2);

    CHECK(e1.sysreg_write(0xf7d1, 0x1111)); /* C10_1 unguarded -> TPIDR_EL1 */
    uint64_t v = 0;
    CHECK(e1.sysreg_read(0xf7d1, &v) && v == 0x1111);
    CHECK(e1.sysreg_read(0xc684, &v) && v == 0x1111); /* TPIDR_EL1 */
    CHECK(e2.sysreg_read(0xf7d1, &v) && v == 0);
    CHECK(e2.sysreg_read(0xc684, &v) && v == 0);

    CHECK(e1.sysreg_write(0xc684, 0x2222));
    CHECK(e1.sysreg_read(0xf7d1, &v) && v == 0x2222);

    CHECK(e1.sysreg_write(0xf7d7, 0x40)); /* C10_7 -> FAR_EL1 */
    CHECK(e1.sysreg_read(0xf7d7, &v) && v == 0x40);
    CHECK(e2.sysreg_read(0xf7d7, &v) && v == 0);
    CHECK(e1.sysreg_read(0xf7d0, &v) && v == 0); /* C10_0 SP_EL1 untouched */
    /* GXF_ENTER_EL1 (C8_1) is engine-local too. */
    CHECK(e1.sysreg_write(0xf7c1, kEnter));
    CHECK(e2.sysreg_read(0xf7c1, &v) && v == 0);
}

/* EL1t data abort: same-EL SP0 vector (VBAR+0x000), handler runs on SP_EL1; ERET to
 * EL1t restores SP_EL0. */
void test_el1t_sp_bank_and_vector()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    constexpr uint64_t kSp0 = 0x40081000ULL;
    constexpr uint64_t kSp1 = 0x40082000ULL;

    uint64_t pc = kCode;
    emit_mov64(f, pc, 1, kSp0);
    f.put32(pc, kMsrSpEl0X1); pc += 4;
    emit_mov64(f, pc, 1, kSp1);
    f.put32(pc, kMsrSpEl1X1); pc += 4;
    f.put32(pc, kMsrSpsel0); pc += 4; /* EL1t: live SP is SP_EL0 */
    f.put32(pc, kSvc0); pc += 4;      /* same-EL sync exception from EL1t */
    f.put32(pc, kHlt); pc += 4;

    /* EL1t sync vector +0x000: capture SPSR_EL1, then ERET back to EL1t. */
    f.put32(kVec + 0, kMrsSpsrEl1X10);
    f.put32(kVec + 4, movz(9, 4)); /* SPSR_EL1 = 0x4 (EL1t) for the ERET */
    f.put32(kVec + 8, kMsrSpsrEl1X9);
    f.put32(kVec + 12, kEret);
    f.put32(kVec + 16, kHlt);

    CHECK(engine.sysreg_write(0xc600, kVec));          /* VBAR_EL1 */
    CHECK(engine.sysreg_write(0xc080, 0x30c50838ULL)); /* SCTLR_EL1: M=0 */
    engine.activate();

    regs.pc = kCode;
    regs.sp = 0; /* the guest programs SP_EL0/SP_EL1 explicitly */
    uint64_t executed = 0;
    std::string err;
    CHECK(engine.run(64, &executed, &err) == 0);
    CHECK(err.empty());

    /* SPSR_EL1 must record EL1t (M[3:0]=4): the exception was taken from the SP_EL0 bank. */
    CHECK((regs.x[10] & 0xfu) == 4u);
    /* After ERET to EL1t the live SP is SP_EL0 again and the guest halts at code+0x1c. */
    CHECK(regs.halted);
    CHECK(regs.pc == kCode + 0x1c || regs.pc == kCode + 0x20);
    CHECK(regs.sp == kSp0);
    CHECK((engine.pstate() & 1u) == 0u);
}

/* In-band GENTER/GEXIT: the guarded world gets its own SP bank, GXF status bit 0 and
 * the C10_* bank; the unguarded SPRR/TPIDR state is restored on GEXIT. */
void test_inband_genter_gexit_gl_bank()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    constexpr uint64_t kSp1 = 0x40083000ULL;
    constexpr uint64_t kScratch = 0x40020000ULL; /* word 0..4: recorded guarded state */
    constexpr uint64_t kSpGl1 = 0x40084000ULL;

    /* kCode (EL1h, unguarded): x3 = scratch; program GXF_ENTER_EL1 and TPIDR_EL1; then
     * in-band GENTER. */
    uint64_t pc = kCode;
    emit_mov64(f, pc, 3, kScratch);
    emit_mov64(f, pc, 1, kEnter);
    f.put32(pc, kMsrS3_6C15C8_1X1); pc += 4; /* GXF_ENTER_EL1 = kEnter */
    emit_mov64(f, pc, 1, 0x2222);
    f.put32(pc, kMsrTpidrEl1X1); pc += 4; /* unguarded TPIDR_EL1 = 0x2222 */
    const uint64_t genter_pc = pc;
    f.put32(pc, kInbandGenter0); pc += 4;
    const uint64_t resume_pc = pc;
    f.put32(pc, kHlt); pc += 4;

    /* kEnter (GL1): record the SP bank, GXF_STATUS, ELR_GL11/SPSR_GL11, exercise the GL1
     * C10_1 bank, then in-band GEXIT. */
    pc = kEnter;
    f.put32(pc, kMovX2Sp); pc += 4;
    f.put32(pc, kStrX2X3); pc += 4; /* [0] = SP on guarded entry (SP_GL1) */
    f.put32(pc, kMrsX0S3_6C15C8_0); pc += 4;
    f.put32(pc, kStrX0X3_8); pc += 4; /* [8] = GXF_STATUS_EL1 */
    f.put32(pc, kMrsX0S3_6C15C10_6); pc += 4; /* ELR_GL11 */
    f.put32(pc, kStrX0X3_10); pc += 4;        /* [0x10] */
    f.put32(pc, kMrsX0S3_6C15C10_3); pc += 4; /* SPSR_GL11 */
    f.put32(pc, kStrX0X3_18); pc += 4;        /* [0x18] */
    f.put32(pc, kMrsX2S3_6C15C10_0); pc += 4; /* SP_GL1: must still be 0 (untouched) */
    emit_mov64(f, pc, 1, 0x5555);
    f.put32(pc, kMsrS3_6C15C10_1X1); pc += 4; /* guarded C10_1 -> GL1 bank */
    f.put32(pc, kMrsX0S3_6C15C10_1); pc += 4;
    f.put32(pc, kStrX0X3_20); pc += 4;        /* [0x20] = read back 0x5555 */
    emit_mov64(f, pc, 1, kSpGl1);
    f.put32(pc, kMsrS3_6C15C10_0X1); pc += 4; /* set SP_GL1 (no live SP use) */
    f.put32(pc, kInbandGexit); pc += 4;
    f.put32(pc, kHlt); pc += 4;

    /* The unguarded vector must never fire in this test. */
    f.put32(kVec + 0, kHlt);
    f.put32(kVec + 0x200, kHlt);
    f.put32(kVecGl1 + 0, kHlt);

    CHECK(engine.sysreg_write(0xc600, kVec));
    CHECK(engine.sysreg_write(0xc080, 0x30c50838ULL));
    engine.activate();

    regs.pc = kCode;
    regs.sp = kSp1;
    regs.nzcv = 0x40000000u; /* C=1, kept in SPSR_GL11 */
    uint64_t executed = 0;
    std::string err;
    CHECK(engine.run(96, &executed, &err) == 0);
    CHECK(err.empty());

    const uint8_t *scratch = f.ram.data() + (kScratch - kRamBase);
    uint64_t w = 0;
    std::memcpy(&w, scratch + 0, 8);
    CHECK(w == 0); /* SP_GL1 reset value: GENTER switched the live SP bank */
    std::memcpy(&w, scratch + 8, 8);
    CHECK(w == 1); /* GXF_STATUS_EL1 bit 0 set by GENTER */
    std::memcpy(&w, scratch + 0x10, 8);
    CHECK(w == resume_pc); /* ELR_GL11 = GENTER pc + 4 */
    std::memcpy(&w, scratch + 0x18, 8);
    CHECK((w & 0xf0000000u) == 0x40000000u); /* SPSR_GL11 kept NZCV */
    CHECK((w & 0xfu) == 5u);                 /* EL1h */
    std::memcpy(&w, scratch + 0x20, 8);
    CHECK(w == 0x5555); /* guarded C10_1 read/write -> GL1 TPIDR bank */

    /* GEXIT returned to the instruction after GENTER and restored SP_EL1/pstate. */
    CHECK(regs.halted);
    CHECK(regs.pc == resume_pc);
    CHECK(regs.sp == kSp1);
    CHECK(!engine.guarded());
    CHECK((engine.pstate() & 1u) == 1u); /* EL1h again */
    uint64_t v = 0;
    CHECK(engine.sysreg_read(0xc684, &v) && v == 0x2222); /* unguarded TPIDR_EL1 untouched */
    CHECK(engine.sysreg_read(0xf7d1, &v) && v == 0x2222); /* alias back after GEXIT */
    (void)genter_pc;
}

} // namespace

int main()
{
    test_c10_alias_per_engine_isolation();
    test_el1t_sp_bank_and_vector();
    test_inband_genter_gexit_gl_bank();

    std::fflush(stderr);
    if (g_failures != 0) {
        std::fprintf(stderr, "p2_gxf_bank_isolation_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "p2_gxf_bank_isolation_test: pass (%d checks)\n", g_checks);
    return 0;
}
