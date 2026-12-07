// SPDX-License-Identifier: MIT
// fpscalar2: t217 F1 (fmov vD.d[1], xN lane insert) and F2 (scalar FP D/S
// arithmetic, including the GNU `add/sub d0,d0,d2` aliases of the vector-form
// FADD/FSUB encoding).  Each line prints v0 as 32 hex digits.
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

    // 1: fmov v0.d[1], x0 must preserve the low half of q0.
    ADDR x3, pat_low
    ldr x2, [x3]
    ADDR x4, pat_high
    ldr x0, [x4]
    fmov d0, x2
    fmov v0.d[1], x0
    PRINT_V0

    // 2: fmov v0.d[1], x0 again with a different high pattern.
    ADDR x4, pat_high2
    ldr x0, [x4]
    fmov v0.d[1], x0
    PRINT_V0

    // 3: fmov d0, xN is the full scalar write; the upper half must be zero.
    fmov d0, x2
    PRINT_V0

    // 4: add d0,d0,d2 is the scalar D alias of FADD: 1.5 + 2.25 = 3.75.
    ADDR x3, d_15
    ldr d0, [x3]
    ADDR x3, d_225
    ldr d2, [x3]
    add d0, d0, d2
    PRINT_V0

    // 5: sub d0,d0,d2 = 1.5 - 2.25 = -0.75.
    ADDR x3, d_15
    ldr d0, [x3]
    ADDR x3, d_225
    ldr d2, [x3]
    sub d0, d0, d2
    PRINT_V0

    // 6: fmul d0,d0,d2 = 3.375.
    ADDR x3, d_15
    ldr d0, [x3]
    ADDR x3, d_225
    ldr d2, [x3]
    fmul d0, d0, d2
    PRINT_V0

    // 7: fdiv d0,d0,d2 = 1.5 / 2.25.
    ADDR x3, d_15
    ldr d0, [x3]
    ADDR x3, d_225
    ldr d2, [x3]
    fdiv d0, d0, d2
    PRINT_V0

    // 8: fmax d0,d0,d2 = 2.25.
    ADDR x3, d_15
    ldr d0, [x3]
    ADDR x3, d_225
    ldr d2, [x3]
    fmax d0, d0, d2
    PRINT_V0

    // 9: fmin d0,d0,d2 = 1.5.
    ADDR x3, d_15
    ldr d0, [x3]
    ADDR x3, d_225
    ldr d2, [x3]
    fmin d0, d0, d2
    PRINT_V0

    // 10: fadd s0,s1,s2 (ordinary scalar S encoding) = 3.75f, upper zero.
    ADDR x3, s_15
    ldr s1, [x3]
    ADDR x3, s_225
    ldr s2, [x3]
    fadd s0, s1, s2
    PRINT_V0

    // 11: existing scalar compare path still works: fcmp d0,d2 with 1.5<2.25
    // sets MI; materialise it in the vector register as 1 or 0.
    ADDR x3, d_15
    ldr d0, [x3]
    ADDR x3, d_225
    ldr d2, [x3]
    fcmp d0, d2
    cset w5, mi
    fmov d0, x5
    PRINT_V0

    // 12: ADV SIMD scalar ADD zeroes the upper half even when q0's high half
    // was nonzero.
    ADDR x3, pat_high
    ldr x0, [x3]
    fmov v0.d[1], x0
    ADDR x3, d_15
    ldr d0, [x3]
    fmov v0.d[1], x0
    ADDR x3, d_225
    ldr d2, [x3]
    add d0, d0, d2
    PRINT_V0

    // 13: fmov xN, vD.d[1] reads the top lane (t233); pair with the lane-1
    // write above and print the extracted 64-bit value.
    ADDR x3, pat_high
    ldr x0, [x3]
    fmov v0.d[1], x0
    fmov x5, v0.d[1]
    fmov d0, x5
    PRINT_V0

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
.balign 8
pat_low:  .quad 0x123456789abcdef0
pat_high: .quad 0x0f0e0d0c0b0a0908
pat_high2: .quad 0x1122334455667788
d_15:  .quad 0x3ff8000000000000
d_225: .quad 0x4002000000000000
s_15:  .word 0x3fc00000
s_225: .word 0x40100000
hexdigits: .asciz "0123456789abcdef"
.balign 16
.bss
buf: .skip 16
hexbuf: .skip 40
