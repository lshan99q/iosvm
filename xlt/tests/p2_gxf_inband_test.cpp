// SPDX-License-Identifier: MIT
/*
 * p2_gxf_inband_test.cpp — Apple in-band GXF GENTER/GEXIT (M1.22).
 *
 * TCG executes the guest's Apple guarded-world entry as a *hint-space instruction*
 * (0x00201420|tag for GENTER, 0x00201400 for GEXIT); the HVC 0x14xx form the engine
 * implemented earlier is the KVM/patcher ABI and never reaches the guest under TCG.
 * iBoot2 programs the guarded world with impdef MSRs (S3_6_C15_*) and then executes
 * GENTER; without the instruction the engine raised a bare undefined-instruction
 * exception and iBoot panicked at 2288 bytes.
 *
 * TCG semantics modelled here: the guarded world shares SCTLR/TCR/TTBR/VBAR with EL1
 * (SPRR only restricts permissions), GENTER saves ELR_GL1=pc+4, SPSR_GL1=PSTATE,
 * ESR_GL1=0xfe010000|tag, SP_GL1=SP, sets GXF_STATUS|=1 and PSTATE=0x3c5; GEXIT
 * restores SPSR/ELR and re-derives GXF_STATUS.bit0 from ASPSR_GL1.bit0.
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
constexpr uint64_t kEnter = kRamBase + 0x20000ULL; /* GXF_ENTER_EL1 target */
constexpr uint64_t kVec = kRamBase + 0x80000ULL;

/* Apple impdef sysreg keys: S3_6_C15_Cn_Cm_op2. */
constexpr uint32_t kMsrGxfStatus = 0xf788; /* C1_0 */
constexpr uint32_t kMsrGxfConfig = 0xf78a; /* C1_2 */
constexpr uint32_t kMsrSprrEl0 = 0xf78d;   /* C1_5 */
constexpr uint32_t kMsrSprrStatus = 0xf78e;/* C1_6: SPRR status (RW, reset table) */
constexpr uint32_t kMsrSprrMask = 0xf799;  /* C3_1 (Apple guarded-world encoding) */
constexpr uint32_t kMsrGxfEnter = 0xf7c1;  /* C8_1 */
constexpr uint32_t kMsrGxfAbort = 0xf7c2;  /* C8_2 */
constexpr uint32_t kMsrSpGl1 = 0xf7d0;     /* C10_0 */
constexpr uint32_t kMsrVbarGl1 = 0xf7d2;   /* C10_2 */
constexpr uint32_t kMsrSpsrGl1 = 0xf7d3;   /* C10_3: SPSR_GL11 (index 3) */
constexpr uint32_t kMsrEsrGl1 = 0xf505;    /* C10_5 */
constexpr uint32_t kMsrElrGl1 = 0xf506;    /* C10_6 */

constexpr uint32_t genter(uint32_t tag) { return 0x00201420u | (tag & 0x1fu); }
constexpr uint32_t kGexit = 0x00201400u;
constexpr uint32_t kHlt = 0xd45e0000u;

uint64_t dummy_read(void *, uint64_t, unsigned)
{
    return 0;
}
void dummy_write(void *, uint64_t, uint64_t, unsigned) {}
void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_gxf_inband_test fatal (%d): %s\n", code, msg);
    std::exit(70);
}
void halt(void *, CpuRegs *regs) { regs->halted = true; }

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

/* ---- decoder ---- */

void test_decode()
{
    const Insn in = decode(kCode, genter(5));
    CHECK(in.opcode == Opcode::kGxfEnter);
    CHECK(in.operand_count == 1);
    CHECK(in.operands[0].kind == OperandKind::kImm);
    CHECK(in.operands[0].imm == 5u);
    CHECK(in.trap);

    const Insn ex = decode(kCode, kGexit);
    CHECK(ex.opcode == Opcode::kGxfExit);
    CHECK(ex.operand_count == 1);
    CHECK(ex.operands[0].imm == 0u);

    /* rn=2 is not part of the GXF pair: it must not be decoded as GENTER/GEXIT. */
    const Insn other = decode(kCode, 0x00201440u);
    CHECK(other.opcode != Opcode::kGxfEnter && other.opcode != Opcode::kGxfExit);
}

