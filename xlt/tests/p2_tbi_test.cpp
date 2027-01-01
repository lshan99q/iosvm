// SPDX-License-Identifier: MIT
/*
 * p2_tbi_test — regression test for ARMv8 Top Byte Ignored (TBI0/TBI1/TBID0/TBID1)
 * across P2Engine::translate / mmu_slow_read / mmu_slow_write and JIT SoftTLB fast path.
 *
 * Reproduces the iOS 27 SpringBoard/driverkitd livelock (t178w) where EL0 writes to
 * xzone_malloc TBI0-tagged pointers (0x8000000b030038c0 with TCR_EL1.TBI0=1, T0SZ=17)
 * previously faulted with DFSC=0x04 because xlt did not strip top byte [63:56].
 */
#include "libxlt.h"
#include "p2.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace
{

int checks = 0;
int failures = 0;

void check(bool cond, const char *what)
{
    checks++;
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

struct AlignedRam {
    uint8_t *p = nullptr;
    size_t len = 0;
    explicit AlignedRam(size_t n) : len(n)
    {
        if (::posix_memalign(reinterpret_cast<void **>(&p), 4096, n) != 0 || !p)
            std::abort();
        std::memset(p, 0, n);
    }
    ~AlignedRam() { std::free(p); }
    AlignedRam(const AlignedRam &) = delete;
    AlignedRam &operator=(const AlignedRam &) = delete;
    uint8_t *data() { return p; }
    const uint8_t *data() const { return p; }
    size_t size() const { return len; }
};

struct TbiFixture {
    static constexpr uint64_t kRamBase = 0x40000000ULL;
    static constexpr size_t kRamSize = 0x40000;
    static constexpr uint64_t kL0LoPa = kRamBase + 0x00000;
    static constexpr uint64_t kL1LoPa = kRamBase + 0x01000;
    static constexpr uint64_t kL2LoPa = kRamBase + 0x02000;
    static constexpr uint64_t kL3LoPa = kRamBase + 0x03000;
    static constexpr uint64_t kL0HiPa = kRamBase + 0x04000;
    static constexpr uint64_t kL1HiPa = kRamBase + 0x05000;
    static constexpr uint64_t kL2HiPa = kRamBase + 0x06000;
    static constexpr uint64_t kL3HiPa = kRamBase + 0x07000;
    static constexpr uint64_t kDataLoPa = kRamBase + 0x10000;
    static constexpr uint64_t kDataHiPa = kRamBase + 0x14000;
    static constexpr uint64_t kCodePa = kRamBase + 0x18000;

    static constexpr uint64_t kDataLoVa = 0x0000000080010000ULL;
    static constexpr uint64_t kDataLoTaggedVa = 0x8000000080010000ULL; /* TBI0 tag=0x80, bit55=0 */
    static constexpr uint64_t kDataLoGapVa = 0x80ff000080010000ULL;    /* gap bits [55:47] != 0 */
    static constexpr uint64_t kDataHiVa = 0xffff800080014000ULL;
    static constexpr uint64_t kDataHiTaggedVa = 0x42ff800080014000ULL; /* TBI1 tag=0x42, bit55=1 */
    static constexpr uint64_t kCodeVa = 0x0000000080018000ULL;
    static constexpr uint64_t kCodeTaggedVa = 0xaa00000080018000ULL;

    AlignedRam ram;

    TbiFixture() : ram(kRamSize)
    {
        auto wr64 = [&](uint64_t pa, uint64_t v) {
            std::memcpy(ram.data() + (pa - kRamBase), &v, 8);
        };
        /* 4 KiB granule, T0SZ=17 (47-bit VA), T1SZ=17 (47-bit VA).
         * Low VA 0x0000000080010000 -> L0[0], L1[2], L2[0], L3[16] -> kDataLoPa
         * Low VA 0x0000000080018000 -> L0[0], L1[2], L2[0], L3[24] -> kCodePa */
        wr64(kL0LoPa + 0 * 8, kL1LoPa | 0x3ULL);
        wr64(kL1LoPa + 2 * 8, kL2LoPa | 0x3ULL);
        wr64(kL2LoPa + 0 * 8, kL3LoPa | 0x3ULL);
        wr64(kL3LoPa + 16 * 8, kDataLoPa | (1ULL << 10) | (1ULL << 6) | 0x3ULL); /* AF=1, AP_USER=1 */
        wr64(kL3LoPa + 24 * 8, kCodePa | (1ULL << 10) | 0x3ULL); /* AF=1, EL1 RWX */

        /* High VA 0xffff800080014000 (T1SZ=17 -> L0 index = (va>>39)&0xff = 0x00, wait:
         * va_bits=47, L0 shift=39 -> walk_index_bits=8 -> index = (0xffff800080014000 >> 39) & 0xff = 0x00!
         * L1 index = (va>>30)&0x1ff = 2; L2 index = 0; L3 index = 20). */
        wr64(kL0HiPa + 0 * 8, kL1HiPa | 0x3ULL);
        wr64(kL1HiPa + 2 * 8, kL2HiPa | 0x3ULL);
        wr64(kL2HiPa + 0 * 8, kL3HiPa | 0x3ULL);
        wr64(kL3HiPa + 20 * 8, kDataHiPa | (1ULL << 10) | 0x3ULL); /* EL1 RW */
    }
};

} // namespace

int main()
{
    TbiFixture fix;
    xlt::HostOps host{};
    host.ram = fix.ram.data();
    host.ram_base = TbiFixture::kRamBase;
    host.ram_size = fix.ram.size();

    xlt::CpuRegs regs{};
    xlt::P2Engine eng(&host, &regs);
    eng.make_current();
    eng.sysreg_write(0xc100, TbiFixture::kL0LoPa); /* TTBR0_EL1 */
    eng.sysreg_write(0xc101, TbiFixture::kL0HiPa); /* TTBR1_EL1 */
    eng.sysreg_write(0xc510, 0xffULL);             /* MAIR_EL1 */
    eng.sysreg_write(0xc080, 0x30c50839ULL);       /* SCTLR_EL1: M=1 */

    constexpr uint64_t kTcrBase = 17ULL | (17ULL << 16); /* T0SZ=17, T1SZ=17, 4K/4K (TG1=2) */
    constexpr uint64_t kTcrTg1_4k = (2ULL << 30);
    constexpr uint64_t kTcrTbi0 = (1ULL << 37);
    constexpr uint64_t kTcrTbi1 = (1ULL << 38);
    constexpr uint64_t kTcrTbid0 = (1ULL << 51);

    /* 1. TBI0=0: tagged TTBR0 VA (0x80...) must fault with L0 translation fault. */
    eng.sysreg_write(0xc102, kTcrBase | kTcrTg1_4k);
    {
        uint64_t v = 0;
        check(!eng.mmu_slow_read(TbiFixture::kDataLoTaggedVa + 0x8c0, 8, 0x1000, &v),
              "TBI0=0 rejects tagged TTBR0 read");
        eng.clear_exit_reason();
    }

    /* 2. TBI0=1: tagged TTBR0 VA (0x80...) succeeds for write & read, matching untagged VA. */
    eng.sysreg_write(0xc102, kTcrBase | kTcrTg1_4k | kTcrTbi0);
    {
        const uint64_t magic = 0x1122334455667788ULL;
        check(eng.mmu_slow_write(TbiFixture::kDataLoTaggedVa + 0x8c0, 8, 0x1000, magic),
              "TBI0=1 allows tagged TTBR0 write");
        uint64_t got_tagged = 0, got_untagged = 0;
        check(eng.mmu_slow_read(TbiFixture::kDataLoTaggedVa + 0x8c0, 8, 0x1004, &got_tagged) &&
                  got_tagged == magic,
              "TBI0=1 tagged read sees written value");
        check(eng.mmu_slow_read(TbiFixture::kDataLoVa + 0x8c0, 8, 0x1008, &got_untagged) &&
                  got_untagged == magic,
              "TBI0=1 untagged read sees same backing RAM");
        /* Gap bits [55:47] non-zero must STILL fault even with TBI0=1! */
        uint64_t bad = 0;
        check(!eng.mmu_slow_read(TbiFixture::kDataLoGapVa, 8, 0x100c, &bad),
              "TBI0=1 still faults non-zero gap bits [55:47]");
        eng.clear_exit_reason();
    }

    /* 3. TBI0=1, TBID0=1: data succeeds, instruction fetch (execute=true) must fault. */
    eng.sysreg_write(0xc102, kTcrBase | kTcrTg1_4k | kTcrTbi0 | kTcrTbid0);
    {
        uint64_t pa = 0;
        uint32_t fsc = 0;
        check(eng.mmu_translate_fetch(TbiFixture::kCodeVa, &pa, &fsc),
              "TBID0=1 allows untagged instruction fetch");
        check(!eng.mmu_translate_fetch(TbiFixture::kCodeTaggedVa, &pa, &fsc) && fsc == 0x04u,
              "TBID0=1 rejects tagged instruction fetch with L0 fault");
        uint64_t v = 0;
        check(eng.mmu_slow_read(TbiFixture::kDataLoTaggedVa + 0x8c0, 8, 0x1010, &v),
              "TBID0=1 still allows tagged data read");
    }

    /* 4. TBI1=1: tagged TTBR1 VA (0x42ff..., bit 55=1) translates via TTBR1. */
    eng.sysreg_write(0xc102, kTcrBase | kTcrTg1_4k | kTcrTbi0 | kTcrTbi1);
    {
        const uint64_t kmagic = 0xfeedfacecafebeefULL;
        check(eng.mmu_slow_write(TbiFixture::kDataHiTaggedVa + 0x10, 8, 0x2000, kmagic),
              "TBI1=1 allows tagged TTBR1 write");
        uint64_t got = 0;
        check(eng.mmu_slow_read(TbiFixture::kDataHiVa + 0x10, 8, 0x2004, &got) && got == kmagic,
              "TBI1=1 untagged TTBR1 read sees written value");
    }

    /* 5. End-to-end LibXlt JIT + SoftTLB safety:
     *    Boot at kCodePa with MMU off, enable MMU (identity-mapped code page + TTBR0 data
     *    page at 0x0000000080010000, TCR.TBI0=1), warm SoftTLB via untagged load [x3],
     *    then store through TBI0-tagged [x0] (0x8000000080010100) and read back via
     *    untagged [x3].  Must NOT SIGSEGV host (`addr + addend`) and x2 must match x1! */
    {
        /* Also identity-map kCodePa (0x40018000): L0[0] -> L1[1] -> L2[0] -> L3[24]. */
        constexpr uint64_t kIdL2Pa = TbiFixture::kRamBase + 0x08000;
        constexpr uint64_t kIdL3Pa = TbiFixture::kRamBase + 0x09000;
        auto wr64 = [&](uint64_t pa, uint64_t v) {
            std::memcpy(fix.ram.data() + (pa - TbiFixture::kRamBase), &v, 8);
        };
        wr64(TbiFixture::kL1LoPa + 1 * 8, kIdL2Pa | 0x3ULL);
        wr64(kIdL2Pa + 0 * 8, kIdL3Pa | 0x3ULL);
        wr64(kIdL3Pa + 24 * 8, TbiFixture::kCodePa | (1ULL << 10) | 0x3ULL);

        /* Guest sequence at kCodePa:
         *   msr ttbr0_el1, x4    (d5182004)
         *   msr tcr_el1, x5      (d5182045)
         *   msr mair_el1, x6     (d518a206)
         *   msr sctlr_el1, x7    (d5181007)
         *   isb                  (d5033fdf)
         *   ldr x8, [x3]         (f9400068)  // warm SoftTLB with untagged VA
         *   str x1, [x0]         (f9000001)  // store via TBI0-tagged VA (0x80...)
         *   ldr x2, [x3]         (f9400062)  // read back via untagged VA
         *   ldr x9, [x0]         (f9400009)  // read back via TBI0-tagged VA
         *   hlt #0               (d4400000) */
        const uint32_t code[] = {
            0xd5182004u, 0xd5182045u, 0xd518a206u, 0xd5181007u, 0xd5033fdfu,
            0xf9400068u, 0xf9000001u, 0xf9400062u, 0xf9400009u, 0x14000000u, /* b . */
        };
        std::memcpy(fix.ram.data() + (TbiFixture::kCodePa - TbiFixture::kRamBase), code,
                    sizeof(code));

        xlt::LibXlt lx(host);
        std::string err;
        check(lx.init(&err), "LibXlt::init succeeds");

        xlt::CpuRegs jregs{};
        jregs.pc = TbiFixture::kCodePa;
        jregs.x[0] = TbiFixture::kDataLoTaggedVa + 0x100;
        jregs.x[1] = 0xdeadbeef12345678ULL;
        jregs.x[3] = TbiFixture::kDataLoVa + 0x100;
        jregs.x[4] = TbiFixture::kL0LoPa;
        jregs.x[5] = kTcrBase | kTcrTg1_4k | kTcrTbi0;
        jregs.x[6] = 0xffULL;
        jregs.x[7] = 0x30c50839ULL;

        check(lx.add_vcpu(&jregs) == 0, "LibXlt::add_vcpu succeeds");
        int reason = -1;
        const int rc = lx.run_vcpu(0, 64, &reason, &err);
        check(rc == 0, "LibXlt::run_vcpu with TBI0 tagged store/load completed cleanly");
        check(jregs.x[2] == 0xdeadbeef12345678ULL,
              "JIT untagged load saw TBI0-tagged store value");
        check(jregs.x[9] == 0xdeadbeef12345678ULL,
              "JIT TBI0-tagged load saw same value without host SIGSEGV");
    }

    if (failures != 0) {
        std::fprintf(stderr, "p2_tbi_test: %d/%d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("p2_tbi_test: %d/%d checks passed\n", checks, checks);
    return 0;
}
