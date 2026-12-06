// SPDX-License-Identifier: MIT
/* P2 CASP fixture: 64-bit and 32-bit pair compare-and-swap semantics.
 *
 * Each case prints the old compare pair (returned in Cs/Ct) and the memory
 * pair afterwards, so equal (store) and unequal (no store) are both visible.
 */
#include "casp_common.h"

extern char vector_table[];

static void install_vectors(void)
{
    uint64_t v = (uint64_t)(uintptr_t)vector_table;
    __asm__ volatile("msr vbar_el1, %0" ::"r"(v) : "memory");
    __asm__ volatile("isb" ::: "memory");
}

void casp64(uint64_t *mem, uint64_t cs, uint64_t ct, uint64_t cn, uint64_t cm,
            uint64_t old[2]);
void casp32(uint32_t *mem, uint32_t cs, uint32_t ct, uint32_t cn, uint32_t cm,
            uint32_t old[2]);
void casa64(uint64_t *mem, uint64_t cs, uint64_t ct, uint64_t cn, uint64_t cm,
            uint64_t old[2]);
void caspl64(uint64_t *mem, uint64_t cs, uint64_t ct, uint64_t cn, uint64_t cm,
             uint64_t old[2]);
void caspal64(uint64_t *mem, uint64_t cs, uint64_t ct, uint64_t cn, uint64_t cm,
              uint64_t old[2]);
void casp64_overlap(uint64_t *mem, uint64_t cs, uint64_t ct, uint64_t old[2]);

static uint64_t pair[2] __attribute__((aligned(16)));
static uint32_t wpair[2] __attribute__((aligned(8)));
static uint64_t pagebuf[512] __attribute__((aligned(4096)));

static void reset(uint64_t lo, uint64_t hi)
{
    pair[0] = lo;
    pair[1] = hi;
}

static void test_x_equal(void)
{
    uint64_t old[2];
    reset(0x1111, 0x2222);
    casp64(pair, 0x1111, 0x2222, 0x3333, 0x4444, old);
    print_pair("x-eq-old", old[0], old[1]);
    print_pair("x-eq-mem", pair[0], pair[1]);
}

static void test_x_unequal(void)
{
    uint64_t old[2];
    reset(0x1111, 0x2222);
    casp64(pair, 0x1111, 0x9999, 0x3333, 0x4444, old);
    print_pair("x-ne-old", old[0], old[1]);
    print_pair("x-ne-mem", pair[0], pair[1]);
}

static void test_x_boundary(void)
{
    uint64_t old[2];
    reset(0x7f, 0x80);
    casp64(pair, 0x7f, 0x80, 0x7fffffffffffffffull, 0x8000000000000000ull, old);
    print_pair("x-bnd-old", old[0], old[1]);
    print_pair("x-bnd-mem", pair[0], pair[1]);
}

static void test_w_equal(void)
{
    uint32_t old[2];
    wpair[0] = 0x1111;
    wpair[1] = 0x2222;
    casp32(wpair, 0x1111, 0x2222, 0x3333, 0x4444, old);
    print_pair("w-eq-old", old[0], old[1]);
    print_pair("w-eq-mem", wpair[0], wpair[1]);
}

static void test_w_unequal(void)
{
    uint32_t old[2];
    wpair[0] = 0x1111;
    wpair[1] = 0x2222;
    casp32(wpair, 0x1111, 0x2223, 0x3333, 0x4444, old);
    print_pair("w-ne-old", old[0], old[1]);
    print_pair("w-ne-mem", wpair[0], wpair[1]);
}

static void test_w_boundary(void)
{
    uint32_t old[2];
    wpair[0] = 0x7f;
    wpair[1] = 0x80;
    casp32(wpair, 0x7f, 0x80, 0x7fffffffu, 0x80000000u, old);
    print_pair("w-bnd-old", old[0], old[1]);
    print_pair("w-bnd-mem", wpair[0], wpair[1]);
}

static void test_orders(void)
{
    uint64_t old[2];

    reset(0x1234, 0x5678);
    casa64(pair, 0x1234, 0x5678, 0x9abc, 0xdef0, old);
    print_pair("a-eq-old", old[0], old[1]);
    print_pair("a-eq-mem", pair[0], pair[1]);

    reset(0x1234, 0x5678);
    caspl64(pair, 0x1234, 0x5678, 0x1111, 0x2222, old);
    print_pair("l-eq-old", old[0], old[1]);
    print_pair("l-eq-mem", pair[0], pair[1]);

    reset(0x1234, 0x5678);
    caspal64(pair, 0x1234, 0x5678, 0xaaaa, 0xbbbb, old);
    print_pair("al-eq-old", old[0], old[1]);
    print_pair("al-eq-mem", pair[0], pair[1]);
}

static void test_overlap(void)
{
    uint64_t old[2];

    reset(0x55, 0x66);
    casp64_overlap(pair, 0x55, 0x66, old);
    print_pair("ov-eq-old", old[0], old[1]);
    print_pair("ov-eq-mem", pair[0], pair[1]);

    reset(0x55, 0x66);
    casp64_overlap(pair, 0x55, 0x99, old);
    print_pair("ov-ne-old", old[0], old[1]);
    print_pair("ov-ne-mem", pair[0], pair[1]);
}

static void test_page_tail(void)
{
    uint64_t *tail = &pagebuf[510]; /* last 16 bytes before the 4 KiB boundary */
    uint64_t old[2];
    tail[0] = 0xaaaa;
    tail[1] = 0xbbbb;
    casp64(tail, 0xaaaa, 0xbbbb, 0xcccc, 0xdddd, old);
    print_pair("tail-old", old[0], old[1]);
    print_pair("tail-mem", tail[0], tail[1]);
}

int main(void)
{
    uart_init();
    install_vectors();
    test_x_equal();
    test_x_unequal();
    test_x_boundary();
    test_w_equal();
    test_w_unequal();
    test_w_boundary();
    test_orders();
    test_overlap();
    test_page_tail();
    uart_puts("done\n");
    return 0;
}
