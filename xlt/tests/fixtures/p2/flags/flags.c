// SPDX-License-Identifier: MIT
/* Minimal regression for PSTATE.V on the interpreter path: signed comparisons that
 * overflow (INT_MIN vs positive, min-int subtraction) and add/sub overflow flags.
 * The kernel's sysctl anchor sort relies on "cmp wINT_MIN, wPositive; b.lt". */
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

#define CSET_CMP32(fn, cc)                                                      \
    static __attribute__((noinline)) uint64_t fn(uint32_t a, uint32_t b)        \
    {                                                                           \
        uint64_t out;                                                           \
        __asm__ volatile("cmp %w1, %w2\n\tcset %0, " cc                          \
                         : "=r"(out) : "r"(a), "r"(b) : "cc");                  \
        return out;                                                             \
    }

CSET_CMP32(lt32, "lt")
CSET_CMP32(ge32, "ge")
CSET_CMP32(gt32, "gt")
CSET_CMP32(le32, "le")
CSET_CMP32(vs32, "vs")
CSET_CMP32(mi32, "mi")

static __attribute__((noinline)) uint64_t lt64(uint64_t a, uint64_t b)
{
    uint64_t out;
    __asm__ volatile("cmp %1, %2\n\tcset %0, lt" : "=r"(out) : "r"(a), "r"(b) : "cc");
    return out;
}

static __attribute__((noinline)) uint64_t addvs64(uint64_t a, uint64_t b)
{
    uint64_t out;
    __asm__ volatile("adds %1, %1, %2\n\tcset %0, vs"
                     : "=r"(out), "+r"(a) : "r"(b) : "cc");
    return out;
}

static __attribute__((noinline)) uint64_t subvs32(uint32_t a, uint32_t b)
{
    uint32_t r;
    uint64_t out;
    __asm__ volatile("subs %w1, %w1, %w2\n\tcset %0, vs"
                     : "=r"(out), "+r"(a) : "r"(b) : "cc");
    r = a;
    (void)r;
    return out;
}

static __attribute__((noinline)) uint64_t subvs64(uint64_t a, uint64_t b)
{
    uint64_t out;
    __asm__ volatile("subs %1, %1, %2\n\tcset %0, vs"
                     : "=r"(out), "+r"(a) : "r"(b) : "cc");
    return out;
}

/* Branch form used by the kernel: cmp; b.lt; ... */
static __attribute__((noinline)) uint64_t blt32(uint32_t a, uint32_t b)
{
    uint64_t out;
    __asm__ volatile("cmp %w1, %w2\n\tb.lt 1f\n\tmov %0, #0\n\tb 2f\n"
                     "1:\tmov %0, #1\n2:"
                     : "=r"(out) : "r"(a), "r"(b) : "cc");
    return out;
}

int main(void)
{
    uart_init();
    __asm__ volatile("msr vbar_el1, %0" : : "r"((uint64_t)(uintptr_t)vector_table));

    section("intmin-lt-100", lt32(0x80000000u, 100u));
    section("intmin-ge-100", ge32(0x80000000u, 100u));
    section("intmin-gt-100", gt32(0x80000000u, 100u));
    section("intmin-le-100", le32(0x80000000u, 100u));
    section("intmin-lt-neg1", lt32(0x80000000u, 0xffffffffu));
    section("intmin-lt-intmin", lt32(0x80000000u, 0x80000000u));
    section("max-lt-neg1-no-ovf", lt32(0x7fffffffu, 0xffffffffu));
    section("intmin-vs", vs32(0x80000000u, 100u));
    section("intmin-mi", mi32(0x80000000u, 100u));
    section("blt32-intmin-100", blt32(0x80000000u, 100u));
    section("blt32-100-intmin", blt32(100u, 0x80000000u));
    section("min64-lt-1", lt64(0x8000000000000000ull, 1ull));
    section("min64-lt-0", lt64(0x8000000000000000ull, 0ull));
    section("max32-add1-vs", addvs64(0x7fffffffull, 1ull));
    section("max64-add1-vs", addvs64(0x7fffffffffffffffull, 1ull));
    section("min32-sub1-vs", subvs32(0x80000000u, 1u));
    section("min64-sub1-vs", subvs64(0x8000000000000000ull, 1ull));
    return 0;
}
