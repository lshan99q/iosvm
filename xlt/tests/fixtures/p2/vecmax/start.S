// SPDX-License-Identifier: MIT
// Three-same and pairwise integer min/max fixture for xlt P2.4.
.set SYS_WRITE0, 0x04
.set SYS_EXIT, 0x18
.macro PRINT_V0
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
    adr x4, vec_a
    ldr q1, [x4]
    adr x4, vec_b
    ldr q2, [x4]
    adr x4, vec_c
    ldr q3, [x4]
    adr x4, vec_d
    ldr q4, [x4]

    // 16B signed/unsigned min/max on vec_a/vec_b.
    smax v0.16b, v1.16b, v2.16b
    PRINT_V0
    umax v0.16b, v1.16b, v2.16b
    PRINT_V0
    smin v0.16b, v1.16b, v2.16b
    PRINT_V0
    umin v0.16b, v1.16b, v2.16b
    PRINT_V0

    // Q=0 forms: upper half must be zero.
    smax v0.8b, v1.8b, v2.8b
    PRINT_V0
    umax v0.8b, v1.8b, v2.8b
    PRINT_V0
    smin v0.8b, v1.8b, v2.8b
    PRINT_V0
    umin v0.8b, v1.8b, v2.8b
    PRINT_V0

    // 8H signed/unsigned.
    smax v0.8h, v1.8h, v2.8h
    PRINT_V0
    umax v0.8h, v1.8h, v2.8h
    PRINT_V0
    smin v0.8h, v1.8h, v2.8h
    PRINT_V0
    umin v0.8h, v1.8h, v2.8h
    PRINT_V0

    // 4H Q=0.
    smax v0.4h, v1.4h, v2.4h
    PRINT_V0
    umax v0.4h, v1.4h, v2.4h
    PRINT_V0
    smin v0.4h, v1.4h, v2.4h
    PRINT_V0
    umin v0.4h, v1.4h, v2.4h
    PRINT_V0

    // 4S signed/unsigned.
    smax v0.4s, v1.4s, v2.4s
    PRINT_V0
    umax v0.4s, v1.4s, v2.4s
    PRINT_V0
    smin v0.4s, v1.4s, v2.4s
    PRINT_V0
    umin v0.4s, v1.4s, v2.4s
    PRINT_V0

    // 2S Q=0.
    smax v0.2s, v1.2s, v2.2s
    PRINT_V0
    umax v0.2s, v1.2s, v2.2s
    PRINT_V0
    smin v0.2s, v1.2s, v2.2s
    PRINT_V0
    umin v0.2s, v1.2s, v2.2s
    PRINT_V0

    // Pairwise: first half of result from v1 pairs, second half from v2 pairs.
    smaxp v0.16b, v1.16b, v2.16b
    PRINT_V0
    umaxp v0.16b, v1.16b, v2.16b
    PRINT_V0
    sminp v0.16b, v1.16b, v2.16b
    PRINT_V0
    uminp v0.16b, v1.16b, v2.16b
    PRINT_V0

    // Pairwise Q=0 .8b: only 4 results, upper half zero.
    smaxp v0.8b, v1.8b, v2.8b
    PRINT_V0
    uminp v0.8b, v3.8b, v4.8b
    PRINT_V0

    // Pairwise .8h / .4h.
    smaxp v0.8h, v1.8h, v2.8h
    PRINT_V0
    umaxp v0.4h, v1.4h, v2.4h
    PRINT_V0
    sminp v0.8h, v3.8h, v4.8h
    PRINT_V0
    uminp v0.4h, v3.4h, v4.4h
    PRINT_V0

    // Pairwise .4s / .2s.
    smaxp v0.4s, v1.4s, v2.4s
    PRINT_V0
    umaxp v0.2s, v1.2s, v2.2s
    PRINT_V0
    sminp v0.4s, v1.4s, v2.4s
    PRINT_V0
    uminp v0.2s, v1.2s, v2.2s
    PRINT_V0

    // Deterministic boundary vectors: signed 0x80 vs 0x7f and unsigned 0x80 > 0x7f.
    movi v1.16b, #0
    movi v2.16b, #0
    movi v1.8b, #0x80
    movi v2.16b, #0x7f
    smax v0.16b, v1.16b, v2.16b
    PRINT_V0
    umax v0.16b, v1.16b, v2.16b
    PRINT_V0
    smin v0.16b, v1.16b, v2.16b
    PRINT_V0
    umin v0.16b, v1.16b, v2.16b
    PRINT_V0

    mov x0, #SYS_EXIT
    mov x1, #0
    hlt #0xf000
1:  b 1b

// print_v0: store q0, print 16 little-endian bytes as 32 hex digits + newline.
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
    mov w22, #'\n'
    strb w22, [x20, #32]
    mov x0, #SYS_WRITE0
    mov x1, x20
    hlt #0xf000
    mov x0, x27
    mov x1, x28
    ret

.section .data
.align 4
vec_a:
    .byte 0x80,0x7f,0xff,0x00,0x05,0xfb,0x64,0x9c,0x01,0xff,0x7f,0x80,0x10,0xf0,0x00,0x00
.align 4
vec_b:
    .byte 0x7f,0x80,0x00,0xff,0xfb,0x05,0x9c,0x64,0xff,0x01,0x80,0x7f,0xf0,0x10,0x00,0x00
.align 4
vec_c:
    .hword 0x8000,0x7fff,0xffff,0x0001,0x00ff,0xff00,0x8001,0x7ffe
.align 4
vec_d:
    .hword 0x7fff,0x8000,0x0001,0xffff,0xff00,0x00ff,0x7ffe,0x8001
.align 4
hexdigits:
    .ascii "0123456789abcdef"
.section .bss
.align 4
buf:
    .space 16
hexbuf:
    .space 40
