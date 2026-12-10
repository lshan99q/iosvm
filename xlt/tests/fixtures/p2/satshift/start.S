// SPDX-License-Identifier: MIT
// NEON saturating shift-immediate / register shifts: uqshl, sqshl, sqshlu, uqrshl, sqrshl.
.text
.global _start

.macro PRINT_V0
    bl print_v0
.endm

// print_v0: write q0 to buf, hex-encode the 16 bytes and emit via semihosting.
print_v0:
    stp x27, x28, [sp, #-16]!
    mov x27, x0
    mov x28, x1
    adr x1, buf
    st1 {v0.16b}, [x1]
    adr x2, hexbuf
    adr x3, buf
    mov x4, #16
    mov x5, #0
1:  ldrb w6, [x3, x5]
    lsr w7, w6, #4
    and w6, w6, #0xf
    adr x9, hexdigits
    ldrb w7, [x9, w7, uxtw]
    add x10, x2, x5, lsl #1
    strb w7, [x10]
    ldrb w6, [x9, w6, uxtw]
    strb w6, [x10, #1]
    add x5, x5, #1
    cmp x5, x4
    b.lo 1b
    mov w6, #'\n'
    strb w6, [x2, #32]
    mov x0, #4
    adr x1, hexbuf
    mov x2, #33
    hlt #0xf000
    mov x0, x27
    mov x1, x28
    ldp x27, x28, [sp], #16
    ret

.macro LOADQ src, dst=0
    adr x0, \src
    ldr q\dst, [x0]
.endm

_start:
    adrp x0, __stack_top
    add x0, x0, :lo12:__stack_top
    mov sp, x0
    mrs x0, cpacr_el1
    orr x0, x0, #(3 << 20)
    msr cpacr_el1, x0
    isb

    // 1: uqshl .4s #6 (unsigned saturation: 0x7fffffff and 0x80000000 and 0xffff saturate)
    LOADQ a4
    uqshl v0.4s, v0.4s, #6
    PRINT_V0

    // 2: uqshl .4s #0 (no-op)
    LOADQ a4
    uqshl v0.4s, v0.4s, #0
    PRINT_V0

    // 3: uqshl .4s #31 (max shift)
    LOADQ a4
    uqshl v0.4s, v0.4s, #31
    PRINT_V0

    // 4: uqshl .8h #7
    LOADQ h8
    uqshl v0.8h, v0.8h, #7
    PRINT_V0

    // 5: uqshl .16b #1
    LOADQ h8
    uqshl v0.16b, v0.16b, #1
    PRINT_V0

    // 6: sqshl .4s #1 (signed saturation incl. negative values)
    LOADQ c4
    sqshl v0.4s, v0.4s, #1
    PRINT_V0

    // 7: sqshl .4s #7
    LOADQ c4
    sqshl v0.4s, v0.4s, #7
    PRINT_V0

    // 8: sqshl .4s #31
    LOADQ c4
    sqshl v0.4s, v0.4s, #31
    PRINT_V0

    // 9: sqshl .8h #7
    LOADQ h8
    sqshl v0.8h, v0.8h, #7
    PRINT_V0

    // 10: sqshl .16b #1
    LOADQ h8
    sqshl v0.16b, v0.16b, #1
    PRINT_V0

    // 11: sqshlu .4s #7 (signed input, unsigned output)
    LOADQ c4
    sqshlu v0.4s, v0.4s, #7
    PRINT_V0

    // 12: sqshlu .8h #1
    LOADQ h8
    sqshlu v0.8h, v0.8h, #1
    PRINT_V0

    // 13: sqshlu .16b #7
    LOADQ h8
    sqshlu v0.16b, v0.16b, #7
    PRINT_V0

    // 14: uqshl .4s by register (shifts: 1, 7, 31, -1)
    LOADQ a4
    LOADQ b4, 1
    uqshl v0.4s, v0.4s, v1.4s
    PRINT_V0

    // 15: sqshl .4s by register
    LOADQ c4
    LOADQ b4, 1
    sqshl v0.4s, v0.4s, v1.4s
    PRINT_V0

    // 16: uqrshl .4s by register (rounding; shifts 2, 1, -1, -2)
    LOADQ a4
    LOADQ r4, 1
    uqrshl v0.4s, v0.4s, v1.4s
    PRINT_V0

    // 17: sqrshl .4s by register
    LOADQ c4
    LOADQ r4, 1
    sqrshl v0.4s, v0.4s, v1.4s
    PRINT_V0

    // done: semihosting exit (x1=0, same convention as the semihost fixture)
    mov x0, #0x18
    mov x1, #0
    hlt #0xf000
1:  b 1b

.balign 16
a4: .word 0x7fffffff, 0x80000000, 0x000000ff, 0x0000ffff
c4: .word 0x40000000, 0xffffffff, 0x80000000, 0x0000ffff
h8: .hword 0x8000, 0xffff, 0x00ff, 0x7fff, 0x0000, 0x0001, 0x0100, 0x0002
b4: .word 1, 7, 31, 0xffffffff
r4: .word 2, 1, 0xffffffff, 0xfffffffe

.balign 16
hexdigits: .ascii "0123456789abcdef"
.balign 16
buf: .space 16
hexbuf: .space 33
