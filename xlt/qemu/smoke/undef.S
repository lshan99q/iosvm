/* M1.24 accel smoke: PL2-only / unallocated system registers must take UNDEF (EC=0)
 * from EL1 and EL0 on vresearch101, exactly as TCG does; ELR_EL1 must be the
 * trapping instruction's PC.  Prints XLT-UNDEF-OK and powers off via PSCI. */
    .section .text
    .globl _start
_start:
    /* UART (0x20010000) */
    movz    x1, #0x0000
    movk    x1, #0x2001, lsl #16
    mov     w2, #0x70
    str     w2, [x1, #0x2c]
    mov     w2, #13
    str     w2, [x1, #0x24]
    mov     w2, #1
    str     w2, [x1, #0x28]
    mov     w2, #0x301
    str     w2, [x1, #0x30]

    adr     x0, vectors
    msr     vbar_el1, x0
    isb

    /* 1: MRS SCTLR_EL2 from EL1 -> UNDEF, ELR == pc */
    mov     x21, #1
    adr     x22, t1
    adr     x23, after1
t1: mrs     x0, sctlr_el2
    b       fail
after1:
    /* 2: MSR SCTLR_EL2 from EL1 -> UNDEF */
    mov     x21, #2
    mov     x0, #0
    adr     x23, after2
t2: msr     sctlr_el2, x0
    b       fail
after2:
    /* 3: unallocated EL2-space sysreg (opc1=4, no EL2 on this machine) -> UNDEF */
    mov     x21, #3
    adr     x23, after3
t3: .inst   0xd534f2e0              /* mrs x0, s3_4_c15_c2_7 */
    b       fail
after3:
    /* 4: control, SCTLR_EL1 from EL1 must NOT trap */
    mov     x21, #4
    adr     x23, after4
t4: mrs     x0, sctlr_el1
    cbz     x0, fail
after4:
    /* 5: HCR_EL2 from EL1 -> UNDEF */
    mov     x21, #5
    adr     x23, after5
t5: mrs     x0, hcr_el2
    b       fail
after5:
    /* 6: EL0 MRS SCTLR_EL1 -> UNDEF via EL0 vector (+0x400) */
    adr     x0, el0_stack_top
    msr     sp_el0, x0
    adr     x0, el0_entry
    msr     elr_el1, x0
    mov     x0, #0
    msr     spsr_el1, x0
    eret

after_el0:
    adr     x0, msg_ok
    bl      puts
    b       poweroff

fail:
    adr     x0, msg_bad
    bl      puts
    mov     x1, #0x20010000
    add     w2, w21, #0x30
    str     w2, [x1]
    mov     w2, #10
    str     w2, [x1]
    mov     x0, #0x10
    movk    x0, #0x8400, lsl #16       /* PSCI SYSTEM_RESET */
    hvc     #0
1:  wfi
    b       1b

poweroff:
    mov     x0, #0x08
    movk    x0, #0x8400, lsl #16       /* PSCI SYSTEM_OFF */
    hvc     #0
1:  wfi
    b       1b

/* sync vectors, 2 KiB aligned (own section so .org offsets start at 0) */
    .section .vectors, "ax"
    .balign 2048
vectors:
    .org 0x000
    b       fail                       /* EL1t sync: not used */
    .org 0x200
    b       el1h_sync
    .org 0x400
    b       el0_sync

el1h_sync:
    mrs     x1, esr_el1
    lsr     x2, x1, #26
    cbnz    x2, fail                   /* only EC=0 expected at EL1 */
    cmp     x21, #1
    b.ne    1f
    mrs     x3, elr_el1
    cmp     x3, x22
    b.ne    fail                       /* ELR must be the trapping insn */
1:  msr     elr_el1, x23
    eret

el0_sync:
    mrs     x1, esr_el1
    lsr     x2, x1, #26
    cbz     x2, 1f
    cmp     x2, #0x15                  /* SVC from EL0 */
    b.eq    2f
    b       fail
1:  cmp     x21, #6
    b.ne    fail
    mrs     x3, elr_el1
    cmp     x3, x22
    b.ne    fail
    msr     elr_el1, x23
    eret
2:  cmp     x21, #7
    b.ne    fail
    adr     x3, after_el0
    msr     elr_el1, x3
    mov     x3, #0x3c5
    msr     spsr_el1, x3
    eret

el0_entry:
    mov     x21, #6
    adr     x22, e1
    adr     x23, el0_next
e1: mrs     x0, sctlr_el1              /* must UNDEF at EL0 */
    b       fail
el0_next:
    mrs     x0, tpidr_el0              /* PL0: must NOT trap */
    mov     x21, #7
    svc     #0
    b       fail

/* x0 = NUL-terminated string */
puts:
    movz    x1, #0x0000
    movk    x1, #0x2001, lsl #16
1:  ldrb    w2, [x0], #1
    cbz     w2, 2f
    str     w2, [x1, #0x00]
    b       1b
2:  ret

    .section .rodata
msg_ok:
    .asciz "XLT-UNDEF-OK\n"
msg_bad:
    .asciz "XLT-UNDEF-FAIL\n"

    .section .bss
    .balign 16
    .space 4096
el0_stack_top:
