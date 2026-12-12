// SPDX-License-Identifier: MIT
.section .text
.global _start
_start:
    ldr x0, =0x09000000
    mov w1, #0x301
    str w1, [x0, #0x30]
    mov w1, #1
    str w1, [x0, #0x2c]
    mov w1, #0
    str w1, [x0, #0x28]
    str w1, [x0, #0x24]
    str w1, [x0, #0x20]
    str w1, [x0, #0x18]
    str w1, [x0, #0x14]
    str w1, [x0, #0x10]
    str w1, [x0, #0x0c]
    mov w1, #0x301
    str w1, [x0, #0x08]
    str wzr, [x0]

    ldr x0, =__stack_top
    mov sp, x0
    ldr x0, =vector
    msr vbar_el1, x0
    isb
    ldr x0, =msg_start
    bl puts
    svc #0x42
    ldr x0, =msg_ok
    bl puts
    ldr x0, =0x84000008
    hvc #0
1:  b 1b

puts:
    ldr x1, =0x09000000
2:  ldrb w2, [x0], #1
    cbz w2, 3f
    str w2, [x1]
    b 2b
3:  ret

.balign 0x800
vector:
    .rept 0x40
    b sync_handler
    .endr
    .rept 0x40
    b sync_handler
    .endr
sync_handler:
    mrs x0, esr_el1
    mrs x1, elr_el1
    mrs x2, spsr_el1
    b print_handler

print_handler:
    eret


.section .rodata
msg_start: .asciz "pre-mmu-start\n"
msg_ok:    .asciz "pre-mmu-ok\n"
msg_svc:   .asciz "svc esr="
msg_elr:   .asciz " elr="
msg_spsr:  .asciz " spsr="
msg_nl:    .asciz "\n"
