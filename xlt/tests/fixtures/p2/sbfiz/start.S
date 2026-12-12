// SPDX-License-Identifier: MIT
// Minimal reproducer: sbfiz x19, x19, #3, #0x20 must produce 0x10 from 2.
    .section .text.start, "ax"
    .global _start
_start:
    mov  w0, #2
    sbfiz x19, x0, #3, #0x20
    subs x0, x19, #0x10
    b.eq good
    adr  x1, bad
    b    print
good:
    adr  x1, msg_ok
print:
    mov  x0, #4                 // SYS_WRITE0
    hlt  #0xf000
    mov  x0, #0x18              // SYS_EXIT
    mov  x1, #0
    hlt  #0xf000
1:  b 1b

    .section .rodata
msg_ok:  .asciz "sbfiz-ok\n"
bad:     .asciz "sbfiz-bad\n"
