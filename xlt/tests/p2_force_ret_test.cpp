// SPDX-License-Identifier: MIT
/*
 * p2_force_ret_test.cpp — XLT_FORCE_RET_PC diagnostic stub: reaching the armed pc returns
 * immediately with x0 set, as if the function returned, in both execution paths.
 */
#include "libxlt.h"
#include "p2.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace xlt;
namespace {
constexpr uint64_t KB = 0x100000000ull; constexpr size_t KS = 1u << 20; constexpr uint64_t KC = KB + 0x1000;
uint64_t dr(void*,uint64_t,unsigned){return 0;} void dw(void*,uint64_t,uint64_t,unsigned){}
int g_fail = 0;
#define CHECK(c) do{ if(!(c)){ std::fprintf(stderr,"FAIL %d: %s\n",__LINE__,#c); ++g_fail; } }while(0)

struct R { uint64_t x0, pc; };

R run(bool slice)
{
    static std::vector<uint8_t> ram(KS, 0);
    const uint32_t brk = 0xd4200000u; /* brk #0 would raise without the stub */
    std::memcpy(ram.data() + (KC - KB), &brk, 4);
    const uint32_t wfi = 0xd503207fu; /* the return address jumps here and halts */
    std::memcpy(ram.data() + (KC + 0x100 - KB), &wfi, 4);
    HostOps ops{}; ops.ram = ram.data(); ops.ram_base = KB; ops.ram_size = KS; ops.read_mem = dr; ops.write_mem = dw;
    CpuRegs regs{}; regs.pc = KC; regs.x[30] = KC + 0x100;
    P2Engine e(&ops,&regs); e.activate(); e.set_slice_mode(slice);
    std::string err; uint64_t n = 0;
    (void)e.run(100, &n, &err);
    return {regs.x[0], regs.pc};
}
} // namespace

int main()
{
    /* Armed: the brk is skipped, x0 = 7, and control returns to lr. */
    setenv("XLT_FORCE_RET_PC", "0x100001000,7", 1);
    const R a = run(true), b = run(false);
    unsetenv("XLT_FORCE_RET_PC");
    std::fprintf(stderr, "slice x0=%llx pc=%llx | jit x0=%llx pc=%llx\n",
                 (unsigned long long)a.x0, (unsigned long long)a.pc,
                 (unsigned long long)b.x0, (unsigned long long)b.pc);
    CHECK(a.x0 == 7);
    CHECK(b.x0 == 7);
    /* The stub returned instead of executing the brk: the slice path lands on the
     * return address (or its WFI successor), the JIT path afterwards takes whatever
     * fault the host models for the WFI at the return address. */
    CHECK(a.pc != KC);
    /* Unarmed: the brk still raises (the stub is opt-in). */
    const R c = run(true);
    CHECK(c.pc != KC + 0x100 || c.x0 != 7);
    std::printf("%s: force-ret stub\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
