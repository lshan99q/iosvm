#include "decode.h"
#include <cstdio>
using namespace xlt;
int main(){
  struct { uint32_t w; const char *n; } ws[] = {
    {0x4e20d400u,"fadd 4s"},{0x0e20d400u,"fadd 2s"},{0x4ee3d441u,"fsub 2d"},
    {0x6e22dc20u,"fmul 4s"},{0x6e62fc20u,"fdiv 2d"},{0x4e20f400u,"fmax 4s"},
    {0x4e20f420u,"fmin 4s"},{0x0e20f400u,"fmax 2s"},{0x4e20f440u,"fmaxnm 4s"},
    {0x4e20e400u,"faddp?"},{0x6e20e400u,"faddp?"},
  };
  for (auto &t : ws){ Insn i=decode(0x1000,t.w);
    std::printf("%08x %-10s %-8s op=%d un=%d vw=%d\n",t.w,t.n,i.mnemonic,(int)i.opcode,(int)i.unsupported,i.operands[0].vec_width);}
  return 0;
}