/* ---- impdef MSR bank ---- */

void test_msr_bank()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    CHECK(engine.sysreg_write(kMsrGxfEnter, kEnter));
    uint64_t v = 0;
    CHECK(engine.sysreg_read(kMsrGxfEnter, &v));
    CHECK(v == kEnter);

    CHECK(engine.sysreg_write(kMsrGxfAbort, 0xfffffe0026bbb6c0ULL));
    CHECK(engine.sysreg_read(kMsrGxfAbort, &v));
    CHECK(v == 0xfffffe0026bbb6c0ULL);

    CHECK(engine.sysreg_write(kMsrSprrEl0, 0x2010002030100000ULL));
    CHECK(engine.sysreg_read(kMsrSprrEl0, &v));
    CHECK(v == 0x2010002030100000ULL);

    CHECK(engine.sysreg_write(kMsrSprrMask, 0x40010));
    CHECK(engine.sysreg_read(kMsrSprrMask, &v));
    CHECK(v == 0x40010u);

    CHECK(engine.sysreg_write(kMsrGxfConfig, 1));
    CHECK(engine.sysreg_read(kMsrGxfConfig, &v));
    CHECK(v == 1u);

    /* C1_6 is the SPRR status word: it powers up with the machine's el1_perm_reset value
     * (the guest compares MRS against it and spins forever if it reads zero), and is RW. */
    CHECK(engine.sysreg_read(kMsrSprrStatus, &v));
    CHECK(v == 0x2020a52a302abaf5ULL);
    CHECK(engine.sysreg_write(kMsrSprrStatus, 0xdead));
    CHECK(engine.sysreg_read(kMsrSprrStatus, &v));
    CHECK(v == 0xdeadu);

    /* Guarded-world bank (C10_*). */
    CHECK(engine.sysreg_write(kMsrElrGl1, 0x1234));
    CHECK(engine.sysreg_read(kMsrElrGl1, &v));
    CHECK(v == 0x1234u);
    CHECK(engine.sysreg_write(kMsrVbarGl1, 0x5000));
    CHECK(engine.sysreg_read(kMsrVbarGl1, &v));
    CHECK(v == 0x5000u);
}

/* ---- GENTER/GEXIT execution ---- */

void test_enter_exit_round_trip()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    /* Guest side: GENTER at kCode, guarded entry at kEnter writes a marker to x9 then GEXITs. */
    f.put32(kCode + 0x00, genter(9));   /* tag 9 */
    f.put32(kCode + 0x04, kHlt);        /* returned here only if GEXIT resumed at pc+4 */
    f.put32(kEnter + 0x00, 0xd2800000u | ((0x77u) << 5) | 9u); /* movz x9, #0x77 */
    f.put32(kEnter + 0x04, kGexit);
    f.put32(kEnter + 0x08, 0xd503205fu); /* wfe (guarded code never returns here) */

    engine.activate();
    CHECK(engine.sysreg_write(kMsrGxfEnter, kEnter));
    CHECK(engine.sysreg_write(0xc080, 0x30c50838ULL)); /* SCTLR (M=0): must survive GENTER */

    regs.pc = kCode;
    regs.sp = 0x40080000ULL;
    uint64_t executed = 0;
    std::string err;
    CHECK(engine.run(10, &executed, &err) == 0);
    CHECK(err.empty());
    std::fprintf(stderr, "gxf: executed=%llu pc=%llx x9=%llx halted=%d err=%s\n",
                 (unsigned long long)executed, (unsigned long long)regs.pc,
                 (unsigned long long)regs.x[9], regs.halted, err.c_str());
    CHECK(regs.halted);              /* the HLT after GENTER proves the resume PC */
    CHECK(regs.x[9] == 0x77u);       /* the guarded entry really executed */
    CHECK(engine.pstate() == 0x3c5u); /* GEXIT restored the saved PSTATE */
    CHECK(regs.sp == 0x40080000ULL); /* SP_GL1 saved and restored */

    uint64_t v = 0;
    /* Outside the guarded world C10_0..C10_7 are *views* of the standard EL1 registers
     * (QEMU apple-virt.c:1128-1135): reading them after GEXIT must return the EL1 values
     * that GEXIT restored, not a private bank. */
    uint64_t elr_el1 = 0, spsr_el1 = 0, esr_el1 = 0;
    CHECK(engine.sysreg_read(0xc201, &elr_el1));
    CHECK(engine.sysreg_read(0xc200, &spsr_el1));
    CHECK(engine.sysreg_read(0xc290, &esr_el1));
    CHECK(engine.sysreg_read(kMsrElrGl1, &v));
    CHECK(v == elr_el1);
    CHECK(engine.sysreg_read(kMsrSpsrGl1, &v));
    CHECK(v == spsr_el1);
    CHECK(engine.sysreg_read(kMsrEsrGl1, &v));
    CHECK(v == esr_el1);
    CHECK(engine.sysreg_read(kMsrGxfStatus, &v));
    CHECK((v & 1u) == 0u); /* GEXIT cleared the guarded bit */
    CHECK(engine.sysreg_read(0xc080, &v)); /* SCTLR not swapped by in-band GENTER */
    CHECK(v == 0x30c50838ULL);
}

