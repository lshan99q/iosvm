// SPDX-License-Identifier: MIT
/*
 * p2_exc_bookkeeping_test.cpp — M1.31e: guarded-world exception bookkeeping.
 *
 * Real-machine evidence (t72): the guest runs a GL0 SVC into the GL1 vector, the handler
 * returns with the Apple GXF_ERET HVC (0x1341, QEMU virt_eret_fast), and the engine left
 * in_exception set.  Every later un-guarded fault was then reported as a "nested exception"
 * and the nested counter could park the vCPU.  This test builds the smallest guest that
 * reproduces that shape and asserts that no "nested exception" is reported after the
 * exception return:
 *
 *   kCode (EL1h, unguarded): hvc #0x1420  (Apple GXF GENTER -> guarded GL1 at kEnter)
 *   kEnter (GL1):            hvc sysreg write ELR_GL11 = kGl0
 *                            hvc sysreg write SPSR_GL11 = 0 (EL0t)
 *                            eret                        -> GL0 at kGl0
 *   kGl0 (GL0, EL0):         svc #0                      -> GL1 vector +0x400
 *   vector +0x400 (GL1):     hvc #0x1341  (GXF_ERET)     -> back to ELR_GL11 (kGl0)
 *
 * With the bookkeeping clear the SVC loop keeps taking GL0 exceptions without a single
 * "nested exception" line; before the fix each iteration after the first was flagged.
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
constexpr uint64_t kEnter = kRamBase + 0x20000ULL; /* GXF_ENTER_EL1 */
constexpr uint64_t kGl0 = kRamBase + 0x30000ULL;   /* GL0 (guarded EL0) entry */
constexpr uint64_t kVec = kRamBase + 0x80000ULL;   /* VBAR_EL1 (unguarded) */
constexpr uint64_t kVecGl1 = kRamBase + 0x90000ULL; /* VBAR_GL1 (guarded) */

/* Apple impdef sysreg keys (S3_6_C15_Cn_Cm_op2). */
constexpr uint32_t kMsrGxfEnter = 0xf7c1;
constexpr uint32_t kMsrVbarGl1 = 0xf7d2;
constexpr uint32_t kMsrSpsrGl1 = 0xf7d3;
constexpr uint32_t kMsrElrGl1 = 0xf506;

/* Apple GXF control immediates (apple_virt_hvc.h). */
constexpr uint32_t hvc(uint32_t imm) { return 0xd4000002u | ((imm & 0xffffu) << 5); }
constexpr uint32_t kHvcGenter = hvc(0x1420);
constexpr uint32_t kHvcGexit = hvc(0x1400);
constexpr uint32_t kHvcGxfEret = hvc(0x1341);
constexpr uint32_t kSvc0 = 0xd4000001u; /* svc #0 */
constexpr uint32_t kEret = 0xd69f03e0u;
constexpr uint32_t kHlt = 0xd4400000u;

/* movz/movk xN, #imm16 (hw). */
constexpr uint32_t movz(uint32_t rt, uint16_t imm)
{
    return 0xd2800000u | (static_cast<uint32_t>(imm) << 5) | rt;
}
constexpr uint32_t movk(uint32_t rt, uint16_t imm, unsigned hw)
{
    return 0xf2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | rt;
}
constexpr uint32_t movz_hw(uint32_t rt, uint16_t imm, unsigned hw)
{
    return 0xd2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | rt;
}
/* hvc #<sysreg imm>: bit15 = sysreg access, [14:6] vreg, [5] 1=MRS/0=MSR, [4:0] Xt. */
constexpr uint32_t hvc_sysreg_write(unsigned vreg, unsigned rt)
{
    return hvc(0x8000u | (vreg << 6) | rt);
}
constexpr uint32_t hvc_sysreg_read(unsigned vreg, unsigned rt)
{
    return hvc(0x8000u | (vreg << 6) | (1u << 5) | rt);
}
/* vreg numbers (p2.cpp kVreg*): 12=VBAR_GL11, 13=SPSR_GL11, 15=ELR_GL11. */
constexpr unsigned kVregVbarGl11 = 12;
constexpr unsigned kVregSpsrGl11 = 13;
constexpr unsigned kVregElrGl11 = 15;
/* ldr x0, [x1] (unsigned offset 0). */
constexpr uint32_t kLdrX0X1 = 0xf9400020u;
/* cmp x2, #0x40: C=1, Z=0 when x2=0x3b9 (the instruction at kc 0x8ca8bec). */
constexpr uint32_t kCmpX2Imm40 = 0xf101005fu;
constexpr uint32_t kMsrNzcvX0 = 0xd51b4200u; /* msr nzcv, x0 */
constexpr uint32_t kMrsNzcvX0 = 0xd53b4200u; /* mrs x0, nzcv */
constexpr uint32_t kMsrPan1 = 0xd500419fu;   /* msr pan, #1 */
constexpr uint32_t kMsrSpsel0 = 0xd50040bfu; /* msr spsel, #0 -> EL1t */

