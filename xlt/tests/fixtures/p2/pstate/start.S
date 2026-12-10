// SPDX-License-Identifier: MIT
// Stage-2 PSTATE / SPSR audit fixture (EL1 only).
//
// Checks the PSTATE state model the translator must provide for XNU arm64:
//   1 CurrentEL reads EL1
//   2-3 DAIF set/clear round trip (msr daifset/daifclr + mrs daif)
//   4-6 PAN default 0, write 1 -> read 1, clear -> read 0
//   7 NZCV round trip (msr nzcv + mrs nzcv)
//   8-9 ELR_EL1 / SPSR_EL1 full-width round trip (C|DAIF|EL1h)
//  10-11 SPSel bank switch: sp follows SP_EL0 while SPSel=0, SP_EL1 when 1
//
// Prints 'g' when every check passes, otherwise the failing check index
// ('1'..'9', 'a' for 10, 'b' for 11) on the PL011 UART, then parks in WFI.
    .section .text.start, "ax"
    .global _start
_start:
    ldr     x9, =__stack_top
    mov     sp, x9
    msr     sp_el0, x9

    // 1: CurrentEL == EL1.
    mrs     x0, currentel
    lsr     x0, x0, #2
    cmp     x0, #1
    b.ne    fail1

    // 2: DAIF.I set by daifset survives mrs.
    msr     daifset, #0xf
    mrs     x0, daif
    and     x0, x0, #0x3c0
    cmp     x0, #0x3c0
    b.ne    fail2
    // 3: daifclr clears them again.
    msr     daifclr, #0xf
    mrs     x0, daif
    and     x0, x0, #0x3c0
    cbnz    x0, fail3

    // 4: PAN reads 0 out of reset.
    mrs     x0, pan
    cbnz    x0, fail4
    // 5: PAN write/read round trip (PSTATE.PAN lives at bit 22).
    mov     x0, #0x400000
    msr     pan, x0
    mrs     x1, pan
    cmp     x1, #0x400000
    b.ne    fail5
    // 6: PAN clear.
    msr     pan, xzr
    mrs     x1, pan
    cbnz    x1, fail6

    // 7: NZCV round trip (N|C).
    movz    x0, #0xa000, lsl #16
    msr     nzcv, x0
    mrs     x1, nzcv
    cmp     x1, x0
    b.ne    fail7

    // 8: ELR_EL1 round trip.
    adr     x0, elr_ok
    msr     elr_el1, x0
    mrs     x1, elr_el1
    cmp     x1, x0
    b.ne    fail8
    b       elr_ok
elr_ok:
    // 9: SPSR_EL1 round trip: C | DAIF | EL1h.
    movz    x0, #0x2000, lsl #16
    movk    x0, #0x3c5
    msr     spsr_el1, x0
    mrs     x1, spsr_el1
    cmp     x1, x0
    b.ne    fail9

    // 12: SPSR_EL1 keeps SS(21)/UAO(23) on armv8.2 (A76); the engine used to
    // mask them out, so mrs read back only C|DAIF|M.
    movz    x0, #0x00a0, lsl #16
    movk    x0, #0x3c5
    msr     spsr_el1, x0
    mrs     x1, spsr_el1
    cmp     x1, x0
    b.ne    failc

    // 10: SPSel=0 (EL1t): sp reads SP_EL0.
    mov     x2, sp
    ldr     x3, =0x12340000
    msr     sp_el0, x3
    msr     spsel, #0
    mov     x4, sp
    cmp     x4, x3
    b.ne    faila
    // 11: SPSel=1 (EL1h): sp reads SP_EL1 again.
    msr     spsel, #1
    mov     x5, sp
    cmp     x5, x2
    b.ne    failb
    msr     sp_el0, x2

    mov     w1, #'g'
    b       emit
fail1:  mov w1, #'1'
    b       emit
fail2:  mov w1, #'2'
    b       emit
fail3:  mov w1, #'3'
    b       emit
fail4:  mov w1, #'4'
    b       emit
fail5:  mov w1, #'5'
    b       emit
fail6:  mov w1, #'6'
    b       emit
fail7:  mov w1, #'7'
    b       emit
fail8:  mov w1, #'8'
    b       emit
fail9:  mov w1, #'9'
    b       emit
faila:  mov w1, #'a'
    b       emit
failb:  mov w1, #'b'
    b       emit
failc:  mov w1, #'c'
    b       emit
emit:
    movz    x3, #0x0900, lsl #16   // PL011 data register
    strb    w1, [x3]
    movz    x0, #0x8400, lsl #16   // PSCI SYSTEM_OFF so the runner terminates
    movk    x0, #0x0008
    hvc     #0
1:  wfi
    b       1b
