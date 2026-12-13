#include "decode.h"
#include "libxlt.h"
#include "p2.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace xlt;
namespace {
int g_checks=0,g_failures=0;
#define CHECK(c) do{g_checks++; if(!(c)){std::fprintf(stderr,"FAIL %d: %s\n",__LINE__,#c);g_failures++;}}while(0)
constexpr uint64_t kB=0x40000000ULL, kS=1ULL<<20, kCode=kB+0x10000ULL;
uint64_t dr(void*,uint64_t,unsigned){return 0;}
void dw(void*,uint64_t,uint64_t,unsigned){}
void df(void*,const char*m,int c){std::fprintf(stderr,"fatal %d %s\n",c,m);std::exit(70);}
struct F{std::vector<uint8_t> ram=std::vector<uint8_t>(kS,0);HostOps ops{};
 F(){ops.ram=ram.data();ops.ram_base=kB;ops.ram_size=kS;ops.read_mem=dr;ops.write_mem=dw;ops.fatal=df;}
 void fill(){for(uint64_t o=0;o<0x1000;o+=4)p32(kCode+o,0xd503201f);}
 void p32(uint64_t pa,uint32_t w){std::memcpy(ram.data()+(pa-kB),&w,4);} };
}
int main(){
  // uqxtn v1.4h, v0.4s ; uqxtn2 v1.8h, v0.4s
  for (uint32_t w : {0x2e614801u, 0x6e614801u}) {
    F f; f.fill(); f.p32(kCode, w); f.p32(kCode+4, 0xd503205f);
    CpuRegs r{}; r.pc=kCode;
    // lanes: 0, 0x12345678, 0xffffffff, 0x00010000
    r.v[0].lo=0x00010000ffffffffULL; r.v[0].hi=0x1234567800000000ULL;
    P2Engine e(&f.ops,&r); e.activate(); e.set_slice_mode(true);
    std::string err; uint64_t ex=0; int rc=e.run(50,&ex,&err);
    CHECK(rc==0);
    // v0 lanes: [0xffffffff, 0x10000, 0, 0x12345678] -> [0xffff, 0xffff, 0, 0xffff]
    std::fprintf(stderr, "w=%08x lo=%016llx hi=%016llx\n", w,
                 (unsigned long long)r.v[1].lo, (unsigned long long)r.v[1].hi);
    if (w == 0x2e614801u) CHECK(r.v[1].lo == 0xffff0000ffffffffULL);
    else CHECK(r.v[1].hi == 0xffff0000ffffffffULL);
  }
  std::printf("uqxtn_test: %d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures?1:0;
}
