// SPDX-License-Identifier: MIT
    .section .text
    .global _start
_start:
    mov x1, #1
    adr x2, secondary
    mov x3, #0x9000
    ldr x0, =0xC4000003
    hvc #0
    // x0 = CPU_ON result (0 success)
    ldr x1, =0x40090000
    str x0, [x1, #8]
1:
    ldr x1, =0x40090000
    ldr w2, [x1]
    cbz w2, 1b
    mov x0, #0x18
    mov x1, #0
    hlt #0xf000
2:  b 2b

secondary:
    ldr x1, =0x40090000
    mov w2, #1
    str w2, [x1]
    ldr x0, =0x84000002
    hvc #0
3:  b 3b

    .balign 8
    .word 0