void dummy_fatal(void *, const char *msg, int code)
{
    std::fprintf(stderr, "p2_exc_bookkeeping_test fatal (%d): %s\n", code, msg);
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

std::string read_file(const char *path)
{
    std::string out;
    std::FILE *f = std::fopen(path, "rb");
    if (f == nullptr)
        return out;
    char buf[4096];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
        out.append(buf, n);
    std::fclose(f);
    return out;
}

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

/* GL0 SVC -> GL1 handler GXF_ERET returns to the SVC (loop).  No "nested exception" may be
 * reported: the HVC exception return ends the handler exactly like an architectural ERET. */
void test_gl0_svc_gxf_eret_not_nested()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    /* kCode (EL1h, unguarded): GENTER -> guarded GL1 at kEnter. */
    f.put32(kCode, kHvcGenter);

    /* kEnter (GL1, EL1h): set ELR_GL11/SPSR_GL11 through the Apple sysreg HVCs, then ERET
     * into GL0. */
    uint64_t enter = kEnter;
    emit_mov64(f, enter, 2, kGl0);
    f.put32(enter, hvc_sysreg_write(kVregElrGl11, 2));
    enter += 4;
    f.put32(enter, movz(2, 0)); /* SPSR_GL11 = 0: EL0t, AArch64, DAIF clear */
    enter += 4;
    f.put32(enter, hvc_sysreg_write(kVregSpsrGl11, 2));
    enter += 4;
    emit_mov64(f, enter, 3, kVecGl1);
    f.put32(enter, hvc_sysreg_write(kVregVbarGl11, 3)); /* guarded vectors need VBAR_GL1 */
    enter += 4;
    f.put32(enter, kEret);
    enter += 4;
    f.put32(enter, kHlt);

    /* kGl0 (GL0, EL0): a ladder of svc #0; the GXF_ERET of each SVC returns to the
     * next instruction (ELR = svc_pc + 4), i.e. the next svc, until the HLT. */
    for (int i = 0; i < 16; ++i)
        f.put32(kGl0 + 4 * static_cast<uint64_t>(i), kSvc0);
    f.put32(kGl0 + 0x40, kHlt);

    /* GL1 vector +0x400 (lower EL, AArch64, synchronous): GXF_ERET returns to ELR_GL11. */
    f.put32(kVecGl1 + 0x400, kHvcGxfEret);
    f.put32(kVecGl1 + 0x404, kHlt);
    f.put32(kVec + 0x400, kHlt); /* unguarded vector: must never be reached here */

    CHECK(engine.sysreg_write(kMsrGxfEnter, kEnter));
    CHECK(engine.sysreg_write(kMsrVbarGl1, kVecGl1));
    CHECK(engine.sysreg_write(0xc600, kVec));     /* VBAR_EL1 */
    CHECK(engine.sysreg_write(0xc080, 0x30c50838ULL)); /* SCTLR_EL1: M=0 */
    engine.activate();

    regs.pc = kCode;
    regs.sp = 0x40080000ULL;
    uint64_t executed = 0;
    std::string err;
    /* Enough instructions for the SVC -> GXF_ERET cycle to repeat several times. */
    CHECK(engine.run(400, &executed, &err) == 0);
    CHECK(err.empty());

    const std::string out = read_file("/tmp/xlt-exc-bookkeeping-test.stderr");
    if (out.find("nested exception") != std::string::npos) {
        std::fprintf(stderr, "FAIL: nested exception reported after GXF_ERET:\n%s\n", out.c_str());
        ++g_failures;
    }
    g_checks++;
    /* The guest ran the whole svc ladder and stopped on the trailing HLT. */
    CHECK(regs.pc == kGl0 + 0x40);
    CHECK(regs.halted);
    std::fprintf(stderr, "exc: executed=%llu pc=%llx guarded=%d pstate=%x err=%s\n",
                 (unsigned long long)executed, (unsigned long long)regs.pc,
                 engine.guarded() ? 1 : 0, engine.pstate(), err.c_str());
}

/* Same guarded exit through the in-band GEXIT hint instruction: after GEXIT the unguarded
 * EL1 sync fault must not be flagged nested either. */
