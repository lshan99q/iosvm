// SPDX-License-Identifier: MIT
// Regression: SBFX must sign-extend the extracted field even when the field does
// not start at bit 0.  The JIT used to shift left by bits-lsb-width, which leaves
// the sign bit below bit 63 and turns the result into a zero-extension; the Darwin
// kernel hit this in zone_early_scramble_rr (sbfx x12, x9, #4, #32) and passed a
// truncated address to pmap_enter_options (vm_kern.c:1259).
    .section .text.start, "ax"
    .global _start
_start:
    // Case 1: sbfx x12, x9, #4, #32 with x9 = 0xFFD6F40F << 4 -> 0xFFFFFFFFFFD6F40F
    movz x9, #0xF40F
    movk x9, #0xFFD6, lsl #16
    lsl  x9, x9, #4
    sbfx x12, x9, #4, #32
    movz x13, #0xF40F
    movk x13, #0xFFD6, lsl #16      // expected low 32 bits
    eor  x14, x12, x13
    lsl  x14, x14, #32
    cbnz x14, bad1
    mvn  x15, x12
    lsr  x15, x15, #32              // nonzero if the high bits are not all ones
    cbnz x15, bad1
    adr  x1, lsb4_ok
    b    doit1
bad1:
    adr  x1, lsb4_bad
doit1:
    bl   print

    // Case 2: sbfx x16, x9, #0, #8 with x9 = 0xF0 -> 0xFFFFFFFFFFFFFFF0
    movz x9, #0xF0
    sbfx x16, x9, #0, #8
    adr  x1, lsb0_ok
    cmp  x16, #-16
    b.eq  doit2
    adr  x1, lsb0_bad
doit2:
    bl   print

    // Case 3: W-form sbfx w17, w9, #4, #28 -> 0x00000000FFD6F40F (zero-extended into X)
    movz x9, #0xF40F
    movk x9, #0xFFD6, lsl #16
    lsl  x9, x9, #4
    sbfx w17, w9, #4, #28
    movz x20, #0xF40F
    movk x20, #0xFFD6, lsl #16
    cmp  x17, x20
    b.ne bad3
    lsr  x21, x17, #32              // W-form writes zero-extended into X
    cbnz x21, bad3
    adr  x1, w_ok
    b    doit3
bad3:
    adr  x1, w_bad
doit3:
    bl   print

    mov  x0, #0x18
    mov  x1, #0
    hlt  #0xf000
1:  b 1b

print:                              // x1 = NUL-terminated string
    mov  x0, #4
    hlt  #0xf000
    ret

    .section .rodata
lsb4_ok:  .asciz "sbfx-lsb4-ok\n"
lsb4_bad: .asciz "sbfx-lsb4-bad\n"
lsb0_ok:  .asciz "sbfx-lsb0-ok\n"
lsb0_bad: .asciz "sbfx-lsb0-bad\n"
w_ok:     .asciz "sbfx-w-ok\n"
w_bad:    .asciz "sbfx-w-bad\n"
