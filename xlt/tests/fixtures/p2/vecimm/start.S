// SPDX-License-Identifier: MIT
// vecimm: AdvSIMD modified immediate class (t179): MOVI/MVNI across all
// immediate encodings (8/16/32-bit shifted, MSL, 64-bit expanded, D/Q),
// ORR/BIC (vector, immediate) and FMOV (vector, immediate) for H/S/D.
.text
.global _start

.macro PRINT_V0
    bl print_v0
.endm

_start:
    mrs x0, cpacr_el1
    orr x0, x0, #(3 << 20)
    msr cpacr_el1, x0
    isb

    // MOVI: 8-bit lanes (cmode 1110, op=0)
    movi v0.16b, #0x00
    PRINT_V0
    movi v0.16b, #0x12
    PRINT_V0
    movi v0.16b, #0xff
    PRINT_V0
    movi v0.8b, #0xa5
    PRINT_V0

    // MOVI: 16-bit lanes (cmode 1000/1010)
    movi v0.8h, #0x12
    PRINT_V0
    movi v0.8h, #0x12, lsl #8
    PRINT_V0
    movi v0.4h, #0x34
    PRINT_V0
    movi v0.4h, #0x34, lsl #8
    PRINT_V0

    // MOVI: 32-bit lanes (cmode 0000/0010/0100/0110)
    movi v0.4s, #0x12
    PRINT_V0
    movi v0.4s, #0x12, lsl #8
    PRINT_V0
    movi v0.4s, #0x12, lsl #16
    PRINT_V0
    movi v0.4s, #0x12, lsl #24
    PRINT_V0
    movi v0.2s, #0x12, lsl #8
    PRINT_V0

    // MOVI: MSL forms (cmode 1100/1101)
    movi v0.4s, #0x12, msl #8
    PRINT_V0
    movi v0.4s, #0x12, msl #16
    PRINT_V0
    movi v0.2s, #0x12, msl #8
    PRINT_V0

    // MOVI: 64-bit byte-replicated (cmode 1110, op=0) and expanded (op=1)
    movi v0.2d, #0xff
    PRINT_V0
    movi d0, #0x000000ffffffff
    PRINT_V0
    movi v0.2d, #0x00ffffffffffff
    PRINT_V0
    movi d0, #0x00000000000000ff
    PRINT_V0
    movi v0.2d, #0xffffffffffffffff
    PRINT_V0

    // MVNI: 32-bit lanes with LSL and MSL.
    mvni v0.4s, #0x12
    PRINT_V0
    mvni v0.2s, #0x12, lsl #8
    PRINT_V0
    mvni v0.4s, #0x12, msl #8
    PRINT_V0
    mvni v0.4s, #0x12, msl #16
    PRINT_V0

    // ORR (vector, immediate): 32-bit and 16-bit lanes, all LSL amounts.
    movi v0.16b, #0x0f
    orr v0.4s, #0xff
    PRINT_V0
    movi v0.16b, #0x0f
    orr v0.4s, #0xff, lsl #8
    PRINT_V0
    movi v0.16b, #0x0f
    orr v0.4s, #0xff, lsl #16
    PRINT_V0
    movi v0.16b, #0x0f
    orr v0.4s, #0xff, lsl #24
    PRINT_V0
    movi v0.16b, #0x0f
    orr v0.2s, #0x0f, lsl #8
    PRINT_V0
    movi v0.8h, #0x0f
    orr v0.8h, #0xf0
    PRINT_V0
    movi v0.8h, #0x0f
    orr v0.8h, #0xf0, lsl #8
    PRINT_V0

    // BIC (vector, immediate).
    movi v0.4s, #0xff
    bic v0.4s, #0x0f
    PRINT_V0
    movi v0.4s, #0xff
    bic v0.4s, #0xff, lsl #8
    PRINT_V0
    movi v0.4s, #0xff
    bic v0.4s, #0xff, lsl #24
    PRINT_V0
    movi v0.8h, #0xff
    bic v0.8h, #0xf0, lsl #8
    PRINT_V0
    movi v0.2s, #0xff
    bic v0.2s, #0x0f
    PRINT_V0

    // FMOV (vector, immediate): single, double and half precision.
    fmov v0.4s, #1.0
    PRINT_V0
    fmov v0.4s, #-2.5
    PRINT_V0
    fmov v0.2s, #0.5
    PRINT_V0
    fmov v0.2s, #-0.5
    PRINT_V0
    fmov v0.2d, #1.0
    PRINT_V0
    fmov v0.2d, #-2.5
    PRINT_V0
    fmov v0.8h, #1.0
    PRINT_V0
    fmov v0.8h, #-1.5
    PRINT_V0
    fmov v0.4h, #0.25
    PRINT_V0
    fmov v0.4h, #-0.75
    PRINT_V0

    // Successive writes: overwrite patterns and the D/Q upper-half rules.
    movi v0.4s, #0x00
    fmov v0.4s, #2.0
    PRINT_V0
    movi v0.16b, #0xff
    movi v0.8b, #0x11
    PRINT_V0
    movi v0.2d, #0xff
    movi d0, #0x00000000000000ff
    PRINT_V0

    mov x0, #0x18
    mov x1, #0
    hlt #0xf000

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
hexdigits: .ascii "0123456789abcdef"
.bss
.balign 16
buf:    .space 16
hexbuf: .space 40
