// SPDX-License-Identifier: MIT
// Exclusive-access alignment fixture (t175).
//
// Every unaligned exclusive load must take a synchronous data abort with
// ESR.ISS = DFSC 0x21 (alignment fault), even though the monitor is not held.
// For STXR the Arm ARM only guarantees the alignment fault when
// ExclusiveMonitorsPass() returns TRUE; on a monitor miss the fault is
// IMPLEMENTATION DEFINED and TCG/xlt return status 1 without faulting.  The
// aligned controls at the end must still commit and return status 0.
//
// Output is deterministic: one "cN <text>" line per case, plus "fault" and
// three hex lines (ESR, FAR, ELR) from the EL1h sync handler, which resumes
// after the faulting instruction.

    .macro PRINT_STR msg
    adr x1, \msg
    mov x0, #4
    hlt #0xf000
    .endm

    .section .text.start, "ax"
    .globl _start
_start:
    adr x0, vectors
    msr vbar_el1, x0
    isb
    adr x20, buf
    adr x21, buf16
    adr x22, tail_end

    // c1: unaligned LDXR (64-bit) must fault.
    mov x19, #1
    PRINT_STR c1
    mov x26, #0
    add x1, x20, #1
    ldxr x8, [x1]
    cbnz x26, 1f
    PRINT_STR nofault
1:
    // c2: unaligned LDAXR (64-bit) must fault.
    mov x19, #2
    PRINT_STR c2
    mov x26, #0
    add x1, x20, #1
    ldaxr x8, [x1]
    cbnz x26, 2f
    PRINT_STR nofault
2:
    // c3: unaligned LDXR (32-bit) must fault.
    mov x19, #3
    PRINT_STR c3
    mov x26, #0
    add x1, x20, #2
    ldxr w8, [x1]
    cbnz x26, 3f
    PRINT_STR nofault
3:
    // c4: unaligned LDXRH must fault.
    mov x19, #4
    PRINT_STR c4
    mov x26, #0
    add x1, x20, #1
    ldxrh w8, [x1]
    cbnz x26, 4f
    PRINT_STR nofault
4:
    // c5: unaligned LDXP (pair of words) must fault (needs 8-byte alignment).
    mov x19, #5
    PRINT_STR c5
    mov x26, #0
    add x1, x20, #4
    ldxp w8, w9, [x1]
    cbnz x26, 5f
    PRINT_STR nofault
5:
    // c6: unaligned LDXP (pair of doublewords) must fault (needs 16).
    mov x19, #6
    PRINT_STR c6
    mov x26, #0
    add x1, x20, #8
    ldxp x8, x9, [x1]
    cbnz x26, 6f
    PRINT_STR nofault
6:
    // c7: byte exclusive load is always aligned; report the value.
    mov x19, #7
    PRINT_STR c7
    mov x26, #0
    add x1, x20, #1
    ldxrb w8, [x1]
    mov x4, x8
    PRINT_STR val
    bl phex
    clrex
    // c8: unaligned STXR (32-bit), monitor not held -> status 1, no fault.
    mov x19, #8
    PRINT_STR c8
    mov x26, #0
    clrex
    add x1, x20, #1
    mov w8, #0x11
    stxr w2, w8, [x1]
    mov x4, x2
    PRINT_STR status
    bl phex
    // c9: unaligned STLXR, monitor not held -> status 1, no fault.
    mov x19, #9
    PRINT_STR c9
    mov x26, #0
    clrex
    add x1, x20, #2
    mov w8, #0x22
    stlxr w2, w8, [x1]
    mov x4, x2
    PRINT_STR status
    bl phex
    // c10: unaligned STXRH, monitor not held -> status 1.
    mov x19, #10
    PRINT_STR c10
    mov x26, #0
    clrex
    add x1, x20, #1
    mov w8, #0x33
    stxrh w2, w8, [x1]
    mov x4, x2
    PRINT_STR status
    bl phex
    // c11: unaligned STXP (word pair), monitor not held -> status 1.
    mov x19, #11
    PRINT_STR c11
    mov x26, #0
    clrex
    add x1, x20, #4
    mov w8, #0x44
    mov w9, #0x55
    stxp w2, w8, w9, [x1]
    mov x4, x2
    PRINT_STR status
    bl phex
    // c12: byte STXR (always aligned), monitor not held -> status 1.
    mov x19, #12
    PRINT_STR c12
    mov x26, #0
    clrex
    add x1, x20, #1
    mov w8, #0x66
    stxrb w2, w8, [x1]
    mov x4, x2
    PRINT_STR status
    bl phex
    // c13: unaligned LDXR crossing the last bytes of a page must fault.
    mov x19, #13
    PRINT_STR c13
    mov x26, #0
    sub x1, x22, #3
    ldxr x8, [x1]
    cbnz x26, 13f
    PRINT_STR nofault
