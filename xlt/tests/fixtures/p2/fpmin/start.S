// SPDX-License-Identifier: MIT
// fpmin: FMINNM/FMAXNM (scalar S/D and vector 4S/2D), NaN propagation
// (qNaN vs numeric, sNaN quieting, both NaNs), +/-0 ordering, infinities and
// FPCR.DN.  Expected results are in README.md; each line prints v0 as 32 hex
// digits (little endian 16 bytes).
.text
.global _start

.macro PRINT_V0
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

    // 1: fminnm s, qNaN + 1.0 -> 1.0 (numeric operand wins).
    ADDR x0, f_qnan
    ldr w1, [x0]
    ADDR x0, f_one
    ldr w2, [x0]
    fmov s1, w1
    fmov s2, w2
    fminnm s0, s1, s2
    PRINT_V0

    // 2: fminnm s, 1.0 + qNaN -> 1.0.
    fmov s1, w2
    fmov s2, w1
    fminnm s0, s1, s2
    PRINT_V0

    // 3: fminnm s, sNaN + 1.0 -> quieted sNaN.
    ADDR x0, f_snan
    ldr w3, [x0]
    fmov s1, w3
    fmov s2, w2
    fminnm s0, s1, s2
    PRINT_V0

    // 4: fminnm s, qNaN + qNaN -> qNaN.
    fmov s1, w1
    fmov s2, w1
    fminnm s0, s1, s2
    PRINT_V0

    // 5: fmaxnm d, qNaN + 2.0 -> 2.0.
    ADDR x0, d_qnan
    ldr x4, [x0]
    ADDR x0, d_two
    ldr x5, [x0]
    fmov d1, x4
    fmov d2, x5
    fmaxnm d0, d1, d2
    PRINT_V0

    // 6: fmaxnm d, +0 + -0 -> +0.
    ADDR x0, d0s
    ldr x6, [x0]
    ldr x7, [x0, #8]
    fmov d1, x6
    fmov d2, x7
    fmaxnm d0, d1, d2
    PRINT_V0

    // 7: fminnm d, +0 + -0 -> -0.
    fmov d1, x6
    fmov d2, x7
    fminnm d0, d1, d2
    PRINT_V0

    // 8: fminnm d, +inf + -inf -> -inf.
    ADDR x0, d_inf
    ldr x8, [x0]
    ldr x9, [x0, #8]
    fmov d1, x8
    fmov d2, x9
    fminnm d0, d1, d2
    PRINT_V0

    // 9: fmin s (non-NM), qNaN + 1.0 -> qNaN.
    fmov s1, w1
    fmov s2, w2
    fmin s0, s1, s2
    PRINT_V0

    // 10: fmax s (non-NM), sNaN + 1.0 -> quieted sNaN.
    fmov s1, w3
    fmov s2, w2
    fmax s0, s1, s2
    PRINT_V0

    // 11: fminnm v0.4s on {1,qNaN,2,sNaN} and {3,4,qNaN,5}.
    ADDR x0, v1s
    ldr q1, [x0]
    ADDR x0, v2s
    ldr q2, [x0]
    fminnm v0.4s, v1.4s, v2.4s
    PRINT_V0

    // 12: fmaxnm v0.4s on {+0,-0,+0,-0} and {-0,+0,+0,-0}.
    ADDR x0, z1s
    ldr q1, [x0]
    ADDR x0, z2s
    ldr q2, [x0]
    fmaxnm v0.4s, v1.4s, v2.4s
    PRINT_V0

    // 13: fmin v0.2d (non-NM) on {qNaN,1.0} and {2.0,sNaN}.
    ADDR x0, v1d
    ldr q1, [x0]
    ADDR x0, v2d
    ldr q2, [x0]
    fmin v0.2d, v1.2d, v2.2d
    PRINT_V0

    // 14: fmaxnm v0.2d on {+0,-0} and {-0,+0}.
    ADDR x0, z1d
    ldr q1, [x0]
    ADDR x0, z2d
    ldr q2, [x0]
    fmaxnm v0.2d, v1.2d, v2.2d
    PRINT_V0

    // 15: FPCR.DN=1 turns a NaN result (two quiet NaNs) into the default NaN.
    mov x0, #0x2000000
    msr fpcr, x0
    ADDR x0, f_qnan2
    ldr w9, [x0]
    fmov s1, w1
    fmov s2, w9
    fminnm s0, s1, s2
    PRINT_V0
    mov x0, xzr
    msr fpcr, x0

    mov x0, #0x18
    mov x1, #0
    hlt #0xf000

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
    add x22, x22, #1
    mov w24, #0
    strb w24, [x21, x22]
    mov x0, #0x04
    ADDR x1, hexbuf
    hlt #0xf000
    mov x0, x27
    mov x1, x28
    ret

.data
.balign 16
// vectors, element order lane0..lane3
v1s: .word 0x3f800000, 0x7fc00000, 0x40000000, 0x7f800001
v2s: .word 0x40400000, 0x40800000, 0x7fc00000, 0x40a00000
z1s: .word 0x00000000, 0x80000000, 0x00000000, 0x80000000
z2s: .word 0x80000000, 0x00000000, 0x00000000, 0x80000000
.balign 16
v1d: .quad 0x7ff8000000000000, 0x3ff0000000000000
v2d: .quad 0x4000000000000000, 0x7ff0000000000001
z1d: .quad 0x0000000000000000, 0x8000000000000000
z2d: .quad 0x8000000000000000, 0x0000000000000000
.balign 8
// scalars
f_one:   .word 0x3f800000
f_qnan:  .word 0x7fc00000
f_snan:  .word 0x7f800001
f_qnan2: .word 0x7fc00002
d_qnan:  .quad 0x7ff8000000000000
d_two:   .quad 0x4000000000000000
d0s:     .quad 0x0000000000000000, 0x8000000000000000
d_inf:   .quad 0x7ff0000000000000, 0xfff0000000000000
hexdigits: .asciz "0123456789abcdef"

.bss
.balign 16
buf:    .space 16
hexbuf: .space 40
