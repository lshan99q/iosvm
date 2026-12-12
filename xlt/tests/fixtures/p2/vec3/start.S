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

    // 1: same-width multiply.
    movi v1.16b, #3
    movi v2.16b, #5
    mul v0.16b, v1.16b, v2.16b
    PRINT_V0

    // 2: widening signed/unsigned multiply.
    movi v1.8b, #0x7f
    movi v2.8b, #2
    smull v0.8h, v1.8b, v2.8b
    PRINT_V0
    movi v3.4h, #0xff
    movi v4.4h, #2
    umull v0.2d, v3.2s, v4.2s
    PRINT_V0

    // 3: widening accumulate/subtract.
    movi v0.8h, #1
    smlal v0.8h, v1.8b, v2.8b
    PRINT_V0
    movi v0.8h, #0x20
    smlsl v0.8h, v1.8b, v2.8b
    PRINT_V0

    // 4: widening add/sub (long and wide).
    movi v1.8b, #0x7f
    movi v2.8b, #1
    saddl v0.8h, v1.8b, v2.8b
    PRINT_V0
    movi v3.8h, #0xff
    saddw v0.8h, v3.8h, v1.8b
    PRINT_V0
    uaddw v0.8h, v3.8h, v2.8b
    PRINT_V0

    // 5: widening shifts.
    // *2 upper-half forms.
    movi v3.8h, #0xff
    movi v1.16b, #0x81
    uaddw2 v0.8h, v3.8h, v1.16b
    PRINT_V0
    ushll2 v0.8h, v1.16b, #1
    PRINT_V0
    movi v0.16b, #0x5a
    movi v1.8h, #0x12
    xtn2 v0.16b, v1.8h
    PRINT_V0

    movi v1.8b, #0x81
    sshll v0.8h, v1.8b, #2
    PRINT_V0
    ushll v0.4s, v1.4h, #3
    PRINT_V0

    // 6: narrowing.
    movi v1.8h, #0x12
    xtn v0.8b, v1.8h
    PRINT_V0
    movi v1.8h, #0x7f
    sqxtn v0.8b, v1.8h
    PRINT_V0
    movi v1.8h, #0x80
    sqxtun v0.8b, v1.8h
    PRINT_V0

    // 7: add-high-narrow and rounding.
    movi v1.8h, #0x12
    movi v2.8h, #0x01
    addhn v0.8b, v1.8h, v2.8h
    PRINT_V0
    raddhn v0.8b, v1.8h, v2.8h
    PRINT_V0

    // 8: immediate shifts.
    movi v1.16b, #0x81
    shl v0.8b, v1.8b, #1
    PRINT_V0
    ushr v0.8b, v1.8b, #1
    PRINT_V0
    sshr v0.8b, v1.8b, #1
    PRINT_V0
    movi v1.8h, #0x81
    shrn v0.8b, v1.8h, #4
    PRINT_V0
    rshrn v0.8b, v1.8h, #4
    PRINT_V0

    // 9: saturating add/sub.
    movi v1.16b, #0x7f
    movi v2.16b, #1
    sqadd v0.16b, v1.16b, v2.16b
    PRINT_V0
    uqsub v0.16b, v1.16b, v2.16b
    PRINT_V0

    // 10: scalar 32x32->64 long multiply (must not take the vector path).
    mov w19, #0x1234
    mov w27, #0x5678
    umull x24, w19, w27
    fmov d0, x24
    PRINT_V0
    mov w19, #-2
    mov w27, #3
    smull x24, w19, w27
    fmov d0, x24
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
