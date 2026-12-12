// SPDX-License-Identifier: MIT
// vec4: ASIMD batch 3 (tbl/tbx, zip/uzp/trn, rev, structured ld/st + lane
// forms + ld1r-ld4r, across-vector reductions) plus the shift/saturating
// forms left untested by vec3 (sli/sri/srshr/urshr/srsra/ssra/usra, ushl/sshl).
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

.macro PRINT_V4
    mov v0.16b, v4.16b
    bl print_v0
.endm

.macro PRINT_V5
    mov v0.16b, v5.16b
    bl print_v0
.endm

.macro PRINT_X reg
    fmov d0, \reg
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

    // 1: tbl identity, tbl out-of-range -> 0, tbx out-of-range keeps old.
    ADDR x0, t0
    ldr q1, [x0]
    ADDR x0, idx0
    ldr q2, [x0]
    tbl v0.16b, {v1.16b}, v2.16b
    PRINT_V0
    ADDR x0, idx_oor
    ldr q2, [x0]
    tbl v0.16b, {v1.16b}, v2.16b
    PRINT_V0
    ADDR x0, oldpat
    ldr q0, [x0]
    tbx v0.16b, {v1.16b}, v2.16b
    PRINT_V0

    // 2: tbl with 2 and 4 tables, 8B and 16B forms.
    ADDR x0, t0
    ldr q1, [x0]
    ldr q2, [x0, #16]
    ADDR x0, idx2tab
    ldr q3, [x0]
    tbl v0.16b, {v1.16b, v2.16b}, v3.16b
    PRINT_V0

    ADDR x0, t0
    ldr d1, [x0]
    ldr d2, [x0, #8]
    ldr d3, [x0, #16]
    ldr d4, [x0, #24]
    ADDR x0, idx4_8b
    ldr d5, [x0]
    tbl v0.8b, {v1.16b, v2.16b, v3.16b, v4.16b}, v5.8b
    PRINT_V0

    ADDR x0, t0
    ldr d1, [x0]
    ADDR x0, idx1_8b
    ldr d2, [x0]
    tbl v0.8b, {v1.16b}, v2.8b
    PRINT_V0

    ADDR x0, t0
    ldr d1, [x0]
    ldr d2, [x0, #8]
    ADDR x0, idx2_8b
    ldr d3, [x0]
    tbl v0.8b, {v1.16b, v2.16b}, v3.8b
    PRINT_V0

    ADDR x0, t0
    ld1 {v1.16b, v2.16b, v3.16b, v4.16b}, [x0]
    ADDR x0, idx4_16b
    ldr q5, [x0]
    tbl v0.16b, {v1.16b, v2.16b, v3.16b, v4.16b}, v5.16b
    PRINT_V0

    // 3: zip/uzp/trn across all element sizes and both Q widths.
    ADDR x0, p0
    ldr q1, [x0]
    ADDR x0, p1
    ldr q2, [x0]
    zip1 v0.16b, v1.16b, v2.16b
    PRINT_V0
    zip2 v0.16b, v1.16b, v2.16b
    PRINT_V0
    uzp1 v0.16b, v1.16b, v2.16b
    PRINT_V0
    uzp2 v0.16b, v1.16b, v2.16b
    PRINT_V0
    trn1 v0.16b, v1.16b, v2.16b
    PRINT_V0
    trn2 v0.16b, v1.16b, v2.16b
    PRINT_V0
    zip1 v0.8h, v1.8h, v2.8h
    PRINT_V0
    zip2 v0.4s, v1.4s, v2.4s
    PRINT_V0
    zip1 v0.2d, v1.2d, v2.2d
    PRINT_V0
    uzp1 v0.4h, v1.4h, v2.4h
    PRINT_V0
    uzp2 v0.8h, v1.8h, v2.8h
    PRINT_V0
    trn1 v0.4h, v1.4h, v2.4h
    PRINT_V0
    trn2 v0.2d, v1.2d, v2.2d
    PRINT_V0
    zip1 v0.8b, v1.8b, v2.8b
    PRINT_V0
    zip2 v0.4h, v1.4h, v2.4h
    PRINT_V0
    uzp2 v0.8b, v1.8b, v2.8b
    PRINT_V0
    trn2 v0.8b, v1.8b, v2.8b
    PRINT_V0

    // 4: rev16/rev32/rev64.
    ADDR x0, p0
    ldr q1, [x0]
    rev16 v0.16b, v1.16b
    PRINT_V0
    rev32 v0.16b, v1.16b
    PRINT_V0
    rev64 v0.16b, v1.16b
    PRINT_V0
    rev64 v0.4s, v1.4s
    PRINT_V0
    rev32 v0.8h, v1.8h
    PRINT_V0
    rev16 v0.8b, v1.8b
    PRINT_V0

    // 5: ld1/st1 with 1, 2 and 4 registers, post-index writeback.
    ADDR x0, m32
    ld1 {v0.16b}, [x0]
    PRINT_V0
    ADDR x0, m32
    ld1 {v0.16b, v1.16b}, [x0], #32
    PRINT_V0
    PRINT_V1
    PRINT_X x0
    ADDR x0, m32
    ld1 {v0.8b, v1.8b, v2.8b, v3.8b}, [x0]
    PRINT_V0
    PRINT_V2
    PRINT_V3
    ADDR x0, m32
    ld1 {v0.16b}, [x0], #16
    PRINT_X x0

    // 6: ld2/ld3/ld4 interleaved structures.
    ADDR x0, m32
    ld2 {v0.16b, v1.16b}, [x0]
    PRINT_V0
    PRINT_V1
    ADDR x0, m32
    ld2 {v0.4s, v1.4s}, [x0]
    PRINT_V0
    PRINT_V1
    ADDR x0, m64
    ld3 {v0.8h, v1.8h, v2.8h}, [x0]
    PRINT_V0
    PRINT_V1
    PRINT_V2
    ADDR x0, m64
    ld4 {v0.16b, v1.16b, v2.16b, v3.16b}, [x0]
    PRINT_V0
    PRINT_V1
    PRINT_V2
    PRINT_V3

    // 7: st1/st2/st3/st4 round-trips.
    ADDR x0, m64
    ld2 {v0.16b, v1.16b}, [x0]
    ADDR x1, out64
    st2 {v0.16b, v1.16b}, [x1]
    ld1 {v2.16b}, [x1]
    PRINT_V2
    add x1, x1, #16
    ld1 {v3.16b}, [x1]
    PRINT_V3
    ADDR x0, m64
    ld4 {v0.8h, v1.8h, v2.8h, v3.8h}, [x0]
    ADDR x1, out64
    st4 {v0.8h, v1.8h, v2.8h, v3.8h}, [x1], #64
    PRINT_X x1
    ADDR x1, out64
    ld1 {v4.8h, v5.8h}, [x1]
    PRINT_V4
    PRINT_V5
    ADDR x0, m64
    ld3 {v0.8h, v1.8h, v2.8h}, [x0]
    ADDR x1, out64
    st3 {v0.8h, v1.8h, v2.8h}, [x1], #48
    PRINT_X x1

    // 8: lane forms: ld1/ld2/ld3/ld4 with lane and post-index.
    ADDR x0, lm16
    movi v0.16b, #0
    ld1 {v0.b}[3], [x0], #1
    ld1 {v0.b}[11], [x0], #1
    PRINT_V0
    PRINT_X x0
    ADDR x0, lm32
    movi v0.16b, #0
    ld1 {v0.s}[1], [x0]
    add x0, x0, #8
    ld1 {v0.s}[3], [x0]
    PRINT_V0
    ADDR x0, lm16
    movi v0.16b, #0
    movi v1.16b, #0
    ld2 {v0.h, v1.h}[3], [x0]
    PRINT_V0
    PRINT_V1
    ADDR x0, lm32
    movi v0.16b, #0
    movi v1.16b, #0
    movi v2.16b, #0
    ld3 {v0.s, v1.s, v2.s}[1], [x0]
    PRINT_V0
    PRINT_V1
    PRINT_V2
    ADDR x0, lm16
    movi v0.16b, #0
    movi v1.16b, #0
    movi v2.16b, #0
    movi v3.16b, #0
    ld4 {v0.b, v1.b, v2.b, v3.b}[7], [x0]
    PRINT_V0
    PRINT_V1
    PRINT_V2
    PRINT_V3

    // 9: lane stores and read-back.
    ADDR x1, out64
    ADDR x0, lm16
    ldr q0, [x0]
    st1 {v0.b}[5], [x1], #1
    PRINT_X x1
    ADDR x1, out64
    movi v2.16b, #0
    ld1 {v2.b}[6], [x1]
    PRINT_V2
    ADDR x1, out64
    ADDR x0, lm32
    ldr q0, [x0]
    ldr q1, [x0, #16]
    st2 {v0.h, v1.h}[3], [x1], #4
    PRINT_X x1
    ADDR x1, out64
    movi v2.16b, #0
    ld1 {v2.h}[3], [x1]
    PRINT_V2
    ADDR x1, out64
    ADDR x0, lm32
    ldr q0, [x0]
    ldr q1, [x0, #16]
    ldr q2, [x0, #32]
    st3 {v0.s, v1.s, v2.s}[1], [x1], #12
    PRINT_X x1
    ADDR x1, out64
    movi v2.16b, #0
    ld1 {v2.s}[1], [x1]
    PRINT_V2

    // 10: ld1r/ld2r/ld3r/ld4r replicate loads.
    ADDR x0, m16
    ld1r {v0.16b}, [x0]
    PRINT_V0
    ADDR x0, m32
    ld2r {v0.8h, v1.8h}, [x0]
    PRINT_V0
    PRINT_V1
    ADDR x0, m32
    ld3r {v0.4s, v1.4s, v2.4s}, [x0]
    PRINT_V0
    PRINT_V1
    PRINT_V2
    ADDR x0, m64
    ld4r {v0.8h, v1.8h, v2.8h, v3.8h}, [x0]
    PRINT_V0
    PRINT_V1

    // 11: across-vector reductions, byte/half/word lanes and Q widths.
    ADDR x0, r16
    ldr q1, [x0]
    addv b0, v1.16b
    PRINT_V0
    addv h0, v1.8h
    PRINT_V0
    addv s0, v1.4s
    PRINT_V0
    addv b0, v1.8b
    PRINT_V0
    ADDR x0, rneg
    ldr q1, [x0]
    uminv b0, v1.16b
    PRINT_V0
    umaxv b0, v1.16b
    PRINT_V0
    sminv b0, v1.16b
    PRINT_V0
    smaxv b0, v1.16b
    PRINT_V0
    smaxv h0, v1.8h
    PRINT_V0
    uminv s0, v1.4s
    PRINT_V0
    saddlv h0, v1.8b
    PRINT_V0
    uaddlv h0, v1.8b
    PRINT_V0
    saddlv s0, v1.4h
    PRINT_V0
    uaddlv s0, v1.4h
    PRINT_V0
    saddlv d0, v1.4s
    PRINT_V0
    smaxv h0, v1.4h
    PRINT_V0

    // 12: shift/saturating forms not covered by vec3.
    ADDR x0, p0
    ldr q1, [x0]
    ADDR x0, p1
    ldr q2, [x0]
    mov v0.16b, v2.16b
    sli v0.8b, v1.8b, #2
    PRINT_V0
    mov v0.16b, v2.16b
    sri v0.8h, v1.8h, #3
    PRINT_V0
    srshr v0.8h, v1.8h, #2
    PRINT_V0
    urshr v0.8h, v1.8h, #2
    PRINT_V0
    mov v0.16b, v2.16b
    srsra v0.8h, v1.8h, #2
    PRINT_V0
    mov v0.16b, v2.16b
    ssra v0.8h, v1.8h, #2
    PRINT_V0
    mov v0.16b, v2.16b
    usra v0.8h, v1.8h, #2
    PRINT_V0
    shrn v0.8b, v1.8h, #4
    PRINT_V0
    rshrn v0.8b, v1.8h, #4
    PRINT_V0
    sqsub v0.8h, v1.8h, v2.8h
    PRINT_V0
    uqadd v0.4s, v1.4s, v2.4s
    PRINT_V0
    ushl v0.8h, v1.8h, v2.8h
    PRINT_V0
    sshl v0.8h, v1.8h, v2.8h
    PRINT_V0

    mov x0, #0x18
    mov x1, #0
    hlt #0xf000

// Print v0 as 32 hex digits plus newline via semihosting SYS_WRITE0.
print_v0:
    mov x27, x0
    mov x28, x1
    adrp x19, buf
    add x19, x19, :lo12:buf
    str q0, [x19]
    adrp x20, hexdigits
    add x20, x20, :lo12:hexdigits
    adrp x21, hexbuf
    add x21, x21, :lo12:hexbuf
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
.balign 16
// 0..15, 0x80..0x8f
p0:      .byte 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
p1:      .byte 0x80,0x81,0x82,0x83,0x84,0x85,0x86,0x87
         .byte 0x88,0x89,0x8a,0x8b,0x8c,0x8d,0x8e,0x8f
// 4 tables of 16 bytes, 0..63
t0:      .byte 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
t1:      .byte 16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
t2:      .byte 32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47
t3:      .byte 48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63
idx0:    .byte 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
idx_oor: .byte 16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
idx2tab: .byte 0,15,16,17,28,29,31,32,0,1,2,3,4,5,6,7
idx4_8b: .byte 0,8,16,24,32,31,7,15
idx1_8b: .byte 0,7,8,15,16,1,2,3
idx2_8b: .byte 0,7,8,15,16,31,3,4
idx4_16b: .byte 0,15,16,31,32,47,48,63,64,1,2,3,4,5,6,7
oldpat:  .byte 0xaa,0xaa,0xaa,0xaa,0xaa,0xaa,0xaa,0xaa
         .byte 0xaa,0xaa,0xaa,0xaa,0xaa,0xaa,0xaa,0xaa
// lane-load sources
lm16:    .byte 0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff
         .byte 0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07
lm32:    .word 0x11223344,0x55667788,0x99aabbcc,0xddeeff00
         .word 0x0f1e2d3c,0x4b5a6978,0x8796a5b4,0xc3d2e1f0
         .word 0x10203040,0x50607080,0x90a0b0c0,0xd0e0f000
.balign 16
m16:     .byte 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
m32:     .byte 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
         .byte 16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
m64:     .byte 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
         .byte 16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
         .byte 32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47
         .byte 48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63
r16:     .byte 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
rneg:    .byte 0x80,0x01,0x02,0x03,0x04,0x05,0x06,0x07
         .byte 0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f
r32:     .word 5,3,9,7
hexdigits: .asciz "0123456789abcdef"

.bss
.balign 16
buf:    .skip 16
hexbuf: .skip 40
out64:  .skip 64
