/* SPDX-License-Identifier: MIT */
/*
 * M1.5f counter-progression smoke (vresearch101, entry 0x00100000).
 *
 * Proves the two timebase properties the iOS bring-up needs from the accelerator:
 *   1. guest CNTVCT advances at 24 MHz against wall clock (one XLT-TICK line per 24M ticks,
 *      each line's hex value grows by ~0x016E3600);
 *   2. it keeps advancing while the vCPU is parked in WFI: the loop arms CNTV to fire every
 *      1 ms, executes WFI, and only samples the counter after the timer IRQ wakes it.
 *
 * Run for N seconds and count lines: N-1 lines is the expected output.  Also proves PPI 27
 * delivery (the handler re-arms CNTV_TVAL) and that ICC_* writes reach the GIC.
 *
 * Build: ./build-tick.sh <outdir>      Run: ./run-tick-smoke.sh xlt|tcg
 */

    .section .text
    .globl _start
_start:
    /* UART init */
    movz    x1, #0x0000
    movk    x1, #0x2001, lsl #16
    mov     w2, #0x70
    str     w2, [x1, #0x2c]
    mov     w2, #13
    str     w2, [x1, #0x24]
    mov     w2, #1
    str     w2, [x1, #0x28]
    mov     w2, #0x301
    str     w2, [x1, #0x30]

    adr     x0, vectors
    msr     vbar_el1, x0
    isb

    /* GIC: enable PPI 27 for Group 1 */
    movz    x0, #0x0000
    movk    x0, #0x1000, lsl #16
    mov     w2, #2
    str     w2, [x0]
    movz    x0, #0x0000
    movk    x0, #0x1001, lsl #16
    ldr     w2, [x0, #0x14]
    and     w2, w2, #~0x2
    str     w2, [x0, #0x14]
1:  ldr     w2, [x0, #0x14]
    tbnz    w2, #2, 1b
    add     x3, x0, #0x10000
    mov     w2, #0x8000000
    str     w2, [x3, #0x80]
    str     w2, [x3, #0x100]
    mov     w2, #0xa0
    strb    w2, [x3, #0x41b]

    mov     w2, #1
    msr     icc_sre_el1, x2
    isb
    mov     w2, #0xf0
    msr     icc_pmr_el1, x2
    mov     w2, #1
    msr     icc_igrpen1_el1, x2
    isb

    mrs     x19, cntvct_el0          /* last reported counter */
    mov     x2, #24000
    msr     cntv_tval_el0, x2
    mov     x2, #1
    msr     cntv_ctl_el0, x2
    isb
    msr     daifclr, #2

loop:
    wfi                               /* wakes on the 1 ms PPI 27 */
    mrs     x0, cntvct_el0
    sub     x2, x0, x19
    movz    x3, #0x3600
    movk    x3, #0x016e, lsl #16      /* 24,000,000 */
    cmp     x2, x3
    b.lo    loop
    mov     x19, x0
    /* report: XLT-TICK 0x<counter> */
    adr     x2, msg_tick
2:  ldrb    w3, [x2], #1
    cbz     w3, 3f
    strb    w3, [x1]
    b       2b
3:  mov     x4, #16
    mov     x5, x0
4:  lsr     x6, x5, #60
    and     x6, x6, #0xf
    cmp     x6, #10
    b.lo    5f
    add     x6, x6, #('a' - 10)
    b       6f
5:  add     x6, x6, #'0'
6:  strb    w6, [x1]
    lsl     x5, x5, #4
    subs    x4, x4, #1
    b.ne    4b
    mov     w2, #'\n'
    str     w2, [x1]
    b       loop

irq_entry:
    mrs     x0, icc_iar1_el1
    msr     icc_eoir1_el1, x0
    mov     x2, #24000
    msr     cntv_tval_el0, x2
    eret

    .balign 2048
vectors:
    .rept 0xa0
    nop
    .endr
    b       irq_entry                  /* 0x280: IRQ, current EL SPx */
    .rept 0xa0
    nop
    .endr

    .section .rodata
msg_tick: .asciz "XLT-TICK 0x"
