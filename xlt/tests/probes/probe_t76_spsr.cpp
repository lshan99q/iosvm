
#include "libxlt.h"
#include "p2.h"
#include "xlt.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
using namespace xlt;
uint32_t enc_b(int32_t insn_offset)
{
    return 0x14000000u | (static_cast<uint32_t>(insn_offset) & 0x03ffffffu);
}
uint32_t enc_blr(uint32_t rn)
{
    return 0xd63f0000u | ((rn & 31u) << 5);
}
uint32_t enc_ldr_lit64(uint32_t rt, int32_t insn_offset)
{
    return 0x58000000u | ((static_cast<uint32_t>(insn_offset) & 0x7ffffu) << 5) | (rt & 31u);
}
uint32_t enc_str_uoff32_reg(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xb9000000u | (((byte_off / 4u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_add_reg64(uint32_t rd, uint32_t rn, uint32_t rm)
{
    return 0x8b000000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}
uint32_t enc_sub_imm_s(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0xf1000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_cbnz64(uint32_t rt, int32_t insn_offset)
{
    uint32_t imm19 = static_cast<uint32_t>(insn_offset) & 0x7ffffu;
    return 0xb5000000u | (imm19 << 5) | (rt & 31u);
}

uint32_t enc_movz(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xd2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_movk(uint32_t rd, uint16_t imm, uint32_t hw)
{
    return 0xf2800000u | (hw << 21) | (static_cast<uint32_t>(imm) << 5) | (rd & 31u);
}
uint32_t enc_add_imm(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0x91000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_sub_imm(uint32_t rd, uint32_t rn, uint16_t imm12)
{
    return 0xd1000000u | (static_cast<uint32_t>(imm12 & 0xfffu) << 10) | ((rn & 31u) << 5) |
           (rd & 31u);
}
uint32_t enc_adds_xzr_xzr_xzr()
{
    /* adds xzr, xzr, xzr (shifted register: Rn=31 is XZR) -> Z=1, N=C=V=0 (0x40000000) */
    return 0xab1f03ffu;
}
uint32_t enc_str_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9000000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_ldr_uoff64(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xf9400000u | (((byte_off / 8u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_str_uoff32(uint32_t rt, uint32_t rn, uint32_t byte_off)
{
    return 0xb9000000u | (((byte_off / 4u) & 0xfffu) << 10) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_msr(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5100000u | ((op0 & 1u) << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}
uint32_t enc_mrs(uint32_t op0, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint32_t rt)
{
    return 0xd5300000u | ((op0 & 1u) << 19) | ((op1 & 7u) << 16) | ((crn & 15u) << 12) |
           ((crm & 15u) << 8) | ((op2 & 7u) << 5) | (rt & 31u);
}
uint32_t enc_svc(uint16_t imm16)
{
    return 0xd4000001u | (static_cast<uint32_t>(imm16) << 5);
}
uint32_t enc_dc_zva(uint32_t rt)
{
    return 0xd50b7420u | (rt & 31u);
}
uint32_t enc_at_s1e1r(uint32_t rt)
{
    /* SYS #0, c7, c8, #0, Xt -> AT S1E1R */
    return 0xd5087800u | (rt & 31u);
}
uint32_t enc_ldadd64(uint32_t rs, uint32_t rn, uint32_t rt)
{
    /* LDADD Xs, Xt, [Xn]: 0xf8200000 | (rs<<16) | (rn<<5) | rt */
    return 0xf8200000u | ((rs & 31u) << 16) | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_cbz64(uint32_t rt, int32_t insn_offset)
{
    uint32_t imm19 = static_cast<uint32_t>(insn_offset) & 0x7ffffu;
    return 0xb4000000u | (imm19 << 5) | (rt & 31u);
}
uint32_t enc_msr_daifclr(uint32_t imm4)
{
    return 0xd50340ffu | ((imm4 & 0xfu) << 8);
}
uint32_t enc_msr_pan(uint32_t imm1)
{
    /* MSR PAN, #imm: 0xd500409f | ((imm1 & 1) << 8) */
    return 0xd500409fu | ((imm1 & 1u) << 8);
}
uint32_t enc_ldxr64(uint32_t rt, uint32_t rn)
{
    /* LDXR Xt, [Xn]: 0xc85f7c00 | (rn << 5) | rt */
    return 0xc85f7c00u | ((rn & 31u) << 5) | (rt & 31u);
}
uint32_t enc_stxr64(uint32_t rs, uint32_t rt, uint32_t rn)
{
    /* STXR Ws, Xt, [Xn]: 0xc8007c00 | (rs << 16) | (rn << 5) | rt */
    return 0xc8007c00u | ((rs & 31u) << 16) | ((rn & 31u) << 5) | (rt & 31u);
}

void emit_mov64(std::vector<uint32_t> &code, uint32_t rd, uint64_t val)
{
    code.push_back(enc_movz(rd, static_cast<uint16_t>(val & 0xffffu), 0));
    if ((val >> 16) & 0xffffu)
        code.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 16) & 0xffffu), 1));
    if ((val >> 32) & 0xffffu)
        code.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 32) & 0xffffu), 2));
    if ((val >> 48) & 0xffffu)
        code.push_back(enc_movk(rd, static_cast<uint16_t>((val >> 48) & 0xffffu), 3));
}


static uint64_t dummy_read(void*,uint64_t,unsigned){return 0;}
static void dummy_write(void*,uint64_t,uint64_t,unsigned){}
static void test_semihost(void*,CpuRegs*r){r->halted=1; r->exit_code=r->x[0];}
static void test_fatal(void*,const char*m,int c){std::fprintf(stderr,"fatal %s %d\n",m?m:"?",c);std::abort();}
static const uint64_t kBase=0x40000000ULL; static const uint64_t kSize=8ULL<<20;
static const uint64_t kCode=0x40001000ULL, kVbar=0x40008000ULL, kL1=0x40010000ULL, kL2=0x40014000ULL, kL3=0x40018000ULL;
static const uint64_t kRw=0x40020000ULL, kRo=0x40024000ULL, kUn=0x40028000ULL, kStack=0x40030000ULL;
static std::vector<uint8_t> ram;
static void w64(uint64_t a, uint64_t v){std::memcpy(ram.data()+(a-kBase),&v,8);}
static uint64_t r64(uint64_t a){uint64_t v=0;std::memcpy(&v,ram.data()+(a-kBase),8);return v;}
static void wcode(uint64_t a, const std::vector<uint32_t>&v){for(size_t i=0;i<v.size();i++)std::memcpy(ram.data()+(a-kBase)+i*4,&v[i],4);}
static void setup(){
    w64(kL1+0*8, 0x40014000ULL|3ULL);       /* L1[0] -> L2 */
    w64(kL2+0x20*8, 0x40018000ULL|3ULL);    /* L2[0x20] -> L3 */
    for(uint64_t i=0;i<0x40;i++){
        uint64_t pa=kBase+i*0x4000ULL;
        uint64_t d=pa|(1ULL<<10)|(3ULL<<8)|3ULL;
        if(pa==kRo) d|=1ULL<<7;
        if(pa==kUn) d=0;
        w64(kL3+i*8,d);
    }
}

static uint32_t enc_add_imm_sp(uint32_t rn)
{
    /* add sp, Xrn, #0 -> rd=31 (SP) */
    return 0x91000000u | ((rn & 31u) << 5) | 31u;
}
static uint32_t enc_msr_spsel0() { return 0xd50040bfu; }
static uint32_t enc_msr_pan1() { return 0xd500419fu; }

static void emit_setup_regs(std::vector<uint32_t> &c, uint64_t memcpy_addr, uint64_t pc)
{
    emit_mov64(c, 0, kUn);
    emit_mov64(c, 1, kRw);
    emit_mov64(c, 2, 0x3b9);
    emit_mov64(c, 3, 0);
    emit_mov64(c, 4, kRw + 0x100);
    int32_t off = (int32_t)((int64_t)(memcpy_addr - pc) / 4);
    c.push_back(enc_b(off));
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "el1h";
    bool el1t = !strcmp(mode, "el1t") || !strcmp(mode, "el1t_pan");
    bool pan = !strcmp(mode, "el1t_pan") || !strcmp(mode, "in_exc_pan") || !strcmp(mode, "in_exc_el1h");
    bool in_exc = !strcmp(mode, "in_exc") || !strcmp(mode, "in_exc_el1h");
    bool in_exc_el1t = !strcmp(mode, "in_exc");
    bool repro = !strcmp(mode, "repro");
    if (repro) { el1t = true; pan = true; }
    ram.assign(kSize, 0);
    setup();
    const uint64_t kMemcpy = kCode + 0x400;
    std::vector<uint32_t> c;
    emit_mov64(c, 20, kVbar); c.push_back(enc_msr(1, 0, 12, 0, 0, 20));
    emit_mov64(c, 20, 0xffULL); c.push_back(enc_msr(1, 0, 10, 2, 0, 20));
    emit_mov64(c, 20, 25ULL | (2ULL << 14)); c.push_back(enc_msr(1, 0, 2, 0, 2, 20));
    emit_mov64(c, 20, kL1); c.push_back(enc_msr(1, 0, 2, 0, 0, 20));
    c.push_back(0xd5033f9fu); c.push_back(0xd5033fdfu);
    c.push_back(enc_mrs(1, 0, 1, 0, 0, 20));
    emit_mov64(c, 21, 1ULL); c.push_back(0xaa150294u);
    c.push_back(enc_msr(1, 0, 1, 0, 0, 20)); c.push_back(0xd5033fdfu);
    /* mode-specific lead-in */
    if (!in_exc) {
        if (el1t || pan) { emit_mov64(c, 28, kStack); }
        if (pan) c.push_back(enc_msr_pan1());
        if (el1t) {
            c.push_back(enc_msr_spsel0());
            c.push_back(enc_add_imm_sp(28));
        }
        /* pc after this sequence: compute current address */
        uint64_t next_pc = kCode + 4 * (c.size() + 6);
        emit_setup_regs(c, kMemcpy, next_pc);
    } else {
        emit_mov64(c, 28, kStack);
        c.push_back(enc_svc(1));
    }
    wcode(kCode, c);
    /* memcpy bytes at kMemcpy */
    std::vector<uint32_t> mb;
    const uint32_t kbuf[]={0xd503237f,0xa9bf7bfd,0x910003fd,0xcb010003,0xeb02007f,0x54000643,0xaa0003e3,0xf101005f,0x54000483,0x91008063,0x927be863,0xa940342c,0xa9413c2e,0xcb000065,0x8b050021,0xa9402428,0xa9412c2a,0x91008021,0xcb050042,0xa900340c};
    for (uint32_t w : kbuf) mb.push_back(w);
    mb.push_back(0xd4400000u); /* hlt after fault should not reach here */
    wcode(kMemcpy, mb);

    /* record handler (used at vbar+0 for EL1t, or vbar+0x200 in non in_exc modes) */
    std::vector<uint32_t> rec;
    emit_mov64(rec, 24, kRw + 0x100);
    rec.push_back(enc_mrs(1, 0, 5, 2, 0, 27)); rec.push_back(enc_str_uoff64(27, 24, 0));
    rec.push_back(enc_mrs(1, 0, 6, 0, 0, 27)); rec.push_back(enc_str_uoff64(27, 24, 8));
    rec.push_back(enc_mrs(1, 0, 4, 0, 1, 27)); rec.push_back(enc_str_uoff64(27, 24, 16));
    rec.push_back(enc_mrs(1, 0, 4, 0, 0, 27)); rec.push_back(enc_str_uoff64(27, 24, 24));
    rec.push_back(enc_movz(0, 0, 0)); rec.push_back(0xd4400000u);
    if (repro) {
        /* handler that records, then restores SPSR via MSR SPSR_EL1 and ERETs:
         * the re-fault's SPSR shows whether the MSR round trip preserved NZCV. */
        std::vector<uint32_t> h;
        emit_mov64(h, 24, kRw + 0x100);                         /* 0,1 */
        h.push_back(enc_ldr_uoff64(25, 24, 0x180));            /* 2 */
        const int cbnz_idx = (int)h.size();
        h.push_back(enc_cbnz64(25, 0));                        /* 3 patched */
        h.push_back(enc_mrs(1, 0, 5, 2, 0, 27)); h.push_back(enc_str_uoff64(27, 24, 0));
        h.push_back(enc_mrs(1, 0, 6, 0, 0, 27)); h.push_back(enc_str_uoff64(27, 24, 8));
        h.push_back(enc_mrs(1, 0, 4, 0, 1, 27)); h.push_back(enc_str_uoff64(27, 24, 16));
        h.push_back(enc_mrs(1, 0, 4, 0, 0, 27)); h.push_back(enc_str_uoff64(27, 24, 24));
        h.push_back(enc_movz(25, 1, 0)); h.push_back(enc_str_uoff64(25, 24, 0x180));
        h.push_back(enc_mrs(3, 0, 4, 0, 0, 27));               /* mrs x27, spsr_el1 */
        h.push_back(enc_msr(3, 0, 4, 0, 0, 27));               /* msr spsr_el1, x27 */
        h.push_back(0xd69f03e0u);                              /* eret */
        const int second_idx = (int)h.size();
        h.push_back(enc_mrs(1, 0, 5, 2, 0, 27)); h.push_back(enc_str_uoff64(27, 24, 0x120));
        h.push_back(enc_mrs(1, 0, 6, 0, 0, 27)); h.push_back(enc_str_uoff64(27, 24, 0x128));
        h.push_back(enc_mrs(1, 0, 4, 0, 1, 27)); h.push_back(enc_str_uoff64(27, 24, 0x130));
        h.push_back(enc_mrs(1, 0, 4, 0, 0, 27)); h.push_back(enc_str_uoff64(27, 24, 0x138));
        h.push_back(enc_movz(0, 0, 0)); h.push_back(0xd4400000u);
        h[cbnz_idx] = enc_cbnz64(25, second_idx - cbnz_idx);
        wcode(kVbar + 0, h);
        wcode(kVbar + 0x200, rec);
    } else {
        /* EL1t vector at vbar+0: always record handler */
        wcode(kVbar + 0, rec);
    }
    if (!in_exc) {
        wcode(kVbar + 0x200, rec);
    } else {
        /* EL1h sync handler for the SVC: switch to EL1t (+PAN) and jump to memcpy */
        std::vector<uint32_t> h;
        if (pan) h.push_back(enc_msr_pan1());
        if (in_exc_el1t) {
            h.push_back(enc_msr_spsel0());
            h.push_back(enc_add_imm_sp(28));
        }
        uint64_t next_pc = kVbar + 0x200 + 4 * (h.size() + 6);
        emit_setup_regs(h, kMemcpy, next_pc);
        wcode(kVbar + 0x200, h);
    }

    HostOps ops{}; ops.ram=ram.data(); ops.ram_base=kBase; ops.ram_size=kSize;
    ops.read_mem=dummy_read; ops.write_mem=dummy_write; ops.semihost=test_semihost; ops.fatal=test_fatal;
    CpuRegs regs{}; regs.pc=kCode; regs.sp=kStack;
    setenv("XLT_JIT_MMU","1",1); setenv("XLT_JIT_THRESHOLD","1",1);
    setenv("XLT_EXC_TRACE","1",1);
    LibXlt lib(ops); std::string err; Stats st{};
    bool ok=lib.init(&err);
    int rc=-1;
    if (ok) rc=lib.run(&regs, 400000, false, &st, &err);
    std::printf("MODE=%s init=%d rc=%d err=%s pc=%llx sp=%llx x0=%llx x1=%llx x2=%llx x3=%llx\n",
        mode, (int)ok, rc, err.c_str(), (unsigned long long)regs.pc,
        (unsigned long long)regs.sp, (unsigned long long)regs.x[0],
        (unsigned long long)regs.x[1], (unsigned long long)regs.x[2], (unsigned long long)regs.x[3]);
    std::printf("REC1 esr=%llx far=%llx elr=%llx spsr=%llx\n",
        (unsigned long long)r64(kRw+0x100),(unsigned long long)r64(kRw+0x108),
        (unsigned long long)r64(kRw+0x110),(unsigned long long)r64(kRw+0x118));
    if (repro)
        std::printf("REC2 esr=%llx far=%llx elr=%llx spsr=%llx\n",
            (unsigned long long)r64(kRw+0x120),(unsigned long long)r64(kRw+0x128),
            (unsigned long long)r64(kRw+0x130),(unsigned long long)r64(kRw+0x138));
    std::printf("nzcv_after=%08x\n", regs.nzcv);
    return 0;
}
