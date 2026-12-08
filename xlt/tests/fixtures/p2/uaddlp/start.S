// SPDX-License-Identifier: MIT
// UADDLP/SADDLP fixture: pairwise add long must match TCG byte-for-byte.
.text
.global _start

.macro PRINT_V0
    bl print_v0
.endm

// print_v0: write q0 to buf, hex-encode the 16 bytes (little-endian) and emit via
// semihosting SYS_WRITE0.  x0/x1 are preserved across the semihosting call.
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

_start:
    adrp x0, __stack_top
    add x0, x0, :lo12:__stack_top
    mov sp, x0
    mrs x0, cpacr_el1
    orr x0, x0, #(3 << 20)
    msr cpacr_el1, x0
    isb

    // 1: uaddlp .8h <- .16b, ascending bytes 1..16.
    adr x0, b1
    ldr q1, [x0]
    movi v0.16b, #0
    uaddlp v0.8h, v1.16b
    PRINT_V0

    // 2: saddlp .8h <- .16b with negative bytes.
    adr x0, b2
    ldr q1, [x0]
    movi v0.16b, #0
    saddlp v0.8h, v1.16b
    PRINT_V0

    // 3: uaddlp .4s <- .8h.
    adr x0, h3
    ldr q1, [x0]
    movi v0.16b, #0
    uaddlp v0.4s, v1.8h
    PRINT_V0

    // 4: saddlp .4s <- .8h (sign extension of the pair sums).
    adr x0, h3
    ldr q1, [x0]
    movi v0.16b, #0
    saddlp v0.4s, v1.8h
    PRINT_V0

    // 5: uaddlp .2d <- .4s; 0x7fffffff + 0x7fffffff must not saturate.
    adr x0, s4
    ldr q1, [x0]
    movi v0.16b, #0
    uaddlp v0.2d, v1.4s
    PRINT_V0

    // 6: saddlp .2d <- .4s (0xffffffff + 0xffffffff = -2).
    adr x0, s4
    ldr q1, [x0]
    movi v0.16b, #0
    saddlp v0.2d, v1.4s
    PRINT_V0

    // 7: Q=0 destinations: .4h <- .8b, .2s <- .4h, .1d <- .2s (upper half zero).
    adr x0, b2
    ldr d1, [x0]
    movi v0.16b, #0
    uaddlp v0.4h, v1.8b
    PRINT_V0
    adr x0, h5
    ldr d1, [x0]
    movi v0.16b, #0
    uaddlp v0.2s, v1.4h
    PRINT_V0
    adr x0, s6
    ldr d1, [x0]
    movi v0.16b, #0
    uaddlp v0.1d, v1.2s
    PRINT_V0

    // 8: SADDLP Q=0 forms.
    adr x0, b2
    ldr d1, [x0]
    movi v0.16b, #0
    saddlp v0.4h, v1.8b
    PRINT_V0
    adr x0, h5
    ldr d1, [x0]
    movi v0.16b, #0
    saddlp v0.2s, v1.4h
    PRINT_V0
    adr x0, s6
    ldr d1, [x0]
    movi v0.16b, #0
    saddlp v0.1d, v1.2s
    PRINT_V0

    // 9: the destination is overwritten, not accumulated (0xdead lanes must vanish).
    adr x0, b1
    ldr q1, [x0]
    movi v0.16b, #0xad
    uaddlp v0.8h, v1.16b
    PRINT_V0
    adr x0, b1
    ldr q1, [x0]
    movi v0.16b, #0xad
    saddlp v0.8h, v1.16b
    PRINT_V0

    // 10: unsigned byte boundaries 0x7f/0x80/0xff.
    adr x0, sat7
    ldr q1, [x0]
    movi v0.16b, #0
    uaddlp v0.8h, v1.16b
    PRINT_V0
    adr x0, sat8
    ldr q1, [x0]
    movi v0.16b, #0
    uaddlp v0.8h, v1.16b
    PRINT_V0
    adr x0, sat9
    ldr q1, [x0]
    movi v0.16b, #0
    uaddlp v0.8h, v1.16b
    PRINT_V0

    // 11: signed byte boundaries 0x7f/0x80/0xff.
    adr x0, sat8
    ldr q1, [x0]
    movi v0.16b, #0
    saddlp v0.8h, v1.16b
    PRINT_V0
    adr x0, sat9
    ldr q1, [x0]
    movi v0.16b, #0
    saddlp v0.8h, v1.16b
    PRINT_V0

    // 12: halfword pairs near UINT16_MAX (0xffff + 0xffff = 0x1fffe).
    adr x0, h10
    ldr q1, [x0]
    movi v0.16b, #0
    uaddlp v0.4s, v1.8h
    PRINT_V0

    // 13: word pairs near UINT32_MAX (0xffffffff + 0xffffffff = 0x1fffffffe).
    adr x0, s11
    ldr q1, [x0]
    movi v0.16b, #0
    uaddlp v0.2d, v1.4s
    PRINT_V0

    // 14: source and destination alias the same register.
    adr x0, b1
    ldr q1, [x0]
    uaddlp v1.8h, v1.16b
    mov v0.16b, v1.16b
    PRINT_V0
    adr x0, b1
    ldr q1, [x0]
    saddlp v1.8h, v1.16b
    mov v0.16b, v1.16b
    PRINT_V0

    mov x0, #0x18
    mov x1, #0
    hlt #0xf000

.data
.balign 16
b1:   .byte 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16
b2:   .byte 0xf0,0xf1,0xf2,0xf3,0x10,0x11,0x12,0x13,0xf8,0xf9,0xfa,0xfb,0x04,0x05,0x06,0x07
h3:   .hword 0x1000,0x2000,0x0100,0x0200,0xfff0,0xfffe,0x0001,0x7fff
s4:   .word 0x10000000,0x20000000,0x7fffffff,0xffffffff
h5:   .hword 0x7000,0x7000,0x8000,0xffff
s6:   .word 0x7fffffff,0x80000000
sat7: .byte 0x7f,0x7f,0x7f,0x7f,0x7f,0x7f,0x7f,0x7f,0x7f,0x7f,0x7f,0x7f,0x7f,0x7f,0x7f,0x7f
sat8: .byte 0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80
sat9: .byte 0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff
h10:  .hword 0xffff,0xffff,0xffff,0x0001,0x8000,0x8000,0x7fff,0x0001
s11:  .word 0xffffffff,0xffffffff,0x00000001,0xfffffffe

.bss
.balign 16
buf:    .space 16
hexbuf: .space 33

.section .rodata
hexdigits: .ascii "0123456789abcdef"
