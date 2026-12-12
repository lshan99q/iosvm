// SPDX-License-Identifier: MIT
// twomisc: NEON two-register miscellaneous batch (cnt, rbit, compare with #0,
// sqabs/sqneg, sabd/uabd/saba/uaba, addp, shll, sqshrn/uqshrn/sqrshrn, rev16).
.text
.global _start

.macro PRINT_V0
    bl print_v0
.endm

.macro PRINT_V1
    mov v0.16b, v1.16b
    bl print_v0
.endm

.macro PRINT_V2
    mov v0.16b, v2.16b
    bl print_v0
.endm

.macro PRINT_V3
    mov v0.16b, v3.16b
    bl print_v0
.endm

.macro PRINT_D0
    fmov d0, x6
    bl print_v0
.endm

.macro ADDR reg, sym
    adrp \reg, \sym
    add \reg, \reg, :lo12:\sym
.endm

_start:
    mrs x0, cpacr_el1
    orr x0, x0, #(3 << 20)
    msr cpacr_el1, x0
    isb

    // 1-4: cnt / rbit, 16B and 8B forms (upper half must clear on 8B).
    ADDR x0, bytes0
    ldr q1, [x0]
    cnt v0.16b, v1.16b
    PRINT_V0
    ldr d1, [x0]
    cnt v0.8b, v1.8b
    PRINT_V0
    ADDR x0, bytes0
    ldr q1, [x0]
    rbit v0.16b, v1.16b
    PRINT_V0
    ldr d1, [x0]
    rbit v0.8b, v1.8b
    PRINT_V0

    // 5-9: compare with #0, 32-bit signed lanes.
    ADDR x0, sw
    ldr q1, [x0]
    cmeq v0.4s, v1.4s, #0
    PRINT_V0
    cmgt v0.4s, v1.4s, #0
    PRINT_V0
    cmge v0.4s, v1.4s, #0
    PRINT_V0
    cmle v0.4s, v1.4s, #0
    PRINT_V0
    cmlt v0.4s, v1.4s, #0
    PRINT_V0

    // 10-13: cmtst and zero compares in other widths.
    ADDR x0, sw
    ldr q1, [x0]
    ADDR x0, sw2
    ldr q2, [x0]
    cmtst v0.4s, v1.4s, v2.4s
    PRINT_V0
    ADDR x0, bytes0
    ldr q1, [x0]
    cmeq v0.16b, v1.16b, #0
    PRINT_V0
    ADDR x0, hw
    ldr q1, [x0]
    cmgt v0.8h, v1.8h, #0
    PRINT_V0
    ADDR x0, dw
    ldr q1, [x0]
    cmge v0.2d, v1.2d, #0
    PRINT_V0

    // 14-15: abs/neg (wrapping) and sqabs/sqneg (saturating).
    ADDR x0, sw
    ldr q1, [x0]
    abs v0.4s, v1.4s
    PRINT_V0
    neg v0.4s, v1.4s
    PRINT_V0
    sqabs v0.4s, v1.4s
    PRINT_V0
    sqneg v0.4s, v1.4s
    PRINT_V0
    ADDR x0, sb
    ldr q1, [x0]
    sqabs v0.16b, v1.16b
    PRINT_V0
    sqneg v0.16b, v1.16b
    PRINT_V0
    ADDR x0, sh
    ldr q1, [x0]
    sqneg v0.8h, v1.8h
    PRINT_V0

    // 22-25: sabd/uabd and saba/uaba (accumulator comes from the destination).
    ADDR x0, sw
    ldr q1, [x0]
    ADDR x0, sw2
    ldr q2, [x0]
    sabd v0.4s, v1.4s, v2.4s
    PRINT_V0
    ADDR x0, ub
    ldr q1, [x0]
    ADDR x0, ub2
    ldr q2, [x0]
    uabd v0.16b, v1.16b, v2.16b
    PRINT_V0
    ADDR x0, acc32
    ldr q0, [x0]
    sabd v3.4s, v1.4s, v2.4s
    saba v0.4s, v1.4s, v2.4s
    PRINT_V0
    ADDR x0, acc8
    ldr q0, [x0]
    uaba v0.16b, v1.16b, v2.16b
    PRINT_V0

    // 26-31: addp vector forms (2S/4S/2D/8H/16B).
    ADDR x0, addp32
    ldr q1, [x0]
    ldr q2, [x0, #16]
    addp v0.4s, v1.4s, v2.4s
    PRINT_V0
    addp v0.2d, v1.2d, v2.2d
    PRINT_V0
    ADDR x0, addp16
    ldr q1, [x0]
    ldr q2, [x0, #16]
    addp v0.8h, v1.8h, v2.8h
    PRINT_V0
    addp v0.16b, v1.16b, v2.16b
    PRINT_V0
    addp v0.2s, v1.2s, v2.2s
    PRINT_V0

    // 32: addp scalar (D destination).
    ADDR x0, addp32
    ldr q1, [x0]
    addp d0, v1.2d
    PRINT_D0

    // 34-35: shll / shll2 (8-bit -> 16-bit long shift left).
    ADDR x0, bytes0
    ldr q1, [x0]
    shll v0.8h, v1.8b, #8
    PRINT_V0
    shll2 v0.8h, v1.16b, #8
    PRINT_V0

    // 36-38: saturating narrow shifts.
    ADDR x0, hw
    ldr q1, [x0]
    sqshrn v0.8b, v1.8h, #8
    PRINT_V0
    ADDR x0, big32
    ldr q1, [x0]
    uqshrn v0.4h, v1.4s, #8
    PRINT_V0
    ADDR x0, hw
    ldr q1, [x0]
    sqrshrn v0.8b, v1.8h, #8
    PRINT_V0

    // 39-40: rev sanity (covered by vec4, kept for cross-checking).
    ADDR x0, bytes0
    ldr q1, [x0]
    rev16 v0.16b, v1.16b
    PRINT_V0
    rev64 v0.2s, v1.2s
    PRINT_V0

    mov x0, #0x18
    mov x1, #0
    hlt #0xf000

// print_v0: print the low 16 bytes of v0 as 32 hex digits followed by '\n'.
print_v0:
    mov x27, x0
    mov x28, x1
    ADDR x19, buf
    str q0, [x19]
    ADDR x20, hexdigits
    ADDR x21, hexbuf
    mov x22, #0
    mov x23, #16
1:
    ldrb w24, [x19], #1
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
    mov x0, #4
    mov x1, x21
    hlt #0xf000
    mov x0, x27
    mov x1, x28
    ret

.data
.balign 16
bytes0: .byte 0x00,0x01,0x03,0x07,0x0f,0x1f,0x3f,0x7f,0x80,0xff,0x55,0xaa,0x0f,0xf0,0x33,0xcc
.balign 16
sw:     .word -5,-1,0,0x80000000
.balign 16
sw2:    .word 1,4,0,0x7fffffff
.balign 16
hw:     .hword -32768,-1,0,1,32767,-2,2,300
.balign 16
dw:     .dword -1,0
.balign 16
sb:     .byte -128,127,-1,1,0,-5,100,-100
        .byte 12,-12,33,-33,0x7f,0x80,5,6
.balign 16
sh:     .hword -32768,32767,1,-1,0,5,-5,100
.balign 16
ub:     .byte 0,1,10,100,200,255,7,99, 128,127,1,2,3,4,5,6
.balign 16
ub2:    .byte 5,0,20,50,100,5,255,0, 1,200,8,9,10,11,12,13
.balign 16
acc32:  .word 100,200,300,400
.balign 16
acc8:   .byte 10,20,30,40,50,60,70,80, 90,100,110,120,130,140,150,160
.balign 16
addp32: .word 1,2,3,4, 5,6,7,8
.balign 16
addp16: .hword 1,2,3,4,5,6,7,8, 9,10,11,12,13,14,15,16
.balign 16
big32:  .word 0x12345678,0xffff,0x10000,0x7fffffff
hexdigits: .ascii "0123456789abcdef"
.bss
.balign 16
buf:    .space 16
hexbuf: .space 40
