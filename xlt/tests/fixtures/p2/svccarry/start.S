// SPDX-License-Identifier: MIT
// P0 fixture: SPSR_EL1 NZCV must survive MSR SPSR_EL1 + ERET (syscall carry).
// EL0 calls SVC twice; the EL1 handler plants PSTATE.C=1 on the first return
// and C=0 on the second; EL0 branches on the carry with b.hs/b.lo.
    .section .text.start, "ax"
    .global _start
_start:
    msr     daifset, #0xf
    mrs     x0, mpidr_el1
    and     x0, x0, #0xff
    cbnz    x0, 1f
    ldr     x0, =__stack_top
    mov     sp, x0
    msr     sp_el0, x0
    ldr     x1, =vector_table
    msr     vbar_el1, x1
    ldr     x0, =__bss_start
    ldr     x1, =__bss_end
2:
    cmp     x0, x1
    b.hs    3f
    str     xzr, [x0], #8
    b       2b
3:
    bl      main
    ldr     x0, =0x84000008
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    hvc     #0
1:
    wfe
    b       1b

    .section .text.vectors, "ax"
    .balign 2048
    .global vector_table
vector_table:
    b       unhandled_exception      /* 0x000 current EL with SP_EL0, sync */
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       unhandled_exception      /* 0x200 current EL with SP_ELx, sync */
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       sync_lower_el            /* 0x400 lower EL using AArch64, sync */
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       unhandled_exception
    .balign 0x80
    b       unhandled_exception

sync_lower_el:
    sub     sp, sp, #272
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30, [sp, #240]
    mrs     x1, elr_el1
    mov     x2, x0                  /* guest x0 survives into the handler */
    mrs     x0, esr_el1
    bl      svc_handler_c
    ldp     x0, x1, [sp, #0]
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x8, x9, [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    add     sp, sp, #272
    eret

unhandled_exception:
    wfe
    b       unhandled_exception

    .section .usertext, "ax"
    .balign 4096
    .global user_entry
user_entry:
    svc     #0                      /* case 1: handler plants C=1 */
    b.lo    case1_fail              /* carry must be set on return */
    orr     x2, xzr, #1
    svc     #0                      /* case 2: handler plants C=0 */
    b.hs    case2_fail              /* carry must be clear on return */
    orr     x2, x2, #2
    mov     x0, x2
    svc     #1                      /* report and power off from EL1 */
    b       .
case1_fail:
    mov     x0, #0x10
    svc     #1
    b       .
case2_fail:
    mov     x0, #0x20
    svc     #1
    b       .