13:
    // c14: aligned LDXR then matching STXR must commit, status 0.
    mov x19, #14
    PRINT_STR c14
    mov x26, #0
    mov x1, x20
    ldxr x8, [x1]
    mov w8, #0x77
    stxr w2, w8, [x1]
    mov x4, x2
    PRINT_STR status
    bl phex
    // c15: aligned LDXP then matching STXP (16-byte) must commit, status 0.
    mov x19, #15
    PRINT_STR c15
    mov x26, #0
    mov x1, x21
    ldxp x8, x9, [x1]
    mov w8, #0x88
    mov w9, #0x99
    stxp w2, w8, w9, [x1]
    mov x4, x2
    PRINT_STR status
    bl phex

    // c16: unaligned LDAXP (word pair) must fault.
    mov x19, #16
    PRINT_STR c16
    mov x26, #0
    clrex
    add x1, x20, #4
    ldaxp w8, w9, [x1]
    cbnz x26, 16f
    PRINT_STR nofault
16:
    // c17: unaligned STLXP (word pair), monitor not held -> status 1.
    mov x19, #17
    PRINT_STR c17
    mov x26, #0
    clrex
    add x1, x20, #4
    mov w8, #0xaa
    mov w9, #0xbb
    stlxp w2, w8, w9, [x1]
    mov x4, x2
    PRINT_STR status
    bl phex

done:
    mov x0, #0x18
    mov x1, #0
    hlt #0xf000
1:  b 1b

// x4 as 8 hex digits + newline (little-endian nibble order)
phex:
    adr x9, hexbuf
    mov w5, #28
20:
    lsl w6, w4, w5
    lsr w6, w6, #28
    cmp w6, #9
    add w7, w6, #'0'
    b.ls 21f
    add w7, w6, #('a' - 10)
21:
    strb w7, [x9], #1
    subs w5, w5, #4
    b.ge 20b
    mov w7, #'\n'
    strb w7, [x9]
    adr x1, hexbuf
    mov x0, #0x04
    hlt #0xf000
    ret

// EL1h sync handler: report ESR/FAR/ELR and resume after the instruction.
fault:
    mrs x23, esr_el1
    mrs x24, far_el1
    mrs x25, elr_el1
    PRINT_STR msg_fault
    mov x4, x23
    bl phex
    mov x4, x24
    bl phex
    mov x4, x25
    bl phex
    add x25, x25, #4
    msr elr_el1, x25
    mov x26, #1
    eret

    .balign 0x800
vectors:
    .balign 0x80
    b done                  // 0x000 sync EL1t
    .balign 0x80
    b done                  // 0x080 IRQ
    .balign 0x80
    b done                  // 0x100 FIQ
    .balign 0x80
    b done                  // 0x180 SError
    .balign 0x80
    b fault                 // 0x200 sync EL1h
    .balign 0x80
    b done                  // 0x280 IRQ
    .balign 0x80
    b done                  // 0x300 FIQ
    .balign 0x80
    b done                  // 0x380 SError

    .section .data
    .balign 16
buf:  .space 64
    .balign 16
buf16: .space 64
hexbuf: .zero 16
c1:  .asciz "c1 ldxr64\n"
c2:  .asciz "c2 ldaxr64\n"
c3:  .asciz "c3 ldxr32\n"
c4:  .asciz "c4 ldxrh\n"
c5:  .asciz "c5 ldxp-w\n"
c6:  .asciz "c6 ldxp-x\n"
c7:  .asciz "c7 ldxrb\n"
c8:  .asciz "c8 stxr32\n"
c9:  .asciz "c9 stlxr\n"
c10: .asciz "c10 stxrh\n"
c11: .asciz "c11 stxp-w\n"
c12: .asciz "c12 stxrb\n"
c13: .asciz "c13 tail-ldxr\n"
c14: .asciz "c14 aligned-ldxr-stxr\n"
c15: .asciz "c15 aligned-ldxp-stxp\n"
c16: .asciz "c16 ldaxp-w\n"
c17: .asciz "c17 stlxp-w\n"
msg_fault: .asciz "fault esr far elr:\n"
nofault: .asciz "nofault\n"
status: .asciz "status "
val:   .asciz "val "
    .balign 4096
tail: .space 4088
tail_end: .quad 0x1122334455667788
