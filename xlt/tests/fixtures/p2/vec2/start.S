// SPDX-License-Identifier: MIT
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
    adrp x0, buf
    add x0, x0, :lo12:buf

    // Logical register forms.
    movi v0.16b, #0x12
    movi v1.16b, #0x0f
    movi v2.16b, #0x33
    orr v3.16b, v1.16b, v2.16b
    and v4.16b, v3.16b, v0.16b
    eor v5.16b, v4.16b, v1.16b
    bic v6.16b, v5.16b, v2.16b
    orn v7.16b, v6.16b, v1.16b
    mov v0.16b, v7.16b
    PRINT_V0

    // ORR (vector, immediate): v20.4s |= 0x80 in every 32-bit lane.
    movi v0.16b, #0x00
    movi v1.4s, #0x12, lsl #8
    .inst 0x4f041414              // orr v20.4s, #0x80
    orr v2.16b, v1.16b, v20.16b
    mov v0.16b, v2.16b
    PRINT_V0

    // MOVI/MVNI 2D and 4S forms.
    movi v3.2d, #0xff00ff00ff00ff00
    mvni v4.4s, #0x0f
    orr v5.16b, v3.16b, v4.16b
    mov v0.16b, v5.16b
    PRINT_V0

    // Integer add/sub/neg/abs.
    movi v1.16b, #0x7f
    movi v2.16b, #0x01
    add v3.16b, v1.16b, v2.16b
    sub v4.8h, v3.8h, v2.8h
    neg v5.16b, v4.16b
    abs v6.4s, v5.4s
    orr v7.16b, v3.16b, v6.16b
    mov v0.16b, v7.16b
    PRINT_V0

    // Compare/zero and register forms.
    movi v1.16b, #0x00
    movi v2.16b, #0x01
    cmeq v3.16b, v1.16b, #0
    cmeq v4.16b, v1.16b, v2.16b
    cmge v5.8h, v1.8h, #0
    cmgt v6.4s, v2.4s, v1.4s
    cmhi v7.16b, v2.16b, v1.16b
    cmhs v8.8h, v2.8h, v1.8h
    cmtst v9.16b, v1.16b, v2.16b
    orr v10.16b, v3.16b, v4.16b
    orr v11.16b, v5.16b, v6.16b
    orr v12.16b, v7.16b, v8.16b
    orr v13.16b, v9.16b, v10.16b
    orr v0.16b, v11.16b, v12.16b
    orr v0.16b, v0.16b, v13.16b
    PRINT_V0

    // Bit select family.
    movi v1.16b, #0xf0
    movi v2.16b, #0xaa
    movi v3.16b, #0x55
    mov v4.16b, v1.16b
    bsl v4.16b, v2.16b, v3.16b
    mov v5.16b, v1.16b
    bit v5.16b, v2.16b, v3.16b
    mov v6.16b, v1.16b
    bif v6.16b, v2.16b, v3.16b
    orr v7.16b, v4.16b, v5.16b
    orr v8.16b, v6.16b, v7.16b
    mov v0.16b, v8.16b
    PRINT_V0

    // EXT 16B and 8B.
    movi v1.16b, #0x11
    movi v2.16b, #0x22
    ext v3.16b, v1.16b, v2.16b, #8
    mov v0.16b, v3.16b
    PRINT_V0

    // Reuse INS/UMOV/SMOV/DUP forms.
    mov w0, #0x7e
    movi v1.16b, #0x01
    ins v1.b[15], w0
    umov w1, v1.b[15]
    smov x2, v1.b[15]
    dup v2.16b, w1
    mov v0.16b, v2.16b
    PRINT_V0

    mov x0, #0x18
    mov x1, #0
    hlt #0xf000

// Print v0 as 32 hex digits plus newline via semihosting SYS_WRITE0.
print_v0:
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
    ret

.data
.align 4
hexdigits: .asciz "0123456789abcdef"
.bss
.align 4
buf: .skip 16
hexbuf: .skip 40