void test_enter_saves_sp_gl1()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    /* movz x0, #0x4009, lsl #16 ; add sp, x0, #0 ; genter #0 */
    const uint32_t kMovzX0Hi = 0xd2a00000u | (0x4009u << 5);
    const uint32_t kMovSpX0 = 0x9100001fu;
    f.put32(kCode + 0x00, kMovzX0Hi);
    f.put32(kCode + 0x04, kMovSpX0);
    f.put32(kCode + 0x08, genter(0));
    f.put32(kEnter + 0x00, kHlt); /* stop inside the guarded world */
    engine.activate();
    CHECK(engine.sysreg_write(kMsrGxfEnter, kEnter));
    regs.pc = kCode;
    uint64_t executed = 0;
    std::string err;
    CHECK(engine.run(10, &executed, &err) == 0);
    uint64_t v = 0;
    /* TCG keeps SP_GL1 and SP_EL1 apart: GENTER preserves the unguarded stack in SP_EL1
     * and enters GL1 on its own bank, which is still zero on the first entry. */
    CHECK(engine.sysreg_read(0xe208, &v));
    CHECK(v == 0x40090000ULL);
    CHECK(engine.sysreg_read(kMsrSpGl1, &v));
    CHECK(v == 0x0ULL);
    CHECK(regs.sp == 0);

    /* A full round trip must not leak the guarded stack into SP_EL1 (regression: an earlier
     * GENTER copied SP_GL1 into SP_EL1, so iBoot2's handler resumed on the guarded stack). */
    f.put32(kCode + 0x04, kHlt);  /* GEXIT resumes at pc+4 */
    f.put32(kEnter + 0x00, kGexit);
    f.put32(kEnter + 0x04, kHlt);
    regs.pc = kEnter;
    regs.halted = 0;
    CHECK(engine.run(4, &executed, &err) == 0);
    CHECK(regs.halted);
    CHECK(regs.sp == 0x40090000ULL); /* back on the unguarded stack */
    CHECK(engine.sysreg_read(0xe208, &v));
    CHECK(v == 0x40090000ULL); /* SP_EL1 still the guest's own value */
}

/* M1.22: SPTM hands control to TXM with `eret` from GL1 (ELR_GL1/SPSR_GL1 = 0x13c0), and
 * TXM's first SVC from GL0 must come back through VBAR_GL1.  This is the exact round trip
 * that used to read the stale unguarded ELR_EL1 (= 0) and jump to PC 0. */
