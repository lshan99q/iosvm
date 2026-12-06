// SPDX-License-Identifier: MIT
// Independent t170 probe: an unaligned LSE ldadd must take a synchronous
// data abort with ESR.ISS = DFSC 0x21 (alignment fault) on both TCG and xlt.
    .section .text.start, "ax"
    .globl _start
_start:
    adr x0, vectors
    msr vbar_el1, x0
    isb
    adr x1, dat
    add x1, x1, #1          // deliberately misaligned
    mov w8, #1
    ldadd w8, w8, [x1]      // must fault before any write
    adr x1, msg_nofault
    mov x0, #0x04
    hlt #0xf000
    b done

    .balign 0x800
vectors:
    .balign 0x80
    b done                  // 0x000 sync
    .balign 0x80
    b done                  // 0x080 IRQ
    .balign 0x80
    b done                  // 0x100 FIQ
    .balign 0x80
    b fault                 // 0x180 SError
    .balign 0x80
    b fault                 // 0x200 sync EL1t/current EL SP0
    .balign 0x80
    b fault                 // 0x280 IRQ
    .balign 0x80
    b fault                 // 0x300 FIQ
    .balign 0x80
    b fault                 // 0x380 SError

fault:
    mrs x20, esr_el1
    mrs x21, far_el1
    mrs x22, elr_el1
    adr x1, msg_fault
    mov x0, #0x04
    hlt #0xf000
    mov x4, x20
    bl phex
    mov x4, x21
    bl phex
    mov x4, x22
    bl phex

done:
    mov x0, #0x18
    mov x1, #0
    hlt #0xf000
1:  b 1b

phex:
    adr x9, hexbuf
    mov w5, #28
2:
    lsl w6, w4, w5
    lsr w6, w6, #28
    cmp w6, #9
    add w7, w6, #'0'
    b.ls 3f
    add w7, w6, #('a' - 10)
3:
    strb w7, [x9], #1
    subs w5, w5, #4
    b.ge 2b
    mov w7, #'\n'
    strb w7, [x9]
    adr x1, hexbuf
    mov x0, #0x04
    hlt #0xf000
    ret

    .section .data
    .balign 8
dat:  .word 0x11223344
      .word 0
hexbuf: .zero 16
msg_fault: .asciz "unaligned-fault esr far elr:\n"
msg_nofault: .asciz "unaligned-nofault\n"
