// SPDX-License-Identifier: MIT
/* MSR NZCV must invalidate the JIT's lazy flag cache: every helper below writes PSTATE
 * via MSR NZCV and immediately consumes the flags with ADC/SBC/CSEL/CSET/CCMP. */
#include "flags_common.h"

extern char vector_table[];

void unhandled_exception(void)
{
    uart_puts("unexpected-exception\n");
    for (;;)
        __asm__ volatile("wfe");
}

static void section(const char *name, uint64_t value)
{
    uart_puts(name);
    uart_puts("=");
    uart_hex(value);
    uart_putc('\n');
}

#define MSR_NZCV_ADC(fn)                                                          \
    static __attribute__((noinline)) uint64_t fn(uint64_t nzcv, uint64_t a,       \
                                                 uint64_t b)                      \
    {                                                                             \
        uint64_t out;                                                             \
        __asm__ volatile("msr nzcv, %1\n\tadc %0, %2, %3"                        \
                         : "=r"(out) : "r"(nzcv), "r"(a), "r"(b) : "cc");         \
        return out;                                                               \
    }
MSR_NZCV_ADC(adc_c1)

#define MSR_NZCV_CSET(fn, cc)                                                     \
    static __attribute__((noinline)) uint64_t fn(uint64_t nzcv)                   \
    {                                                                             \
        uint64_t out;                                                             \
        __asm__ volatile("msr nzcv, %1\n\tcset %0, " cc                          \
                         : "=r"(out) : "r"(nzcv) : "cc");                         \
        return out;                                                               \
    }
MSR_NZCV_CSET(eq, "eq")
MSR_NZCV_CSET(hs, "hs")
MSR_NZCV_CSET(mi, "mi")
MSR_NZCV_CSET(vs, "vs")

static __attribute__((noinline)) uint64_t sbc_c1(uint64_t nzcv, uint64_t a, uint64_t b)
{
    uint64_t out;
    __asm__ volatile("msr nzcv, %1\n\tsbc %0, %2, %3"
                     : "=r"(out) : "r"(nzcv), "r"(a), "r"(b) : "cc");
    return out;
}

static __attribute__((noinline)) uint64_t csel_z(uint64_t nzcv, uint64_t a, uint64_t b)
{
    uint64_t out;
    __asm__ volatile("msr nzcv, %1\n\tcsel %0, %2, %3, eq"
                     : "=r"(out) : "r"(nzcv), "r"(a), "r"(b) : "cc");
    return out;
}

static __attribute__((noinline)) uint64_t mrs_roundtrip(uint64_t nzcv)
{
    uint64_t out;
    __asm__ volatile("msr nzcv, %1\n\tmrs %0, nzcv" : "=r"(out) : "r"(nzcv) : "cc");
    return out;
}

static __attribute__((noinline)) uint64_t ccmp_after_msr(uint64_t nzcv, uint64_t a, uint64_t b)
{
    uint64_t out;
    __asm__ volatile("msr nzcv, %1\n\tccmp %2, %3, #0, eq\n\tcset %0, eq"
                     : "=r"(out) : "r"(nzcv), "r"(a), "r"(b) : "cc");
    return out;
}

int main(void)
{
    uart_init();
    __asm__ volatile("msr vbar_el1, %0" : : "r"((uint64_t)(uintptr_t)vector_table));

    section("adc-c1", adc_c1(0x20000000u, 0x100, 0x200));
    section("cset-eq-z", eq(0x40000000u));
    section("cset-eq-c-only", eq(0x20000000u));
    section("cset-hs-c", hs(0x20000000u));
    section("cset-hs-none", hs(0));
    section("cset-mi-n", mi(0x80000000u));
    section("cset-vs-v", vs(0x10000000u));
    section("sbc-c1", sbc_c1(0x20000000u, 0x100, 0x200));
    section("csel-z-eq", csel_z(0x40000000u, 0xaa, 0xbb));
    section("csel-z-ne", csel_z(0, 0xaa, 0xbb));
    section("mrs-roundtrip", mrs_roundtrip(0x20000000u));
    section("ccmp-after-msr", ccmp_after_msr(0x40000000u, 7, 7));
    return 0;
}
