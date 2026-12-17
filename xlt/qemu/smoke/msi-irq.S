/* SPDX-License-Identifier: MIT */
/*
 * M1.32bk GICv2m MSI doorbell smoke (vresearch101, entry 0x00100000).
 *
 * Boots on the AP CPU0 with the machine's own device tree expectations:
 *   - GICv3 distributor/redistributor at 0x10000000/0x10010000 (AP GIC)
 *   - GICv2m MSI frame at 0x1fff0000 (base-spi=32, num-spi=64 in QEMU:
 *     the MSI_TYPER register reads (base_spi + 32) << 16 | num_spi | 0x80000000)
 *   - QEMU's arm_gicv2m maps a doorbell write value V to spi index
 *     V - (base_spi + 32) and pulses GIC input line (base_spi + index), which
 *     gicv3_set_irq() translates to INTID (base_spi + index + 32) = V: the
 *     written value is the INTID itself (matches Linux's gicv2m driver).
 *
 * The guest enables its GIC (group 1), makes SPI 0x4c and 0x43 edge-triggered
 * group-1 SPIs, reads MSI_TYPER, then rings the doorbell at 0x1fff0040 three
 * times (values 0x6c -> INTID 0x4c, 0x63 -> INTID 0x43, 0x6c -> 0x4c), takes
 * each IRQ through VBAR_EL1+0x280, reads ICC_IAR1_EL1 and prints the INTID.
 * Finally it masquerades 0x4c (GICD_ICENABLER2) and rings the doorbell again:
 * that IRQ must not be delivered (count stays 3).
 *
 * Parity check: the serial output is deterministic and must be byte-identical
 * under -accel tcg and -accel xlt, so the delivery path
 *   doorbell write -> arm-gicv2m pulse -> GIC SPI -> CPU IRQ line -> sink ->
 *   engine IRQ -> VBAR_EL1+0x280 -> ICC_IAR1_EL1 is verified end to end.
 *
 * Build: ./build-msi-irq.sh <outdir>      Run: ./run-msi-smoke.sh xlt|tcg
 */

    .section .text
    .globl _start
