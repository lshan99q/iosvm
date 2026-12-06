// SPDX-License-Identifier: MIT
// lse: ARMv8.1 LSE atomics used by the kernel path (ldadd family, swp, cas)
// across sizes b/h/w/x, acquire/release variants and a page-boundary address.
// Each line prints 16 bytes: old value returned by the instruction (little
// endian, 8 bytes) followed by the resulting memory value (8 bytes).
.text
.global _start

.macro PRINT_PAIR old, new
    str \old, [x19]
    str \new, [x19, #8]
    bl print_buf
.endm

.macro ADDR reg, sym
    adrp \reg, \sym
    add \reg, \reg, :lo12:\sym
.endm

// x19 = buf, x1 = data address, x8/x9 = source and destination.

_start:
    mrs x0, cpacr_el1
    orr x0, x0, #(3 << 20)
    msr cpacr_el1, x0
    isb
    ADDR x19, buf

    // 1: ldadd 32-bit: old 5, new 8.
    ADDR x1, m1
    mov w8, #3
    ldadd w8, w8, [x1]
    mov w8, w8
    ldr w10, [x1]
    PRINT_PAIR x8, x10

    // 2: ldadd 64-bit: old 100, new 123.
    ADDR x1, m2
    mov x9, #23
    ldadd x9, x9, [x1]
    ldr x10, [x1]
    PRINT_PAIR x9, x10

    // 3: ldaddb: old 10, new 210 (mod 256).
    ADDR x1, m3
    mov w9, #200
    ldaddb w9, w9, [x1]
    mov w9, w9
    ldrb w10, [x1]
    PRINT_PAIR x9, x10

    // 4: ldaddh: old 0x1234, new 0x2345.
    ADDR x1, m4
    mov w9, #0x1111
    ldaddh w9, w9, [x1]
    mov w9, w9
    ldrh w10, [x1]
    PRINT_PAIR x9, x10

    // 5: ldclr: 0xff & ~0x0f = 0xf0.
    ADDR x1, m5
    mov w9, #0x0f
    ldclr w9, w9, [x1]
    mov w9, w9
    ldr w10, [x1]
    PRINT_PAIR x9, x10

    // 6: ldeor: 0xff ^ 0x55 = 0xaa.
    ADDR x1, m6
    mov w9, #0x55
    ldeor w9, w9, [x1]
    mov w9, w9
    ldr w10, [x1]
    PRINT_PAIR x9, x10

    // 7: ldset: 0x12 | 0x40 = 0x52.
    ADDR x1, m7
    mov w9, #0x40
    ldset w9, w9, [x1]
    mov w9, w9
    ldr w10, [x1]
    PRINT_PAIR x9, x10

    // 8: ldsmax: max(-5, -1) = -1.
    ADDR x1, m8
    mov w9, #-1
    ldsmax w9, w9, [x1]
    mov w9, w9
    ldr w10, [x1]
    PRINT_PAIR x9, x10

    // 9: ldsmin: min(-5, -7) = -7.
    ADDR x1, m9
    mov w9, #-7
    ldsmin w9, w9, [x1]
    mov w9, w9
    ldr w10, [x1]
    PRINT_PAIR x9, x10

    // 10: ldumax: max(5, 0x80000000) = 0x80000000.
    ADDR x1, m10
    mov w9, #0x80000000
    ldumax w9, w9, [x1]
    mov w9, w9
    ldr w10, [x1]
    PRINT_PAIR x9, x10

    // 11: ldumin: min(5, 1) = 1.
    ADDR x1, m11
    mov w9, #1
    ldumin w9, w9, [x1]
    mov w9, w9
    ldr w10, [x1]
    PRINT_PAIR x9, x10

    // 12: ldaddal 64-bit (acquire-release): old 7, new 15.
    ADDR x1, m12
    mov x9, #8
    ldaddal x9, x9, [x1]
    ldr x10, [x1]
    PRINT_PAIR x9, x10

    // 13: ldaddl 32-bit (release): old 3, new 5.
    ADDR x1, m13
    mov w9, #2
    ldaddl w9, w9, [x1]
    mov w9, w9
    ldr w10, [x1]
    PRINT_PAIR x9, x10

    // 14: stadd (Rt = xzr) must not modify the source/dest register: x6 stays 0x55,
    // memory becomes 4 + 6 = 10.
    ADDR x1, m14
    mov x6, #0x55
    mov w8, #6
    stadd w8, [x1]
    ldr w10, [x1]
    PRINT_PAIR x6, x10

    // 15: stclr: 0xff & ~0x0f = 0xf0.
    ADDR x1, m15
    mov w9, #0x0f
    stclr w9, [x1]
    ldr w10, [x1]
    PRINT_PAIR x10, x10

    // 16: swp 32-bit: old 0x1111, new 0x2222.
    ADDR x1, m16
    mov w2, #0x2222
    swp w2, w3, [x1]
    mov w3, w3
    ldr w10, [x1]
    PRINT_PAIR x3, x10

    // 17: swpa 64-bit: old 0x1122334455, new 0x66778899aa.
    ADDR x1, m17
    ADDR x0, val17
    ldr x2, [x0]
    swpa x2, x3, [x1]
    ldr x10, [x1]
    PRINT_PAIR x3, x10

    // 18: cas success: old 5, memory replaced by 9.
    ADDR x1, m18
    mov w2, #5
    mov w3, #9
    cas w2, w3, [x1]
    mov w2, w2
    ldr w10, [x1]
    PRINT_PAIR x2, x10

    // 19: cas mismatch: old 9 returned, memory unchanged 9.
    ADDR x1, m19
    mov w2, #5
    mov w3, #7
    cas w2, w3, [x1]
    mov w2, w2
    ldr w10, [x1]
    PRINT_PAIR x2, x10

    // 20: casa 64-bit success: old 0x10, memory 0x20.
    ADDR x1, m20
    mov x2, #0x10
    mov x3, #0x20
    casa x2, x3, [x1]
    ldr x10, [x1]
    PRINT_PAIR x2, x10

    // 21: casalb byte success: old 3, memory 4.
    ADDR x1, m21
    mov w2, #3
    mov w3, #4
    casalb w2, w3, [x1]
    mov w2, w2
    ldrb w10, [x1]
    PRINT_PAIR x2, x10

    // 22: casb mismatch: old 3 returned, memory unchanged 3.
    ADDR x1, m22
    mov w2, #9
    mov w3, #4
    casb w2, w3, [x1]
    mov w2, w2
    ldrb w10, [x1]
    PRINT_PAIR x2, x10

    // 23: ldadd 64-bit at the last 8 bytes of a page.
    ADDR x1, m_page_end
    mov x9, #1
    ldadd x9, x9, [x1]
    ldr x10, [x1]
    PRINT_PAIR x9, x10

    // 24: ldaddal 64-bit at the last 8 bytes of a page.
    ADDR x1, m_page_end
    mov x9, #0x10
    ldaddal x9, x9, [x1]
    ldr x10, [x1]
    PRINT_PAIR x9, x10

    mov x0, #0x18
    mov x1, #0
    hlt #0xf000

print_buf:
    mov x27, x0
    mov x28, x1
    adrp x20, hexdigits
    add x20, x20, :lo12:hexdigits
    adrp x21, hexbuf
    add x21, x21, :lo12:hexbuf
    mov x26, x19
    mov x22, #0
    mov x23, #16
1:
    ldrb w24, [x26], #1
    lsr w25, w24, #4
    and w24, w24, #0xf
    ldrb w25, [x20, w25, uxtw]
    strb w25, [x21, x22]
    add x22, x22, #1
    ldrb w24, [x20, w24, uxtw]
    strb w24, [x21, x22]
    add x22, x22, #1
    subs x23, x23, #1
    b.ne 1b
    mov w24, #'\n'
    strb w24, [x21, x22]
    add x22, x22, #1
    mov w24, #0
    strb w24, [x21, x22]
    mov x0, #0x04
    adrp x1, hexbuf
    add x1, x1, :lo12:hexbuf
    hlt #0xf000
    mov x0, x27
    mov x1, x28
    ret

.data
.balign 64
m1:   .word 5
.balign 8
m2:   .quad 100
m3:   .byte 10
.balign 2
m4:   .hword 0x1234
.balign 8
m5:   .word 0xff
m6:   .word 0xff
m7:   .word 0x12
m8:   .word 0xfffffffb
m9:   .word 0xfffffffb
m10:  .word 5
m11:  .word 5
    .balign 8
m12:  .quad 7
m13:  .word 3
m14:  .word 4
m15:  .word 0xff
m16:  .word 0x1111
    .balign 8
m17:  .quad 0x1122334455
m18:  .word 5
m19:  .word 9
    .balign 8
m20:  .quad 0x10
m21:  .byte 3
m22:  .byte 3
.balign 4096
.space 4088
m_page_end: .quad 0x1122334455667788
val17: .quad 0x66778899aa
hexdigits: .asciz "0123456789abcdef"

.bss
.balign 16
buf:    .skip 16
hexbuf: .skip 48
