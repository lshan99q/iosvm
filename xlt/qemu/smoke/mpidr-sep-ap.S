/*
 * M1.32bf MPIDR smoke (AP side for the SEP run, vresearch101).
 *
 * Loaded with -bios at VR_FIRMWARE (0x100000).  Does not print: it waits for
 * the SEP payload (mpidr-sep.S) to release the flag in VR_SCRATCH (0x410000),
 * then powers the machine off with PSCI SYSTEM_OFF, so the serial log contains
 * only the SEP's MPIDR line on both accelerators.
 */
    .section .text
    .globl _start
_start:
    movz    x4, #0x0041, lsl #16          /* VR_SCRATCH base 0x410000 */
1:  ldr     x5, [x4]
    cbz     x5, 1b
    movz    x0, #0x0008
    movk    x0, #0x8400, lsl #16          /* PSCI SYSTEM_OFF */
    mov     x1, xzr
    hvc     #0
2:  wfi
    b       2b
