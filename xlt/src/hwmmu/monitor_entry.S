/* SPDX-License-Identifier: MIT
 *
 * monitor_entry.S — Freestanding x86-64 Ring-0 entry, GDT/IDT/TSS loaders,
 * Ring-3 IRETQ trampoline, INT 0x80 handler, and #PF/#GP/#UD/#DF trap stubs.
 *
 * Calling / Register Invariants:
 *   - GS.base = HWMMU_VCPU_SHARED_VA (0xffff808000000000) in BOTH Ring-0 and Ring-3.
 *   - Ring-0 C code is compiled with -mno-sse -mno-sse2 -mno-red-zone so XMM0..15
 *     are never clobbered across #PF / #GP / INT 0x80 fast paths!
 */
.code64
.section .text.start, "ax"

.global _start
.extern monitor_main
.extern monitor_handle_pf
.extern monitor_handle_gp
.extern monitor_handle_unexpected
.extern monitor_handle_int80

/* Entry point on first KVM_RUN: RDI = vcpu_id, RSP = per-vCPU Ring-0 boot stack. */
_start:
    andq $-16, %rsp
    call monitor_main
1:
    hlt
    jmp 1b

.section .text, "ax"

/* void monitor_load_gdt_tss(const void *gdtr, uint16_t tss_sel) */
.global monitor_load_gdt_tss
monitor_load_gdt_tss:
    lgdt (%rdi)
    /* Reload data segments with Ring-0 data selector 0x10 */
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    /* Far return to reload CS = 0x08 */
    pushq $0x08
    leaq .Lreload_cs(%rip), %rax
    pushq %rax
    lretq
.Lreload_cs:
    ltr %si
    ret

/* void monitor_load_idt(const void *idtr) */
.global monitor_load_idt
monitor_load_idt:
    lidt (%rdi)
    ret

/* void monitor_enter_ring3(uint64_t *save_r0_rsp, uint64_t r3_rip, uint64_t r3_rsp,
 *                          uint64_t r3_r15, uint64_t r3_arg0)
 *
 * Saves Ring-0 callee-saved registers on Ring-0 stack, records RSP in *save_r0_rsp,
 * and drops into Ring-3 via IRETQ. Returns only when Ring-3 invokes INT 0x80 (op=0)
 * or a fatal trap calls monitor_abort_to_ring0(save_r0_rsp).
 */
.global monitor_enter_ring3
monitor_enter_ring3:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)

    /* Prepare Ring-3 IRETQ frame on Ring-0 stack: SS, RSP, RFLAGS, CS, RIP */
    pushq $0x1B          /* Ring-3 SS (selector 0x18 | RPL 3) */
    pushq %rdx           /* r3_rsp */
    pushq $0x0002        /* RFLAGS: IF=0, IOPL=0, reserved bit 1 = 1 */
    pushq $0x23          /* Ring-3 CS (selector 0x20 | RPL 3) */
    pushq %rsi           /* r3_rip */

    /* Set Ring-3 initial registers: R15=r3_r15 (CpuRegs*), RDI=r3_r15, RSI=r3_arg0 */
    movq %rcx, %r15
    movq %rcx, %rdi
    movq %r8,  %rsi
    xorq %rax, %rax
    xorq %rbx, %rbx
    xorq %rcx, %rcx
    xorq %rdx, %rdx
    xorq %rbp, %rbp
    xorq %r8,  %r8
    xorq %r9,  %r9
    xorq %r10, %r10
    xorq %r11, %r11
    xorq %r12, %r12
    xorq %r13, %r13
    xorq %r14, %r14
    iretq

/* void monitor_return_to_ring0(uint64_t saved_r0_rsp) __attribute__((noreturn)) */
.global monitor_return_to_ring0
monitor_return_to_ring0:
    movq %rdi, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret

/* TrapFrame layout pushed by every ISR stub (matches struct TrapFrame in monitor_ring0.c):
 *   0x00: r15, r14, r13, r12, r11, r10, r9, r8, rbp, rdi, rsi, rdx, rcx, rbx, rax
 *   0x78: vec
 *   0x80: err
 *   0x88: rip, cs, rflags, rsp, ss   (hardware IRETQ frame)
 */
.macro SAVE_GPRS
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
.endm

.macro RESTORE_GPRS
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
.endm

/* #PF (vector 14, CPU pushes error code) */
.global isr_pf
isr_pf:
    pushq $14
    SAVE_GPRS
    movq %rsp, %rdi       /* TrapFrame *frame */
    movq %cr2, %rsi       /* uint64_t cr2 */
    call monitor_handle_pf
    RESTORE_GPRS
    addq $16, %rsp        /* pop vec + err */
    iretq

/* #GP (vector 13, CPU pushes error code) */
.global isr_gp
isr_gp:
    pushq $13
    SAVE_GPRS
    movq %rsp, %rdi       /* TrapFrame *frame */
    call monitor_handle_gp
    RESTORE_GPRS
    addq $16, %rsp
    iretq

/* #UD (vector 6, no CPU error code) */
.global isr_ud
isr_ud:
    pushq $0
    pushq $6
    SAVE_GPRS
    movq %rsp, %rdi
    call monitor_handle_unexpected
    RESTORE_GPRS
    addq $16, %rsp
    iretq

/* #DF (vector 8, CPU pushes error code 0) */
.global isr_df
isr_df:
    pushq $8
    SAVE_GPRS
    movq %rsp, %rdi
    call monitor_handle_unexpected
    RESTORE_GPRS
    addq $16, %rsp
    iretq

/* Generic unexpected vector stub (no error code) */
.global isr_unexpected
isr_unexpected:
    pushq $0
    pushq $255
    SAVE_GPRS
    movq %rsp, %rdi
    call monitor_handle_unexpected
    RESTORE_GPRS
    addq $16, %rsp
    iretq

/* INT 0x80 (Ring-3 syscall / exit to host; no CPU error code) */
.global isr_int80
isr_int80:
    pushq $0
    pushq $0x80
    SAVE_GPRS
    movq %rsp, %rdi       /* TrapFrame *frame */
    call monitor_handle_int80
    RESTORE_GPRS
    addq $16, %rsp
    iretq

.section .note.GNU-stack,"",@progbits
