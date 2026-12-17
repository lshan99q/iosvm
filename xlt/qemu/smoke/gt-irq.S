/* SPDX-License-Identifier: MIT */
/*
 * M1.5f generic-timer PPI27 smoke payload (vresearch101, entry 0x00100000).
 *
 * This is the "real timer" companion to gic-irq.S: instead of injecting an SGI, the guest
 * arms its own EL1 virtual timer (CNTV_TVAL/CNTV_CTL).  QEMU's ARM generic timer must fire,
 * assert PPI 27 on the redistributor (`gicv3_redist_set_irq ... interrupt 27 level changed
 * to 1`), the GIC must forward it to the accelerator line sink, and the engine must enter the
 * VBAR_EL1+0x280 IRQ vector.  The handler checks ICC_IAR1_EL1 == 27, prints
 * "XLT-GT-IRQ-OK", then powers off through PSCI SYSTEM_OFF.
 *
 * Nothing in this payload pokes the sink or the accelerator: the only source of the
 * interrupt is the guest programming its own timer, so it also proves that the accelerator's
 * CNTVCT/CNTV_* delegation and QEMU's timer state are one clock domain.
 *
 * Build: ./build-gt-irq.sh <outdir>      Run: ./run-gt-smoke.sh xlt|tcg
 */

    .section .text
    .globl _start
_start:
    /* UART init (vresearch101 UART at 0x20010000, 24 MHz) */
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

    /* VBAR_EL1 */
    adr     x0, vectors
    msr     vbar_el1, x0
    isb

    /* Print CNTFRQ so a 24 MHz timebase mismatch is visible in the log. */
    mrs     x0, cntfrq_el0
    adr     x2, msg_frq
1:  ldrb    w3, [x2], #1
    cbz     w3, 2f
    strb    w3, [x1]
    b       1b
2:  add     x5, x1, #0
    mov     x4, #16
3:  lsr     x6, x0, #60
    and     x6, x6, #0xf
    cmp     x6, #10
    b.lo    4f
    add     x6, x6, #('a' - 10)
    b       5f
4:  add     x6, x6, #'0'
5:  strb    w6, [x1]
    lsl     x0, x0, #4
    subs    x4, x4, #1
    b.ne    3b
    mov     w2, #'\n'
    str     w2, [x1]

    /* GICD: enable Group 1 (DS/ARE are RAO/WI on this machine) */
    movz    x0, #0x0000
    movk    x0, #0x1000, lsl #16       /* 0x10000000 GICD */
    mov     w2, #2
    str     w2, [x0]                    /* GICD_CTLR: EnableGrp1NS */

    /* GICR: wake redistributor, then enable PPI 27 for Group 1 */
    movz    x0, #0x0000
    movk    x0, #0x1001, lsl #16       /* 0x10010000 GICR */
    ldr     w2, [x0, #0x14]            /* GICR_WAKER */
    and     w2, w2, #~0x2
    str     w2, [x0, #0x14]
6:  ldr     w2, [x0, #0x14]
    tbnz    w2, #2, 6b                 /* wait ChildrenAsleep clear */
    add     x3, x0, #0x10000           /* GICR SGI_base */
    mov     w2, #0x8000000             /* bit 27 */
    str     w2, [x3, #0x80]            /* IGROUPR0: PPI27 -> Group 1 */
    str     w2, [x3, #0x100]           /* ISENABLER0 */
    mov     w2, #0xa0
    strb    w2, [x3, #0x41b]           /* IPRIORITYR[27] */

    /* CPU interface */
    mov     w2, #1
    msr     icc_sre_el1, x2
    isb
    mov     w2, #0xf0
    msr     icc_pmr_el1, x2
    mov     w2, #1
    msr     icc_igrpen1_el1, x2
    isb

    /* Arm the EL1 virtual timer: 24000 ticks = 1 ms at 24 MHz, unmasked. */
    mov     x2, #24000
    msr     cntv_tval_el0, x2
    mov     x2, #1
    msr     cntv_ctl_el0, x2
    isb
    msr     daifclr, #2                /* unmask IRQ */

    mov     x9, #0
7:  add     x9, x9, #1
    mov     x10, #0x8000000
    cmp     x9, x10
    b.lo    7b
    /* No IRQ: report failure and power off */
    adr     x2, msg_fail
8:  ldrb    w3, [x2], #1
    cbz     w3, 9f
    strb    w3, [x1]
    b       8b
9:  b       poweroff

irq_entry:
    mrs     x0, icc_iar1_el1
    movz    x1, #0x0000
    movk    x1, #0x2001, lsl #16
    /* Print the INTID in hex so a wrong PPI is visible. */
    adr     x2, msg_id
10: ldrb    w3, [x2], #1
    cbz     w3, 11f
    strb    w3, [x1]
    b       10b
11: lsr     x6, x0, #4
    and     x6, x6, #0xf
    cmp     x6, #10
    b.lo    12f
    add     x6, x6, #('a' - 10)
    b       13f
12: add     x6, x6, #'0'
13: strb    w6, [x1]
    and     x6, x0, #0xf
    cmp     x6, #10
    b.lo    14f
    add     x6, x6, #('a' - 10)
    b       15f
14: add     x6, x6, #'0'
15: strb    w6, [x1]
    mov     w2, #'\n'
    str     w2, [x1]

    /* INTID 27 is the EL1 virtual timer PPI; anything else is a fail. */
    cmp     x0, #27
    b.ne    16f
    adr     x2, msg_ok
17: ldrb    w3, [x2], #1
    cbz     w3, 18f
    strb    w3, [x1]
    b       17b
18: msr     icc_eoir1_el1, x0
    mov     x2, #0
    msr     icc_igrpen1_el1, x2
    b       poweroff
16: adr     x2, msg_fail
19: ldrb    w3, [x2], #1
    cbz     w3, 20f
    strb    w3, [x1]
    b       19b
20: msr     icc_eoir1_el1, x0

poweroff:
    msr     daifset, #2
    movz    x0, #0x0008
    movk    x0, #0x8400, lsl #16
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    hvc     #0
21: wfi
    b       21b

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
msg_frq:  .asciz "XLT-GT-IRQ cnfreq=0x"
msg_id:   .asciz "XLT-GT-IRQ intid=0x"
msg_ok:   .asciz "XLT-GT-IRQ-OK\r\n"
msg_fail: .asciz "XLT-GT-IRQ-FAIL\r\n"