void test_gxf_exit_then_el1_fault_not_nested()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    /* kCode (EL1h, unguarded): x1 = 0x50000000 (unmapped), GENTER, then after GEXIT resumes at
     * kCode+0x0c: ldr x0,[x1] -> unguarded EL1h data abort. */
    uint64_t code = kCode;
    emit_mov64(f, code, 1, 0x50000000ULL); /* movz/movk x1 */
    f.put32(kCode + 0x08, kHvcGenter);
    f.put32(kCode + 0x0c, kLdrX0X1);

    /* kEnter (GL1): GEXIT immediately (the HVC form used by the apple-virt ABI). */
    f.put32(kEnter, kHvcGexit);
    f.put32(kEnter + 4, kHlt);

    /* Unguarded EL1h sync vector: halt. */
    f.put32(kVec + 0x200, kHlt);

    CHECK(engine.sysreg_write(kMsrGxfEnter, kEnter));
    CHECK(engine.sysreg_write(kMsrVbarGl1, kVecGl1));
    CHECK(engine.sysreg_write(0xc600, kVec));
    CHECK(engine.sysreg_write(0xc080, 0x30c50838ULL));
    engine.activate();

    regs.pc = kCode;
    regs.sp = 0x40080000ULL;
    uint64_t executed = 0;
    std::string err;
    CHECK(engine.run(200, &executed, &err) == 0);
    CHECK(err.empty());

    const std::string out = read_file("/tmp/xlt-exc-bookkeeping-test.stderr");
    if (out.find("nested exception") != std::string::npos) {
        std::fprintf(stderr, "FAIL: nested exception reported after GEXIT:\n%s\n", out.c_str());
        ++g_failures;
    }
    g_checks++;
    /* The unguarded fault reached VBAR_EL1+0x200 (the HLT there stopped the run). */
    CHECK(regs.pc == kVec + 0x200 || regs.pc == kVec + 0x200 + 4);
    CHECK(regs.halted);
    CHECK(!engine.guarded());
}

/* t75 oracle: the five memcpy data aborts at kc 0x8ca8c1c take an EL1t exception whose
 * SPSR_EL1 is 0x204013c4 (NZCV=0x20000000 from "cmp x2, #0x40" = 0x8ca8bec, PAN, SSBS,
 * DAIF masked, EL1t).  Build that exact state: EL1t, PAN=1, SCTLR_EL1.DSSBS (bit 44)
 * controls the SSBS bit, C=1 from the cmp, then faulting load. */
void test_el1t_fault_spsr_oracle(bool dssbs)
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    /* Start in EL1h, take a same-EL SVC first: exception entry derives PSTATE.SSBS
     * from SCTLR_EL1.DSSBS (so with DSSBS=1 the kernel context carries SSBS=1 into the
     * later fault, exactly like TCG's memcpy SPSR).  The +0x200 handler then drops to
     * EL1t, sets PAN, sets C=1 and faults. */
    uint64_t code = kCode;
    f.put32(code, movz_hw(1, 0x5000, 1)); code += 4; /* x1 = 0x50000000 (unmapped) */
    f.put32(code, movz(2, 0x3b9)); code += 4;
    f.put32(code, kSvc0); code += 4; /* enter EL1h vector +0x200 */
    f.put32(code, kHlt);

    uint64_t handler = kVec + 0x200;
    f.put32(handler, kMsrPan1); handler += 4;
    f.put32(handler, kMsrSpsel0); handler += 4; /* EL1t (keeps PSTATE.SSBS/PAN) */
    f.put32(handler, kCmpX2Imm40); handler += 4; /* NZCV = C=1, Z=0, N=0, V=0 */
    const uint64_t fault_pc = handler;
    f.put32(handler, kLdrX0X1); handler += 4;
    f.put32(handler, kHlt);

    /* EL1t sync vector = VBAR_EL1 + 0x000. */
    f.put32(kVec + 0, 0xd538400au);  /* mrs x10, spsr_el1 */
    f.put32(kVec + 4, 0xd538520bu);  /* mrs x11, esr_el1 */
    f.put32(kVec + 8, 0xd538402cu);  /* mrs x12, elr_el1 */
    f.put32(kVec + 12, 0xd53b420du); /* mrs x13, nzcv */
    f.put32(kVec + 16, kHlt);

    CHECK(engine.sysreg_write(0xc600, kVec)); /* VBAR_EL1 */
    CHECK(engine.sysreg_write(0xc080, 0x30c50838ULL | (dssbs ? (1ULL << 44) : 0ULL)));
    engine.activate();

    regs.pc = kCode;
    regs.sp = 0x40080000ULL;
    uint64_t executed = 0;
    std::string err;
    CHECK(engine.run(100, &executed, &err) == 0);
    CHECK(err.empty());

    const uint64_t want_spsr = 0x204003c4ULL | (dssbs ? 0x1000ULL : 0ULL);
    CHECK(regs.x[10] == want_spsr);        /* SPSR_EL1 */
    CHECK(regs.x[12] == fault_pc);         /* ELR_EL1 */
    CHECK(regs.x[11] == 0x96000046ULL);    /* ESR_EL1: EC 0x25, IL, iss 0x46 */
    CHECK(regs.x[13] == 0);                /* exception entry clears NZCV */
    CHECK(regs.halted);
    CHECK(((engine.pstate() & 0x1000u) != 0) == dssbs); /* SSBS follows DSSBS */
    CHECK((engine.pstate() & 0x3c0u) == 0x3c0u); /* DAIF masked */
}

