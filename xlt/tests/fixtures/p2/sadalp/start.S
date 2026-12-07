// SPDX-License-Identifier: MIT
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

    // 1: sadalp/uadalp .8h <- .16b, zero accumulator.
    adr x0, b1
    ldr q1, [x0]
    movi v0.16b, #0
    sadalp v0.8h, v1.16b
    PRINT_V0
    movi v0.16b, #0
    uadalp v0.8h, v1.16b
    PRINT_V0

    // 2: .4h <- .8b (Q=0), signed and unsigned interpretation.
    adr x0, b2
    ldr d1, [x0]
    movi v0.16b, #0
    sadalp v0.4h, v1.8b
    PRINT_V0
    movi v0.16b, #0
    uadalp v0.4h, v1.8b
    PRINT_V0

    // 3: .4s <- .8h.
    adr x0, h3
    ldr q1, [x0]
    movi v0.16b, #0
    sadalp v0.4s, v1.8h
    PRINT_V0
    movi v0.16b, #0
    uadalp v0.4s, v1.8h
    PRINT_V0

    // 4: .2d <- .4s.
    adr x0, s4
    ldr q1, [x0]
    movi v0.16b, #0
    sadalp v0.2d, v1.4s
    PRINT_V0
    movi v0.16b, #0
    uadalp v0.2d, v1.4s
    PRINT_V0

    // 5: Q=0 narrower destinations.
    adr x0, h5
    ldr d1, [x0]
    movi v0.16b, #0
    sadalp v0.2s, v1.4h
    PRINT_V0
    adr x0, s6
    ldr d1, [x0]
    movi v0.16b, #0
    uadalp v0.1d, v1.2s
    PRINT_V0

    // 6: accumulate into a non-zero destination.
    adr x0, b7
    ldr q1, [x0]
    movi v0.16b, #0
    movi v0.8h, #100
    sadalp v0.8h, v1.16b
    PRINT_V0

    // 7: signed saturation at INT16_MAX / INT16_MIN.
    adr x0, sat7
    ldr q0, [x0]
    movi v1.16b, #0x7f
    sadalp v0.8h, v1.16b
    PRINT_V0
    adr x0, sat8
    ldr q0, [x0]
    movi v1.16b, #0x80
    sadalp v0.8h, v1.16b
    PRINT_V0

    // 8: unsigned saturation at UINT16_MAX.
    movi v1.16b, #0xff
    adr x0, sat9
    ldr q0, [x0]
    uadalp v0.8h, v1.16b
    PRINT_V0

    // 9: signed negative accumulate: -100 + (-5) + (-6).
    adr x0, b8
    ldr q1, [x0]
    adr x0, sat10
    ldr q0, [x0]
    sadalp v0.8h, v1.16b
    PRINT_V0

    // 10: 64-bit saturation.
    adr x0, s9
    ldr q1, [x0]
    adr x0, sat11
    ldr q0, [x0]
    uadalp v0.2d, v1.4s
    PRINT_V0
    adr x0, sat12
    ldr q0, [x0]
    sadalp v0.2d, v1.4s
    PRINT_V0
    adr x0, sat13
    ldr q0, [x0]
    sadalp v0.2d, v1.4s
    PRINT_V0

    // 11: destination == source overlap (.8h destination, .16b source in the same Vn).
    adr x0, b10
    ldr q1, [x0]
    sadalp v1.8h, v1.16b
    mov v0.16b, v1.16b
    PRINT_V0
    adr x0, b10
    ldr q1, [x0]
    uadalp v1.8h, v1.16b
    mov v0.16b, v1.16b
    PRINT_V0

    // 12: .4s <- .8h with a non-zero accumulator.
    adr x0, h11
    ldr q1, [x0]
    adr x0, s12
    ldr q0, [x0]
    sadalp v0.4s, v1.8h
    PRINT_V0

    // 13: large byte pairs near UINT8_MAX, unsigned halfword.
    adr x0, b12
    ldr q1, [x0]
    movi v0.16b, #0
    uadalp v0.8h, v1.16b
    PRINT_V0

    // 14: large half pairs near UINT16_MAX, unsigned word.
    adr x0, h13
    ldr q1, [x0]
    movi v0.16b, #0
    uadalp v0.4s, v1.8h
    PRINT_V0

    mov x0, #0x18
    mov x1, #0
    hlt #0xf000

.data
.balign 16
b1:  .byte 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16
b2:  .byte 0xf0,0xf1,0xf2,0xf3,0x10,0x11,0x12,0x13
h3:  .hword 0x1000,0x2000,0x0100,0x0200,0x0010,0x0020,0x0001,0x0002
s4:  .word 0x10000000,0x20000000,0x7fffffff,0x7fffffff
h5:  .hword 0x7000,0x7000,0x7000,0x7000
s6:  .word 0x10000000,0x20000000
b7:  .byte 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1
b8:  .byte 0xfb,0xfa,0,0,0,0,0,0,0,0,0,0,0,0,0,0
s9:  .word 0xffffffff,0xffffffff,0x7fffffff,0x7fffffff
b10: .byte 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
h11: .hword 1,2,3,4,5,6,7,8
b12: .byte 0xfe,0xfe,0xfd,0xfd,0xfc,0xfc,0xfb,0xfb,0xfa,0xfa,0xf9,0xf9,0xf8,0xf8,0xf7,0xf7
h13: .hword 0xfffe,0xfffe,0xfffd,0xfffd,0xfffc,0xfffc,0xfffb,0xfffb
s12: .word 0x100,0x100,0x100,0x100
sat7: .hword 0x7fff,0,0,0,0,0,0,0
sat8: .hword 0x8000,0,0,0,0,0,0,0
sat9: .hword 0xffff,0,0,0,0,0,0,0
sat10: .hword 0xff9c,0,0,0,0,0,0,0
sat11: .xword 0xffffffffffffffff,0
sat12: .xword 0x7fffffffffffffff,0
sat13: .xword 0x8000000000000000,0

.rodata
hexdigits: .asciz "0123456789abcdef"

.bss
.balign 16
buf:    .space 16
hexbuf: .space 64
