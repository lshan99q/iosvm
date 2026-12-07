// SPDX-License-Identifier: MIT
// Regression: the engine used to hand back a bare -1 ("block returned no
// successor") that the caller turned into a silent exit, losing the guest
// state.  A block that returns successor 0 (here: `ret` with x30 = 0) must
// keep the registers on stderr and stop the guest cleanly instead, and
// XLT_STOP_PC must take the same diagnostic exit.
    .section .text.start, "ax"
    .global _start
_start:
    mov     x30, #0                 // 0x40080000: link register cleared
    ret                             // 0x40080004: successor 0 -> lost thread
    b       .                       // never reached
