// SPDX-License-Identifier: MIT
/* P2 CASP alignment-fault fixture: unaligned 64-bit pair, 32-bit pair and a
 * page-tail address.  The EL1 sync handler reports ESR/FAR/ELR and resumes at
 * the next instruction; the following prints show the registers unchanged.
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

static uint64_t pair[2] __attribute__((aligned(16)));
static uint32_t wpair[4] __attribute__((aligned(8)));
static uint64_t pagebuf[512] __attribute__((aligned(4096)));

static void test_x_unaligned(void)
{
    uint64_t old[2] = {0xdead, 0xbeef};
    pair[0] = 1;
    pair[1] = 2;
    casp64(&pair[1], 1, 2, 3, 4, old); /* 8 mod 16 */
    uart_puts("after-x-unaligned\n");
    print_pair("x-unal-old", old[0], old[1]);
    print_pair("x-unal-mem", pair[0], pair[1]);
}

static void test_w_unaligned(void)
{
    uint32_t old[2] = {0xdead, 0xbeef};
    wpair[0] = 1;
    wpair[1] = 2;
    casp32(&wpair[1], 1, 2, 3, 4, old); /* 4 mod 8 */
    uart_puts("after-w-unaligned\n");
    print_pair("w-unal-old", old[0], old[1]);
    print_pair("w-unal-mem", wpair[0], wpair[1]);
}

static void test_page_tail_unaligned(void)
{
    uint64_t old[2] = {0xdead, 0xbeef};
    pagebuf[510] = 0xaa;
    pagebuf[511] = 0xbb;
    casp64(&pagebuf[511], 0xaa, 0xbb, 0xcc, 0xdd, old); /* 4088: 8 mod 16 */
    uart_puts("after-tail-unaligned\n");
    print_pair("tail-old", old[0], old[1]);
    print_pair("tail-mem", pagebuf[510], pagebuf[511]);
}

static void test_recover_aligned(void)
{
    uint64_t old[2];
    pair[0] = 0x10;
    pair[1] = 0x20;
    casp64(pair, 0x10, 0x20, 0x30, 0x40, old);
    print_pair("rec-old", old[0], old[1]);
    print_pair("rec-mem", pair[0], pair[1]);
}

int main(void)
{
    uart_init();
    install_vectors();
    test_x_unaligned();
    test_w_unaligned();
    test_page_tail_unaligned();
    test_recover_aligned();
    uart_puts("done\n");
    return 0;
}
