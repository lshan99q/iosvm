// SPDX-License-Identifier: MIT
// EXTR semantics: result = concat(Rn:Rm) >> lsb.
// Both the JIT and the P2 interpreter must reproduce the TCG result.
.text
.global _start
_start:
    // W form, lsb 24: (0x00000001:0xc0000000) >> 24 == 0x1c0
    movz w23, #1
    movz w8, #0xc000, lsl #16
    extr w8, w23, w8, #24
    movz w9, #0x1c0
    cmp w8, w9
    b.ne bad_w24
    adr x1, ok_w24
    bl print
    b case_w8
bad_w24:
    adr x1, msg_bad_w24
    bl print

case_w8:
    // W form, lsb 8: (0x1234:0x0000abcd) >> 8 == 0x340000ab
    movz w23, #0x1234
    movz w8, #0xabcd
    extr w8, w23, w8, #8
    movz w9, #0x00ab
    movk w9, #0x3400, lsl #16
    cmp w8, w9
    b.ne bad_w8
    adr x1, ok_w8
    bl print
    b case_w0
bad_w8:
    adr x1, msg_bad_w8
    bl print

case_w0:
    // W form, lsb 0: result is Rm == 0x9abc
    movz w23, #0x5678
    movz w8, #0x9abc
    extr w8, w23, w8, #0
    movz w9, #0x9abc
    cmp w8, w9
    b.ne bad_w0
    adr x1, ok_w0
    bl print
    b case_x24
bad_w0:
    adr x1, msg_bad_w0
    bl print

case_x24:
    // X form, lsb 24: (1:0xc000000000000000) >> 24 == 0x000001c000000000
    movz x23, #1
    movz x8, #0xc000, lsl #48
    extr x8, x23, x8, #24
    movz x9, #0x1c0, lsl #32
    cmp x8, x9
    b.ne bad_x24
    adr x1, ok_x24
    bl print
    b case_xmix
bad_x24:
    adr x1, msg_bad_x24
    bl print

case_xmix:
    // X form, lsb 24 with full-width operands.
    movz x23, #0xcdef
    movk x23, #0x89ab, lsl #16
    movk x23, #0x4567, lsl #32
    movk x23, #0x0123, lsl #48
    movz x8, #0x3210
    movk x8, #0x7654, lsl #16
    movk x8, #0xba98, lsl #32
    movk x8, #0xfedc, lsl #48
    extr x8, x23, x8, #24
    movz x9, #0x9876
    movk x9, #0xdcba, lsl #16
    movk x9, #0xeffe, lsl #32
    movk x9, #0xabcd, lsl #48
    cmp x8, x9
    b.ne bad_xmix
    adr x1, ok_xmix
    bl print
    b done
bad_xmix:
    adr x1, msg_bad_xmix
    bl print

done:
    mov x0, #0x18
    mov x1, #0
    hlt #0xf000
1:  b 1b

print:
    mov x0, #4
    hlt #0xf000
    ret

.section .rodata
ok_w24:       .asciz "extr-w24-ok\n"
msg_bad_w24:  .asciz "extr-w24-bad\n"
ok_w8:        .asciz "extr-w8-ok\n"
msg_bad_w8:   .asciz "extr-w8-bad\n"
ok_w0:        .asciz "extr-w0-ok\n"
msg_bad_w0:   .asciz "extr-w0-bad\n"
ok_x24:       .asciz "extr-x24-ok\n"
msg_bad_x24:  .asciz "extr-x24-bad\n"
ok_xmix:      .asciz "extr-xmix-ok\n"
msg_bad_xmix: .asciz "extr-xmix-bad\n"
