/* SPDX-License-Identifier: MIT */
/*
 * M1.32bo (t153) WFI/park wake-up stress payload (vresearch101, entry 0x00100000).
 *
 * A parked vCPU is woken 512 times from WFI by its own EL1 virtual timer:
 * the guest arms CNTV_TVAL/CNTV_CTL with a 100 us period, unmasks IRQ, and runs
 * "wfi" in a loop.  Every wake-up must enter VBAR_EL1+0x280 with ICC_IAR1_EL1 == 27
 * (PPI 27), the handler re-arms TVAL and counts; the guest then prints the count.
 * The printed count can exceed 512 by one or two entries: if the host takes longer
 * than 100 us between "msr cntv_ctl_el0" and the first "wfi" (a cold engine
 * dispatch does), the timer is already expired when IRQ is unmasked, so the
 * handler runs at ELR=0x1000c0 before the loop starts.  Those extra entries are
 * legal interrupts, not lost wake-ups; run-wfi-stress.sh accepts 512..520.
 *
 * Why this is the t149/t153 race test: QEMU's timer asserts the GIC line while the
 * xlt vCPU thread has released the BQL.  The accelerator's sink latches level=1 and
 * sets CPU_INTERRUPT_HARD; if the engine's slice had already decided to park on WFI,
 * an unconditional cpu_reset_interrupt(HARD) at the park point drops the pending
 * interrupt and the vCPU thread sleeps forever (cs->halted=1, no interrupt_request,
 * level has no new edge).  With the park fix the high line keeps HARD set, so the
 * thread re-enters xlt_cpu_exec() and the engine takes the IRQ at the WFI boundary.
 * 512 wake-ups make the window (timer expiry vs. slice end) hit repeatedly; a lost
 * wake-up leaves the loop short or the run hung until TIMEOUT.
 *
 * Build: ./build-wfi-stress.sh <outdir>      Run: ./run-wfi-stress.sh xlt|tcg
 */

    .section .text
    .globl _start
_start:
    /* UART base in x5 (vresearch101 PL011 at 0x20010000 bound to stdio) */
    movz    x5, #0x0000
    movk    x5, #0x2001, lsl #16
    mov     w2, #0x70
    str     w2, [x5, #0x2c]
    mov     w2, #13
    str     w2, [x5, #0x24]
    mov     w2, #1
    str     w2, [x5, #0x28]
    mov     w2, #0x301
    str     w2, [x5, #0x30]

    /* VBAR_EL1 */
    adr     x0, vectors
    msr     vbar_el1, x0
    isb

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
1:  ldr     w2, [x0, #0x14]
    tbnz    w2, #2, 1b                 /* wait ChildrenAsleep clear */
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

    /* counters (bad = unexpected INTID / spurious) */
    adr     x0, counter
    str     xzr, [x0]
    adr     x0, bad
    str     xzr, [x0]

    /* Arm the EL1 virtual timer: 2400 ticks = 100 us at 24 MHz, unmasked. */
    mov     x2, #2400
    msr     cntv_tval_el0, x2
    mov     x2, #1
    msr     cntv_ctl_el0, x2
    isb
    msr     daifclr, #2                /* unmask IRQ */

    /* 512 WFI wake-ups; each one must be taken in the handler below. */
    mov     x19, #512
2:  wfi
    subs    x19, x19, #1
    b.ne    2b

    /* Stop the timer and mask IRQ before reporting. */
    msr     daifset, #2
    msr     cntv_ctl_el0, xzr
    mov     w2, #0
    msr     icc_igrpen1_el1, x2

    adr     x2, msg_begin
    bl      puts
    adr     x0, counter
    ldr     x0, [x0]
    bl      put_hex
    adr     x2, msg_bad
    bl      puts
    adr     x0, bad
    ldr     x0, [x0]
    bl      put_hex
    adr     x2, msg_ok
    bl      puts
    b       poweroff

/* x2 = NUL-terminated string, x5 = UART base */
puts:
    ldrb    w3, [x2], #1
    cbz     w3, 3f
    strb    w3, [x5]
    b       puts
3:  ret

/* x0 = value, x5 = UART base; prints 16 hex digits */
put_hex:
    mov     x4, #16
4:  lsr     x6, x0, #60
    and     x6, x6, #0xf
    cmp     x6, #10
    b.lo    5f
    add     x6, x6, #('a' - 10)
    b       6f
5:  add     x6, x6, #'0'
6:  strb    w6, [x5]
    lsl     x0, x0, #4
    subs    x4, x4, #1
    b.ne    4b
    ret

irq_entry:
    mov     x22, x30                   /* the handler calls nothing, but be safe */
    mrs     x0, icc_iar1_el1
    cmp     x0, #27
    b.ne    7f
    msr     icc_eoir1_el1, x0
    mov     x2, #2400                  /* re-arm the 100 us timer */
    msr     cntv_tval_el0, x2
    adr     x3, counter
    ldr     x4, [x3]
    add     x4, x4, #1
    str     x4, [x3]
    mov     x30, x22
    eret
7:  /* unexpected INTID: count it, EOI so the GIC does not wedge, return */
    adr     x3, bad
    ldr     x4, [x3]
    add     x4, x4, #1
    str     x4, [x3]
    msr     icc_eoir1_el1, x0
    mov     x30, x22
    eret

poweroff:
    msr     daifset, #2
    movz    x0, #0x0008
    movk    x0, #0x8400, lsl #16
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    hvc     #0
8:  wfi
    b       8b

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
msg_begin: .asciz "XLT-WFI-STRESS count=0x"
msg_bad:   .asciz " bad=0x"
msg_ok:    .asciz "\r\nXLT-WFI-STRESS-OK\r\n"

    .section .bss
    .balign 8
counter:   .space 8
bad:       .space 8
