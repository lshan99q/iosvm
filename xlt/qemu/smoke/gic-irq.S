/* SPDX-License-Identifier: MIT */
/*
 * M1.4 GIC-to-accelerator interrupt smoke payload (vresearch101, entry 0x00100000).
 *
 * CPU0 enables QEMU's GICv3 (GICD + GICR + ICC_*), sends itself SGI 1, unmasks IRQ and waits.
 * The GIC's IRQ output is wired by the machine to the xlt accelerator's line sink instead of
 * an ARMCPU GPIO; the accelerator latches the level and the engine must enter the
 * VBAR_EL1+0x280 (current EL with SPx, IRQ) vector.  The handler acknowledges with ICC_IAR1_EL1,
 * prints "XLT-GIC-IRQ-OK", then powers the machine off through PSCI SYSTEM_OFF (HVC).
 *
 * Build: ./build-gic-irq.sh <outdir>      Run: ./run-irq-smoke.sh xlt|tcg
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

    /* VBAR_EL1 */
    adr     x0, vectors
    msr     vbar_el1, x0
    isb

    /* GICD: enable Group 1 (DS/ARE are RAO/WI on this machine) */
    movz    x0, #0x0000
    movk    x0, #0x1000, lsl #16       /* 0x10000000 GICD */
    mov     w2, #2
    str     w2, [x0]                    /* GICD_CTLR: EnableGrp1NS (bit 1, DS=1) */

    /* GICR: wake redistributor, group/enable SGI 1 */
    movz    x0, #0x0000
    movk    x0, #0x1001, lsl #16       /* 0x10010000 GICR */
    ldr     w2, [x0, #0x14]            /* GICR_WAKER */
    and     w2, w2, #~0x2
    str     w2, [x0, #0x14]
1:  ldr     w2, [x0, #0x14]
    tbnz    w2, #2, 1b                 /* wait ChildrenAsleep clear */
    add     x3, x0, #0x10000           /* GICR SGI_base */
    mov     w2, #2
    str     w2, [x3, #0x80]            /* IGROUPR0: SGI1 -> Group 1 */
    str     w2, [x3, #0x100]           /* ISENABLER0 */

    /* CPU interface */
    mov     w2, #1
    msr     icc_sre_el1, x2
    isb
    mov     w2, #0xf0
    msr     icc_pmr_el1, x2
    mov     w2, #1
    msr     icc_igrpen1_el1, x2
    isb

    /* Send SGI 1 to CPU0 (INTID 1 << 24, target list bit 0) */
    movz    x2, #0x0001
    movk    x2, #0x0100, lsl #16       /* 0x01000001 */
    msr     icc_sgi1r_el1, x2
    isb
    msr     daifclr, #2                /* unmask IRQ */
    mov     x9, #0
2:  add     x9, x9, #1
    mov     x10, #0x2000000
    cmp     x9, x10
    b.lo    2b
    /* No IRQ: report failure and power off */
    adr     x2, msg_fail
3:  ldrb    w3, [x2], #1
    cbz     w3, 4f
    strb    w3, [x1]
    b       3b
4:  b       poweroff

irq_entry:
    mrs     x0, icc_iar1_el1
    movz    x1, #0x0000
    movk    x1, #0x2001, lsl #16
    mov     w2, #'\n'
    str     w2, [x1]
    adr     x2, msg_ok
5:  ldrb    w3, [x2], #1
    cbz     w3, 6f
    strb    w3, [x1]
    b       5b
6:  msr     icc_eoir1_el1, x0
    mov     x2, #0
    msr     icc_igrpen1_el1, x2
poweroff:
    msr     daifset, #2
    movz    x0, #0x0008
    movk    x0, #0x8400, lsl #16
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    hvc     #0
7:  wfi
    b       7b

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
msg_ok:   .asciz "XLT-GIC-IRQ-OK\r\n"
msg_fail: .asciz "XLT-GIC-IRQ-FAIL\r\n"
