/*
 * xlt accelerometer boot smoke payload (vphone / vresearch101).
 *
 * The machine resets the boot CPU to VR_FIRMWARE base 0x00100000 and vresearch101
 * passes its firmware image (loaded with -bios) as the reset vector, so this raw
 * blob is assembled and linked there.
 *
 * What it exercises under `-M vresearch101 -accel xlt`:
 *   1. EL1h execution from the firmware RAM window (the engine's flat window)
 *   2. PL011 (VR_UART @ 0x20010000) MMIO writes -> QEMU AddressSpace callback
 *   3. CNTVCT_EL0/CNTFRQ_EL0 reads          -> engine timer domain (62.5 MHz, accel callback)
 *   4. PSCI SYSTEM_OFF over HVC             -> QEMU clean shutdown
 *
 * The banner on the serial console is the observable milestone:
 *     XLT-QEMU-BOOT-OK
 */
    .section .text
    .globl _start
_start:
    /* --- PL011 init: 8N1, TXE|UARTEN, 115200 @ 24 MHz --- */
    movz    x1, #0x0000
    movk    x1, #0x2001, lsl #16          /* x1 = 0x20010000 (VR_UART) */
    mov     w2, #0x70                     /* LCR_H: 8 bits, no parity, 1 stop */
    str     w2, [x1, #0x2c]
    mov     w2, #13                       /* IBRD = 24 MHz / (16 * 115200) */
    str     w2, [x1, #0x24]
    mov     w2, #1                        /* FBRD */
    str     w2, [x1, #0x28]
    mov     w2, #0x301                    /* CR: UARTEN | TXE | RXE */
    str     w2, [x1, #0x30]

    /* --- read the timer and stash it in x19 (exercises CNTVCT_EL0; the xlt accel answers
     *     the engine's 62.5 MHz domain, TCG answers the machine's 24 MHz gt_cntfrq) --- */
    isb
    mrs     x19, cntvct_el0
    mrs     x20, cntfrq_el0

    /* --- banner --- */
    adr     x2, banner
1:  ldrb    w3, [x2], #1
    cbz     w3, 2f
    strb    w3, [x1]                      /* UARTDR */
    b       1b
2:
    /* --- banner with the timer values (hex) --- */
    adr     x2, msg_vct
3:  ldrb    w3, [x2], #1
    cbz     w3, 4f
    strb    w3, [x1]
    b       3b
4:
    mov     x0, x19
    bl      put_hex
    adr     x2, msg_frq
5:  ldrb    w3, [x2], #1
    cbz     w3, 6f
    strb    w3, [x1]
    b       5b
6:
    mov     x0, x20
    bl      put_hex
    mov     w2, #'\n'
    str     w2, [x1]

    /* --- PSCI SYSTEM_OFF over HVC (vresearch101's psci-conduit) --- */
    movz    x0, #0x0008
    movk    x0, #0x8400, lsl #16          /* 0x84000008 = PSCI SYSTEM_OFF */
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    hvc     #0
7:  wfi
    b       7b

/* put_hex: print x0 as 16 hex digits through the UART in x1 */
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

    .section .rodata
banner:  .asciz "\r\nXLT-QEMU-BOOT-OK\r\n"
msg_vct: .asciz "cntvct_el0="
msg_frq: .asciz " cntfrq_el0="