/* GENTER saves the interrupted CPSR (NZCV included) in SPSR_GL11 and GEXIT restores it.
 * Before the fix SPSR_GL11 was pstate without NZCV, so a GXF round trip wiped the flags. */
void test_gxf_spsr_keeps_nzcv()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    uint64_t code = kCode;
    f.put32(code, movz_hw(0, 0x6000, 1)); code += 4; /* x0 = 0x60000000 (Z=1, C=1) */
    f.put32(code, kMsrNzcvX0); code += 4;
    f.put32(code, kHvcGenter); code += 4;
    f.put32(code, kMrsNzcvX0 | 11); code += 4; /* x11 = NZCV after GEXIT */
    f.put32(code, kHlt);

    uint64_t enter = kEnter;
    f.put32(enter, hvc_sysreg_read(kVregSpsrGl11, 10)); enter += 4;
    f.put32(enter, kHvcGexit); enter += 4;
    f.put32(enter, kHlt);

    CHECK(engine.sysreg_write(kMsrGxfEnter, kEnter));
    CHECK(engine.sysreg_write(kMsrVbarGl1, kVecGl1));
    CHECK(engine.sysreg_write(0xc600, kVec));
    CHECK(engine.sysreg_write(0xc080, 0x30c50838ULL)); /* SPAN=1, DSSBS=0, PAN=0 */
    engine.activate();

    regs.pc = kCode;
    regs.sp = 0x40080000ULL;
    uint64_t executed = 0;
    std::string err;
    CHECK(engine.run(100, &executed, &err) == 0);
    CHECK(err.empty());
    CHECK(regs.x[10] == 0x600003c5ULL); /* SPSR_GL11 = NZCV | EL1h | DAIF (PAN=0) */
    CHECK(regs.x[11] == 0x60000000ULL); /* GEXIT restored NZCV */
    CHECK(regs.halted);
}

/* Guarded-world exception return (HVC GXF_ERET) restores NZCV and SSBS from SPSR_GL1. */
void test_gxf_eret_restores_nzcv_and_ssbs()
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    f.put32(kCode, kHvcGenter);
    f.put32(kCode + 4, kHlt);

    uint64_t enter = kEnter;
    emit_mov64(f, enter, 2, 0xa00013c4ULL); /* NZCV=N|C, SSBS, EL0t, DAIF clear */
    f.put32(enter, hvc_sysreg_write(kVregSpsrGl11, 2)); enter += 4;
    emit_mov64(f, enter, 3, kGl0);
    f.put32(enter, hvc_sysreg_write(kVregElrGl11, 3)); enter += 4;
    f.put32(enter, hvc(0x1341)); enter += 4; /* GXF_ERET */
    f.put32(enter, kHlt);

    f.put32(kGl0, kMrsNzcvX0 | 11); /* mrs x11, nzcv */
    f.put32(kGl0 + 4, kHlt);

    CHECK(engine.sysreg_write(kMsrGxfEnter, kEnter));
    CHECK(engine.sysreg_write(kMsrVbarGl1, kVecGl1));
    CHECK(engine.sysreg_write(0xc600, kVec));
    CHECK(engine.sysreg_write(0xc080, 0x30c50838ULL));
    engine.activate();

    regs.pc = kCode;
    regs.sp = 0x40080000ULL;
    uint64_t executed = 0;
    std::string err;
    CHECK(engine.run(200, &executed, &err) == 0);
    CHECK(err.empty());
    CHECK(regs.x[11] == 0xa0000000ULL);             /* NZCV restored from SPSR_GL1 */
    CHECK((engine.pstate() & 0x13cfu) == 0x13c4u);  /* SSBS set, EL0t, DAIF clear */
    CHECK(!engine.guarded());
    CHECK(regs.halted);
}

