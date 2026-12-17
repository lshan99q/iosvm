/*
 * M1.32bf MPIDR smoke (AP side, vresearch101).
 *
 * Linked at VR_FIRMWARE (0x100000) and loaded with -bios.  CPU0 prints its
 * MPIDR_EL1, starts CPU1 with PSCI CPU_ON, CPU1 prints its MPIDR_EL1 and sets
 * a flag in the scratch RAM (VR_SCRATCH 0x410000) after its UART line is out;
 * CPU0 waits for that flag, prints the CPU_ON status and powers off.
 *
 * Expected serial (deterministic):
 *   XLT-MPIDR-BEGIN
 *   XLT-CPU0-MPIDR=0000000080000000
 *   XLT-AP1-MPIDR=0000000080000001
 *   XLT-CPUON-RET=0000000000000000
 *
 * The AP cores carry mp-affinity = vCPU index (vresearch101.c), so an xlt
 * accelerator that passed the wrong identity (or the SEP's affinity 0) would
 * print a different value here.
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

    adr     x2, msg_begin
    bl      puts
    mrs     x19, mpidr_el1
    adr     x2, msg_c0
    bl      puts
    mov     x0, x19
    bl      put_hex
    mov     w2, #'\n'
    str     w2, [x1]

    movz    x0, #0x0003
    movk    x0, #0xc400, lsl #16          /* PSCI CPU_ON */
    mov     x1, #1                        /* target cpu 1 */
    adr     x2, ap1_entry
    mov     x3, #0x1234                   /* context_id */
    mov     x4, xzr
    hvc     #0
    mov     x19, x0

    movz    x1, #0x0000
    movk    x1, #0x2001, lsl #16
    /* Wait until AP1 has printed and released the flag, so the serial order is
     * fixed and AP1's line is out before the machine powers off. */
    movz    x4, #0x0041, lsl #16          /* VR_SCRATCH base 0x410000 */
1:  ldr     x5, [x4]
    cbz     x5, 1b

    adr     x2, msg_ret
    bl      puts
    mov     x0, x19
    bl      put_hex
    mov     w2, #'\n'
    str     w2, [x1]

    movz    x0, #0x0008
    movk    x0, #0x8400, lsl #16          /* PSCI SYSTEM_OFF */
    mov     x1, xzr
    hvc     #0
2:  wfi
    b       2b

ap1_entry:
    mrs     x20, mpidr_el1
    movz    x1, #0x0000
    movk    x1, #0x2001, lsl #16
    adr     x2, msg_a1
    bl      puts
    mov     x0, x20
    bl      put_hex
    mov     w2, #'\n'
    str     w2, [x1]
    movz    x4, #0x0041, lsl #16
    mov     w5, #1
    str     w5, [x4]
3:  wfi
    b       3b

puts:
    mov     x9, x30
4:  ldrb    w3, [x2], #1
    cbz     w3, 5f
    strb    w3, [x1]
    b       4b
5:  ret     x9

put_hex:
    mov     x9, x30
    mov     x10, #60
6:  lsr     x11, x0, x10
    and     x11, x11, #0xf
    cmp     x11, #9
    b.hi    7f
    add     w11, w11, #'0'
    b       8f
7:  add     w11, w11, #('a' - 10)
8:  strb    w11, [x1]
    subs    x10, x10, #4
    b.pl    6b
    ret     x9

    .section .rodata
msg_begin:  .asciz "XLT-MPIDR-BEGIN\n"
msg_c0:     .asciz "XLT-CPU0-MPIDR="
msg_ret:    .asciz "XLT-CPUON-RET="
msg_a1:     .asciz "XLT-AP1-MPIDR="
