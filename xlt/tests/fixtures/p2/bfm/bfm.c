// SPDX-License-Identifier: MIT
/* Minimal BFM/SBFM/UBFM (W and X) regression: the JIT lowering used to mix i32/i64
 * operands and fail LLVM verification (or i32, zext i64) for any W-form bitfield move. */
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

static __attribute__((noinline)) uint64_t bfm_w_low(uint64_t d, uint64_t n)
{
    uint32_t out = (uint32_t)d, src = (uint32_t)n;
    __asm__ volatile("bfm %w0, %w1, #8, #15" : "+r"(out) : "r"(src));
    return out;
}

static __attribute__((noinline)) uint64_t bfm_w_high(uint64_t d, uint64_t n)
{
    uint32_t out = (uint32_t)d, src = (uint32_t)n;
    __asm__ volatile("bfm %w0, %w1, #24, #31" : "+r"(out) : "r"(src));
    return out;
}

static __attribute__((noinline)) uint64_t bfm_x(uint64_t d, uint64_t n)
{
    uint64_t out = d;
    __asm__ volatile("bfm %0, %1, #16, #31" : "+r"(out) : "r"(n));
    return out;
}

static __attribute__((noinline)) uint64_t bfxil_w(uint64_t d, uint64_t n)
{
    uint32_t out = (uint32_t)d, src = (uint32_t)n;
    __asm__ volatile("bfxil %w0, %w1, #4, #8" : "+r"(out) : "r"(src));
    return out;
}

static __attribute__((noinline)) uint64_t bfi_w(uint64_t d, uint64_t n)
{
    uint32_t out = (uint32_t)d, src = (uint32_t)n;
    __asm__ volatile("bfi %w0, %w1, #16, #8" : "+r"(out) : "r"(src));
    return out;
}

static __attribute__((noinline)) uint64_t ubfm_w_uxtb(uint64_t d, uint64_t n)
{
    (void)d;
    uint32_t out, src = (uint32_t)n;
    __asm__ volatile("ubfm %w0, %w1, #8, #15" : "=r"(out) : "r"(src));
    return out;
}

static __attribute__((noinline)) uint64_t sbfm_w(uint64_t d, uint64_t n)
{
    (void)d;
    uint32_t out, src = (uint32_t)n;
    __asm__ volatile("sbfm %w0, %w1, #4, #11" : "=r"(out) : "r"(src));
    return out;
}

int main(void)
{
    uart_init();
    __asm__ volatile("msr vbar_el1, %0" : : "r"((uint64_t)(uintptr_t)vector_table));

    section("bfm-w-low", bfm_w_low(0xffffffffull, 0x12345678ull));
    section("bfm-w-high", bfm_w_high(0xffffffffull, 0x12345678ull));
    section("bfm-x", bfm_x(0xffffffffffffffffull, 0x123456789abcdef0ull));
    section("bfxil-w", bfxil_w(0xffffffffull, 0x12345678ull));
    section("bfi-w", bfi_w(0xffffffffull, 0x12345678ull));
    section("ubfm-w-uxtb", ubfm_w_uxtb(0xffffffffull, 0x12345678ull));
    section("sbfm-w", sbfm_w(0xffffffffull, 0x12345678ull));
    return 0;
}