void test_guarded_eret_to_gl0_and_svc_back()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    engine.activate();
    CHECK(engine.sysreg_write(0xc600, kVec)); /* VBAR_EL1 (unguarded world) */
    CHECK(engine.sysreg_write(kMsrGxfEnter, kEnter));
    constexpr uint32_t kEret = 0xd69f03e0u;
    constexpr uint32_t kSvc0 = 0xd4000001u;
    constexpr uint64_t kEl0 = kRamBase + 0x30000ULL;
    f.put32(kCode + 0x00, genter(3));
    f.put32(kCode + 0x04, kHlt);
    f.put32(kEnter + 0x00, kHlt);  /* GL1 landing pad */
    f.put32(kEnter + 0x04, kEret); /* GL1 -> GL0 */
    f.put32(kEl0 + 0x00, kSvc0);   /* first GL0 syscall */
    f.put32(kVec + 0x400, kHlt);   /* GL0's SVC vectors through VBAR_GL1 + 0x400 */

    uint64_t executed = 0;
    std::string err;
    regs.pc = kCode;
    CHECK(engine.run(6, &executed, &err) == 0);
    CHECK(regs.halted); /* inside GL1 */

    /* Program the GL1 exit frame exactly like SPTM 0x98d14..0x98d8c. */
    CHECK(engine.sysreg_write(kMsrVbarGl1, kVec));
    CHECK(engine.sysreg_write(kMsrElrGl1, kEl0));
    CHECK(engine.sysreg_write(kMsrSpsrGl1, 0x13c0u)); /* EL0t, DAIF masked */

    regs.pc = kEnter + 0x04;
    regs.halted = 0;
    /* The eret reads ELR_GL1 (not the zeroed ELR_EL1), lands at kEl0 in GL0 and the SVC it
     * finds there is delivered through VBAR_GL1 + 0x400 -- the EL0 vector group, which only
     * matches if the return really entered GL0. */
    CHECK(engine.run(6, &executed, &err) == 0);
    CHECK(regs.pc == kVec + 0x400 || regs.pc == kVec + 0x400 + 4);
}

/* GENTER at EL0 and GENTER while guarded are UNDEF; both go through the guest vector. */
void test_undefined_cases()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);
    f.put32(kVec + 0x200, kHlt); /* undefined from EL1 */
    engine.activate();
    CHECK(engine.sysreg_write(0xc600, kVec)); /* VBAR_EL1 */
    CHECK(engine.sysreg_write(kMsrGxfEnter, kEnter));
    f.put32(kCode + 0x00, genter(1));
    f.put32(kCode + 0x04, kHlt);

    uint64_t executed2 = 0;
    std::string err2;

    /* Phase 1: enter the guarded world and stop there. */
    f.put32(kEnter + 0x00, kHlt);
    regs = CpuRegs{};
    regs.pc = kCode;
    CHECK(engine.run(6, &executed2, &err2) == 0);
    CHECK(regs.halted);

    /* The guarded world vectors through VBAR_GL1, which can only be programmed from inside
     * GL1 (SPTM does exactly this at 0xa3838). */
    CHECK(engine.sysreg_write(kMsrVbarGl1, kVec));

    /* Phase 2: a second GENTER while already guarded is UNDEF from EL1. */
    f.put32(kEnter + 0x00, genter(2));
    f.put32(kEnter + 0x04, kHlt);
    regs.pc = kEnter;
    regs.halted = 0;
    CHECK(engine.run(6, &executed2, &err2) == 0);
    CHECK(regs.pc == kVec + 0x200 || regs.pc == kVec + 0x200 + 4);

    /* GEXIT while unguarded -> undefined from EL1.  A fresh engine: the previous case left
     * this one inside the guarded world (GENTER succeeded before the nested UNDEF). */
    Fixture f2;
    CpuRegs regs3{};
    P2Engine engine2(&f2.ops, &regs3);
    f2.put32(kVec + 0x200, kHlt);
    f2.put32(kCode + 0x00, kGexit);
    engine2.activate();
    CHECK(engine2.sysreg_write(0xc600, kVec));
    regs3.pc = kCode;
    CHECK(engine2.run(6, &executed2, &err2) == 0);
    CHECK(regs3.halted);
    CHECK(regs3.pc == kVec + 0x200 || regs3.pc == kVec + 0x200 + 4);
}

} // namespace

int main()
{
    test_decode();
    test_msr_bank();
    test_enter_exit_round_trip();
    test_enter_saves_sp_gl1();
    test_undefined_cases();
    test_guarded_eret_to_gl0_and_svc_back();

    std::printf("p2_gxf_inband_test: %s (%d checks, %d failures)\n",
                g_failures == 0 ? "PASS" : "FAIL", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
