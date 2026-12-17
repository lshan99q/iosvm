/*
 * M1.32bf MPIDR smoke (SEP core, vresearch101).
 *
 * Loaded as sep-rom (SEP_ROM_BASE 0x2000000).  The SEP core prints its
 * MPIDR_EL1 on the shared PL011 (visible through sep-memory's system alias),
 * then sets the flag in VR_SCRATCH (0x410000) so the AP payload can power off.
 *
 * Expected serial: XLT-SEP-MPIDR=0000000080000000
 *
 * The SEP CPU has vCPU index 2 but mp-affinity 0 (vresearch101.c create_sep):
 * TCG reports 0x80000000; the xlt accelerator must pass mp_affinity, not the
 * index, to the engine's MPIDR override.
 */
    .section .text
    .globl _start
_start:
    movz    x1, #0x0000
    movk    x1, #0x2001, lsl #16          /* x1 = 0x20010000 VR_UART */
    mov     w2, #0x70
    str     w2, [x1, #0x2c]
    mov     w2, #13
    str     w2, [x1, #0x24]
    mov     w2, #1
    str     w2, [x1, #0x28]
    mov     w2, #0x301
    str     w2, [x1, #0x30]

    mrs     x19, mpidr_el1
    adr     x2, msg
    bl      puts
    mov     x0, x19
    bl      put_hex
    mov     w2, #'\n'
    str     w2, [x1]

    /* Release the AP: the UART bytes are already out (MMIO stores are synchronous). */
    movz    x4, #0x0041, lsl #16          /* VR_SCRATCH base 0x410000 */
    mov     w5, #1
    str     w5, [x4]
1:  wfi
    b       1b

puts:
    mov     x9, x30
2:  ldrb    w3, [x2], #1
    cbz     w3, 3f
    strb    w3, [x1]
    b       2b
3:  ret     x9

put_hex:
    mov     x9, x30
    mov     x10, #60
4:  lsr     x11, x0, x10
    and     x11, x11, #0xf
    cmp     x11, #9
    b.hi    5f
    add     w11, w11, #'0'
    b       6f
5:  add     w11, w11, #('a' - 10)
6:  strb    w11, [x1]
    subs    x10, x10, #4
    b.pl    4b
    ret     x9

    .section .rodata
msg:        .asciz "XLT-SEP-MPIDR="
