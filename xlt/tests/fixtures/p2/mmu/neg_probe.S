// SPDX-License-Identifier: MIT
// P2.1 negative fixture: branch into an unmapped VA and land back at a recovery label.
    .section .text
    .global ifetch_probe
ifetch_probe:
    stp     x29, x30, [sp, #-16]!
    adrp    x10, g_recover_elr
    add     x10, x10, :lo12:g_recover_elr
    adr     x9, ifetch_recover
    str     x9, [x10]
    mov     x9, #0x70000000
    blr     x9
ifetch_recover:
    ldp     x29, x30, [sp], #16
    ret
