// SPDX-License-Identifier: MIT
// vec5: SIMD&FP PC-relative literal loads (ldr q/d/s, <label>), unaligned
// literal targets (4-byte alignment only), a 16-byte literal that crosses a
// 4 KiB page boundary, a negative-offset literal pool and scalar literal
// loads for comparison.
.text
.global _start

.macro PRINT_V0
    bl print_v0
.endm

.macro PRINT_X reg
    fmov d0, \reg
    bl print_v0
.endm

// Pool before the entry point: exercises a negative imm19 offset.
    b 1f
    .balign 16
lit_back:
    .quad 0xdeadbeefcafef00d
    .quad 0x0123456789abcdef
1:

_start:
    mrs x0, cpacr_el1
    orr x0, x0, #(3 << 20)
    msr cpacr_el1, x0
    isb

    // 1: 16-byte-aligned q literal.
    ldr q0, lit_q0
    PRINT_V0

    // 2: q literal at a 4-mod-16 address (unaligned 16-byte access).
    ldr q0, lit_q1
    PRINT_V0

    // 3: d literal at a 4-mod-8 address.
    ldr d0, lit_d0
    PRINT_V0

    // 4: s literal.
    ldr s0, lit_s0
    PRINT_V0

    // 5: 16-byte q literal crossing a 4 KiB page boundary.
    ldr q0, lit_page
    PRINT_V0

    // 6: negative-offset literal pool.
    ldr q0, lit_back
    PRINT_V0

    // 7: scalar literal loads (64-bit and 32-bit) still work.
    ldr x6, lit_x
    PRINT_X x6
    ldr w7, lit_w
    PRINT_X x7

    // 8: literal load into a high register.
    ldr q31, lit_q0
    mov v0.16b, v31.16b
    PRINT_V0

    // 9: second literal load overwrites the first.
    ldr q0, lit_q1
    ldr q0, lit_q0
    PRINT_V0

    // 10: literal value consumed by a vector op.
    ldr q3, lit_q0
    add v0.16b, v3.16b, v3.16b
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
.balign 16
lit_q0:
    .quad 0x1122334455667788
    .quad 0x99aabbccddeeff00

.balign 16
.space 4
lit_q1:
    .quad 0x0102030405060708
    .quad 0x1112131415161718

.balign 8
.space 4
lit_d0:
    .quad 0xdeadbeefcafef00d

.balign 8
.space 4
lit_s0:
    .word 0xa1b2c3d4

.balign 8
lit_x:
    .quad 0x0123456789abcdef

.balign 4
lit_w:
    .word 0x76543210

.balign 4096
.space 4092
lit_page:
    .quad 0xa0a1a2a3a4a5a6a7
    .quad 0xb0b1b2b3b4b5b6b7

hexdigits: .asciz "0123456789abcdef"

.bss
.balign 16
buf:    .skip 16
hexbuf: .skip 40
