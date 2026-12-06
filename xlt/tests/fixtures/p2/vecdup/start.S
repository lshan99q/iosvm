// SPDX-License-Identifier: MIT
// AdvSIMD DUP (element), INS (element/general) and byte-element mov forms.
    .macro PRINT
    bl print_v0
    .endm
    .macro PRINT_X reg
    fmov d0, \reg
    bl print_v0
    .endm

    .section .text
    .global _start
_start:
    // Enable FP/SIMD at EL1.
    mrs x0, cpacr_el1
    orr x0, x0, #(3 << 20)
    msr cpacr_el1, x0
    isb

    adr x4, p0
    ldr q0, [x4]
    adr x4, p1
    ldr q1, [x4]
    adr x4, p2
    ldr q2, [x4]

    dup v0.4s, v1.s[1]
    PRINT
    dup v0.2s, v1.s[1]
    PRINT
    dup v0.16b, v1.b[15]
    PRINT
    dup v0.8b, v1.b[15]
    PRINT
    dup v0.8h, v1.h[3]
    PRINT
    dup v0.4h, v1.h[2]
    PRINT
    dup v0.2d, v1.d[1]
    PRINT
    dup v0.16b, v1.b[0]
    PRINT
    dup v0.4s, v1.s[3]
    PRINT

    // INS (element): v0 has p2, v2 has p3.
    adr x4, p2
    ldr q0, [x4]
    adr x4, p3
    ldr q3, [x4]
    ins v0.s[1], v3.s[2]
    PRINT
    ins v0.b[3], v3.b[0]
    PRINT
    ins v0.h[1], v3.h[5]
    PRINT
    ins v0.d[1], v3.d[0]
    PRINT
    ins v0.b[15], v3.b[15]
    PRINT

    // INS (general).
    adr x4, p2
    ldr q0, [x4]
    mov w2, #0x5a
    ins v0.b[3], w2
    PRINT
    mov w3, #0x1234
    ins v0.h[1], w3
    PRINT
    movz w4, #0xa5a5
    movk w4, #0xa5a5, lsl #16
    ins v0.s[2], w4
    PRINT
    movz x5, #0x7788
    movk x5, #0x5566, lsl #16
    movk x5, #0x3344, lsl #32
    movk x5, #0x1122, lsl #48
    ins v0.d[1], x5
    PRINT

    // UMOV / SMOV byte and lane forms.
    adr x4, p4
    ldr q0, [x4]
    umov w6, v0.b[3]
    PRINT_X x6
    umov w7, v0.b[15]
    PRINT_X x7
    umov x8, v0.d[1]
    PRINT_X x8
    smov w9, v0.b[3]
    PRINT_X x9
    umov w10, v0.b[7]
    PRINT_X x10

    // mov element aliases (same encodings as INS element).
    adr x4, p2
    ldr q0, [x4]
    adr x4, p3
    ldr q3, [x4]
    mov v0.s[2], v3.s[3]
    PRINT
    mov v0.h[0], v3.h[7]
    PRINT

    mov x0, #0x18
    mov x1, #0
    hlt #0xf000
1:  b 1b

print_v0:
    mov x27, x0
    mov x28, x1
    adr x19, buf
    st1 {v0.16b}, [x19]
    adr x20, hexbuf
    mov x21, #0
1:
    ldrb w22, [x19, x21]
    lsr w23, w22, #4
    and w22, w22, #0xf
    adr x24, hexdigits
    ldrb w23, [x24, w23, uxtw]
    add x25, x21, x21
    add x25, x20, x25
    strb w23, [x25]
    ldrb w22, [x24, w22, uxtw]
    strb w22, [x25, #1]
    add x21, x21, #1
    cmp x21, #16
    b.ne 1b
    mov x0, #4
    adr x1, hexbuf
    hlt #0xf000
    mov x0, #4
    adr x1, newline
    hlt #0xf000
    mov x0, x27
    mov x1, x28
    ret

    .section .data
    .balign 16
p0: .byte 0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff
    .balign 16
p1: .byte 0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,0x10
    .balign 16
p2: .byte 0x80,0x81,0x82,0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,0x8b,0x8c,0x8d,0x8e,0x8f
    .balign 16
p3: .byte 0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27,0x28,0x29,0x2a,0x2b,0x2c,0x2d,0x2e,0x2f
    .balign 16
p4: .byte 0x10,0x21,0x32,0x43,0x54,0x65,0x76,0x87,0x98,0xa9,0xba,0xcb,0xdc,0xed,0xfe,0x0f
hexdigits: .ascii "0123456789abcdef"
newline: .byte 0x0a
    .section .bss
    .balign 16
buf:   .space 16
hexbuf: .space 40