/* t76 root cause: handler mrs x23, spsr_el1 -> msr spsr_el1, x2 must not shave NZCV
 * (bits 31:28) or SSBS (bit 12) off the SPSR, or the following eret loses C and every
 * later fault packs NZCV=0.  Fault once, round-trip SPSR through mrs/msr, eret back to
 * the faulting instruction, and check the second fault's SPSR. */
void test_msr_spsr_roundtrip_keeps_nzcv_and_ssbs(bool dssbs)
{
    Fixture f;
    CpuRegs regs{};
    P2Engine engine(&f.ops, &regs);

    uint64_t code = kCode;
    f.put32(code, movz_hw(1, 0x5000, 1)); code += 4; /* x1 = 0x50000000 (unmapped) */
    f.put32(code, movz(2, 0x3b9)); code += 4;
    f.put32(code, 0xaa1f03e9u); code += 4; /* mov x9, xzr (handler entry counter) */
    f.put32(code, kMsrPan1); code += 4;
    f.put32(code, kSvc0); code += 4; /* enter EL1h vector +0x200 (sets SSBS per DSSBS) */
    f.put32(code, kHlt);

    const uint64_t h = kVec + 0x200;
    f.put32(h + 0x00, 0x91000529u); /* add x9, x9, #1 */
    f.put32(h + 0x04, 0xf100053fu); /* cmp x9, #1 */
    f.put32(h + 0x08, 0x540000c0u); /* b.eq h+0x20 */
    f.put32(h + 0x0c, 0xf100093fu); /* cmp x9, #2 */
    f.put32(h + 0x10, 0x54000100u); /* b.eq h+0x30 */
    f.put32(h + 0x14, 0x1400000bu); /* b h+0x40 */
    f.put32(h + 0x18, 0xd503201fu); /* nop */
    f.put32(h + 0x1c, 0xd503201fu); /* nop */
    f.put32(h + 0x20, kCmpX2Imm40); /* NZCV = C=1, Z=0 */
    const uint64_t fault_pc = h + 0x24;
    f.put32(h + 0x24, 0xf9400020u); /* ldr x0, [x1] -> fault */
    f.put32(h + 0x28, kHlt);
    f.put32(h + 0x2c, 0xd503201fu);
    f.put32(h + 0x30, 0xd538400au); /* mrs x10, spsr_el1 */
    f.put32(h + 0x34, 0xd518400au); /* msr spsr_el1, x10 */
    f.put32(h + 0x38, kEret);       /* back to fault_pc with restored NZCV/SSBS */
    f.put32(h + 0x3c, 0xd503201fu);
    f.put32(h + 0x40, 0xd538400bu); /* mrs x11, spsr_el1 (2nd fault) */
    f.put32(h + 0x44, 0xd538402cu); /* mrs x12, elr_el1 */
    f.put32(h + 0x48, kHlt);

    CHECK(engine.sysreg_write(0xc600, kVec));
    CHECK(engine.sysreg_write(0xc080, 0x30c50838ULL | (dssbs ? (1ULL << 44) : 0ULL)));
    engine.activate();

    regs.pc = kCode;
    regs.sp = 0x40080000ULL;
    uint64_t executed = 0;
    std::string err;
    CHECK(engine.run(200, &executed, &err) == 0);
    CHECK(err.empty());

    const uint64_t want = 0x204003c5ULL | (dssbs ? 0x1000ULL : 0ULL);
    CHECK(regs.x[10] == want);       /* first fault SPSR captured by mrs */
    CHECK(regs.x[11] == want);       /* second fault SPSR keeps NZCV (C=1) + SSBS */
    CHECK(regs.x[12] == fault_pc);   /* ELR_EL1 = faulting instruction after eret */
    CHECK(regs.halted);
}

} // namespace

int main()
{
    /* Capture engine diagnostics so the test can assert on the nested-exception line. */
    if (std::freopen("/tmp/xlt-exc-bookkeeping-test.stderr", "w", stderr) == nullptr)
        return 2;

    test_gl0_svc_gxf_eret_not_nested();
    test_gxf_exit_then_el1_fault_not_nested();
    test_el1t_fault_spsr_oracle(false);
    test_el1t_fault_spsr_oracle(true);
    test_gxf_spsr_keeps_nzcv();
    test_gxf_eret_restores_nzcv_and_ssbs();
    test_msr_spsr_roundtrip_keeps_nzcv_and_ssbs(false);
    test_msr_spsr_roundtrip_keeps_nzcv_and_ssbs(true);

    std::fflush(stderr);
    if (g_failures != 0) {
        std::fprintf(stderr, "p2_exc_bookkeeping_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "p2_exc_bookkeeping_test: pass (%d checks)\n", g_checks);
    return 0;
}
