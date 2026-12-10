// SPDX-License-Identifier: MIT
#include <stdint.h>
static volatile uint64_t out = 0x09000000;
static void putc(char c) { while (*(volatile uint32_t *)(out + 0x18) & 0x20) {} *(volatile uint32_t *)out = (uint8_t)c; }
static void puts(const char *s) { while (*s) putc(*s++); }
static void hex(uint64_t x) { puts("0x"); for (int i = 60; i >= 0; i -= 4) putc("0123456789abcdef"[(x >> i) & 15]); }
static void nl(void) { putc('\r'); putc('\n'); }
void sync_handler(void);
void run(void) {
    puts("el2trap-start"); nl();
    register uint64_t v asm("x1") = 0x123456789abcdef0ULL;
    asm volatile("cmp x1, x1; mrs x1, cnthctl_el2" : "+r"(v));
    puts("after-mrs x1="); hex(v); nl();
    puts("el2trap-ok"); nl();
    asm volatile("movz x0,#8; movk x0,#0x8400,lsl #16; hvc #0" ::: "x0");
    for (;;) {}
}
void sync_handler(void) {
    uint64_t esr, elr, spsr;
    asm volatile("mrs %0, esr_el1" : "=r"(esr));
    asm volatile("mrs %0, elr_el1" : "=r"(elr));
    asm volatile("mrs %0, spsr_el1" : "=r"(spsr));
    puts("trap esr="); hex(esr); puts(" elr="); hex(elr); puts(" spsr="); hex(spsr); nl();
    asm volatile("msr elr_el1, %0" :: "r"(elr + 4));
}
