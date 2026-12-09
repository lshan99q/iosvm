// SPDX-License-Identifier: MIT
    .section .text
    .global _start
_start:
    ldr x1, =0x40090000
    mov w2, #0
    str w2, [x1]
    mov x0, #0
    bl work
    mov w20, #1
1:
    mov x1, x20
    adr x2, secondary
    mov x3, #0
    ldr x0, =0xC4000003
    hvc #0
    add w20, w20, #1
    cmp w20, #4
    b.lt 1b
2:
    ldr x1, =0x40090000
    ldr w2, [x1]
    cmp w2, #4000
    b.lt 2b
    mov x0, #0x18
    mov x1, #0
    hlt #0xf000
3:  b 3b

secondary:
    bl work
    ldr x0, =0x84000002
    hvc #0
4:  b 4b

work:
    ldr x1, =0x40090000
    mov w19, #1000
5:
    ldaxr w2, [x1]
    add w2, w2, #1
    stlxr w3, w2, [x1]
    cbnz w3, 5b
    subs w19, w19, #1
    b.ne 5b
    ret

    .balign 8
    .word 0