_start:
    /* UART init (PL011 at 0x20010000) */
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

    adr     x2, msg_begin
    bl      puts

    /* VBAR_EL1 */
    adr     x0, vectors
    msr     vbar_el1, x0
    isb

    /* ---- GICD: group 1, enable all SPIs, prio 0x80, edge for 0x4c / 0x43 ---- */
    movz    x0, #0x0000
    movk    x0, #0x1000, lsl #16       /* 0x10000000 GICD */
    mov     w2, #2
    str     w2, [x0]                    /* GICD_CTLR: EnableGrp1NS */
    mov     w2, #0xffffffff
    str     w2, [x0, #0x84]            /* GICD_IGROUPR1: SPI 32..63 -> grp1 */
    str     w2, [x0, #0x88]            /* GICD_IGROUPR2: SPI 64..95 -> grp1 */
    str     w2, [x0, #0x104]           /* GICD_ISENABLER1 */
    str     w2, [x0, #0x108]           /* GICD_ISENABLER2 (0x4c = bit 12) */
    mov     w2, #0x80808080
    mov     x3, #0x400
1:  str     w2, [x0, x3]               /* GICD_IPRIORITYR 0x40..0x4f */
    add     x3, x3, #4
    cmp     x3, #0x500
    b.lo    1b
    /* GICD_ICFGR4 (INTID 64..79) = 0xc10: 0x4c -> bits 25:24, 0x43 -> bits 7:6 = 0b10 */
    ldr     w3, [x0, #0xc10]
    mov     w2, #0x03000000
    bic     w3, w3, w2
    mov     w2, #0x02000000
    orr     w3, w3, w2
    mov     w2, #0x000000c0
    bic     w3, w3, w2
    mov     w2, #0x00000080
    orr     w3, w3, w2
    str     w3, [x0, #0xc10]

    /* ---- GICR wake + CPU interface ---- */
    movz    x0, #0x0000
    movk    x0, #0x1001, lsl #16       /* 0x10010000 GICR */
    ldr     w2, [x0, #0x14]
    and     w2, w2, #~0x2
    str     w2, [x0, #0x14]
2:  ldr     w2, [x0, #0x14]
    tbnz    w2, #2, 2b
    mov     w2, #1
    msr     icc_sre_el1, x2
    isb
    mov     w2, #0xf0
    msr     icc_pmr_el1, x2
    mov     w2, #1
    msr     icc_igrpen1_el1, x2
    isb

    /* ---- MSI_TYPER read (0x1fff0008) ---- */
    movz    x4, #0x1fff, lsl #16       /* 0x1fff0000 GICv2m */
    ldr     w19, [x4, #8]
    adr     x2, msg_typer
    bl      puts
    mov     x0, x19
    bl      put_hex
    mov     w2, #'\n'
    str     w2, [x1]

    msr     daifclr, #2                /* unmask IRQ */

    /* ---- 1: ring for INTID 0x4c (doorbell value = INTID 0x4c) ---- */
    mov     w20, #1
    mov     w2, #0x4c
    str     w2, [x4, #0x40]
    bl      wait_irq

    /* ---- 2: ring for INTID 0x43 (doorbell value = INTID 0x43) ---- */
    mov     w20, #2
    mov     w2, #0x43
    str     w2, [x4, #0x40]
    bl      wait_irq

    /* ---- 3: ring for INTID 0x4c again (doorbell value = INTID 0x4c) ---- */
    mov     w20, #3
    mov     w2, #0x4c
    str     w2, [x4, #0x40]
    bl      wait_irq

    /* ---- mask 0x4c: GICD_ICENABLER2 (0x188) bit 12; ring again: no delivery ---- */
    movz    x0, #0x0000
    movk    x0, #0x1000, lsl #16
    mov     w2, #0x1000
    str     w2, [x0, #0x188]
    mov     w2, #0x4c
    str     w2, [x4, #0x40]
    mov     x3, #0x400000              /* short bounded delay; no WFI: IRQ masked */
3:  subs    x3, x3, #1
    b.ne    3b

    adr     x2, msg_done
    bl      puts
    adr     x6, irq_count
    ldr     w0, [x6]
    bl      put_hex
    mov     w2, #'\n'
    str     w2, [x1]

    b       poweroff

/*
 * Wait until the IRQ handler counter reaches x20.  The loop spins briefly and
 * then executes WFI while the GIC has the line pending: that exercises the
 * WFI-wake path (the doorbell write asserts the GIC IRQ line, the sink kicks
 * the engine and the engine takes the pending IRQ instead of sleeping).
 */
wait_irq:
    adr     x6, irq_count
    mov     x3, #0x20000
11: ldr     w7, [x6]
    cmp     w7, w20
    b.hs    12f
    subs    x3, x3, #1
    b.ne    11b
    wfi
    b       11b
12: ret

irq_entry:
    /*
     * Preserve x30: this handler calls puts/put_hex, which clobber the link
     * register.  The interrupted wait_irq uses x30 as its return address, and
     * it can be interrupted at any point (TCG takes the IRQ right after the
     * doorbell store, xlt at the next block boundary, e.g. already inside
     * wait_irq); without saving LR the guest would loop back into the
     * handler epilogue after the ERET.
     */
    mov     x22, x30
    mrs     x0, icc_iar1_el1
    movz    x1, #0x0000
    movk    x1, #0x2001, lsl #16
    cmp     w0, #0x3ff
    b.eq    4f
    mov     x21, x0
    adr     x2, msg_irq
    bl      puts
    mov     x0, x21
    bl      put_hex
    mov     w2, #'\n'
    str     w2, [x1]
    adr     x6, irq_count
    ldr     w7, [x6]
    add     w7, w7, #1
    str     w7, [x6]
4:  msr     icc_eoir1_el1, x0
    mov     x30, x22
    eret

poweroff:
    msr     daifset, #2
    movz    x0, #0x0008
    movk    x0, #0x8400, lsl #16       /* PSCI SYSTEM_OFF */
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    hvc     #0
5:  wfi
    b       5b

puts:
    mov     x9, x30
6:  ldrb    w3, [x2], #1
    cbz     w3, 7f
    strb    w3, [x1]
    b       6b
7:  ret     x9

put_hex:
    mov     x9, x30
    mov     x10, #60
8:  lsr     x11, x0, x10
    and     x11, x11, #0xf
    cmp     x11, #9
    b.hi    9f
    add     w11, w11, #'0'
    b       10f
9:  add     w11, w11, #('a' - 10)
10: strb    w11, [x1]
    subs    x10, x10, #4
    b.pl    8b
    ret     x9

    .balign 2048
vectors:
    .rept 0xa0
    nop
    .endr
    b       irq_entry                  /* 0x280: IRQ, current EL with SPx */
    .rept 0xa0
    nop
    .endr

    .data
    .balign 8
irq_count:
    .xword 0

    .section .rodata
msg_begin: .asciz "XLT-MSI-BEGIN\n"
msg_typer: .asciz "XLT-MSI-TYPER="
msg_irq:   .asciz "XLT-MSI-IRQ="
msg_done:  .asciz "XLT-MSI-DONE count="
