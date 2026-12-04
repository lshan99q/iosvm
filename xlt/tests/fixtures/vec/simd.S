// SPDX-License-Identifier: MIT
// q-register load/store smoke test: stage known qword values in memory, move them
// through q0/q1 and q2/q3, then verify the scalar halves. Exit code 0 on success.
.section .text
.global _start
_start:
    movz x0, #0xf000
    movk x0, #0x4007, lsl #16
    mov sp, x0
    mov x9, sp

    movz x5, #0x1122
    movk x5, #0x3344, lsl #16
    movk x5, #0x5566, lsl #32
    movk x5, #0x7788, lsl #48
    movz x6, #0x99aa
    movk x6, #0xbbcc, lsl #16
    movk x6, #0xddee, lsl #32
    movk x6, #0xff00, lsl #48

    // q0 = { x5, x6 }; q1 = { x6, x5 } in the stack window.
    str x5, [sp, #-64]
    str x6, [sp, #-56]
    str x6, [sp, #-48]
    str x5, [sp, #-40]
    ldp q0, q1, [sp, #-64]

    // Isolate the first load before touching the writeback pair.
    str q0, [sp, #-96]
    ldr x7, [sp, #-96]
    ldr x8, [sp, #-88]
    cmp x7, x5
    b.ne 10f
    cmp x8, x6
    b.ne 11f
    str q1, [sp, #-96]
    ldr x7, [sp, #-96]
    ldr x8, [sp, #-88]
    cmp x7, x6
    b.ne 12f
    cmp x8, x5
    b.ne 13f

    // Round-trip through another slot using stp/ldp with writeback.
    sub sp, sp, #96
    stp q0, q1, [sp, #-32]!
    ldp q2, q3, [sp], #32
    add sp, sp, #96

    // Isolate the post-index pair before the single store.
    str q2, [sp, #-96]
    ldr x7, [sp, #-96]
    ldr x8, [sp, #-88]
    cmp x7, x5
    b.ne 14f
    cmp x8, x6
    b.ne 15f
    str q3, [sp, #-96]
    ldr x7, [sp, #-96]
    ldr x8, [sp, #-88]
    cmp x7, x6
    b.ne 16f
    cmp x8, x5
    b.ne 17f

    // Store q2 as a single q register and reload its two halves.
    sub sp, sp, #64
    str q2, [sp]
    ldr x7, [sp]
    ldr x8, [sp, #8]
    cmp x7, x5
    b.ne 2f
    cmp x8, x6
    b.ne 3f

    // q3 should have the second source pair.
    str q3, [sp]
    ldr x7, [sp]
    ldr x8, [sp, #8]
    cmp x7, x6
    b.ne 4f
    cmp x8, x5
    b.ne 5f

    // unscaled stur/ldur round-trip
    sub sp, sp, #16
    stur q2, [sp]
    ldur q4, [sp]
    str q4, [sp]
    ldr x7, [sp]
    ldr x8, [sp, #8]
    cmp x7, x5
    b.ne 6f
    cmp x8, x6
    b.ne 7f
    add sp, sp, #16

    // Scalar d/s/h/b load/store forms (same memory as the q tests).
    mov sp, x9
    sub sp, sp, #128
    str x5, [sp]
    str x6, [sp, #8]
    ldr d8, [sp]
    str d8, [sp, #16]
    ldr x7, [sp, #16]
    cmp x7, x5
    b.ne 18f
    ldp d10, d11, [sp]
    stp d10, d11, [sp, #24]
    ldr x7, [sp, #24]
    ldr x8, [sp, #32]
    cmp x7, x5
    b.ne 19f
    cmp x8, x6
    b.ne 20f
    stur d10, [sp, #40]
    ldur d12, [sp, #40]
    str d12, [sp, #48]
    ldr x7, [sp, #48]
    cmp x7, x5
    b.ne 21f
    str w5, [sp, #56]
    ldr s13, [sp, #56]
    str s13, [sp, #60]
    ldr w7, [sp, #60]
    cmp w7, w5
    b.ne 22f
    strh w5, [sp, #64]
    ldrh w7, [sp, #64]
    and w8, w5, #0xffff
    cmp w7, w8
    b.ne 23f
    ldr h14, [sp, #64]
    str h14, [sp, #66]
    ldrh w7, [sp, #66]
    cmp w7, w8
    b.ne 23f
    strb w5, [sp, #68]
    ldr b15, [sp, #68]
    str b15, [sp, #69]
    ldrb w7, [sp, #69]
    cmp w7, #0x22
    b.ne 24f
    add sp, sp, #128

    movz x0, #0x0008
    movk x0, #0x8400, lsl #16
    hvc #0
2:
    mov x1, #2
    b 9f
3:
    mov x1, #3
    b 9f
4:
    mov x1, #4
    b 9f
5:
    mov x1, #5
    b 9f
6:
    mov x1, #6
    b 9f
7:
    mov x1, #7
    b 9f
1:
    mov x1, #1
10:
    mov x1, #10
    b 9f
11:
    mov x1, #11
    b 9f
12:
    mov x1, #12
    b 9f
13:
    mov x1, #13
    b 9f
14:
    mov x1, #14
    b 9f
15:
    mov x1, #15
    b 9f
16:
    mov x1, #16
    b 9f
17:
    mov x1, #17
    b 9f
9:
    mov x0, #0x18
    hlt #0xf000
18:
    mov x0, #0x18
    mov x1, #18
    hlt #0xf000
19:
    mov x0, #0x18
    mov x1, #19
    hlt #0xf000
20:
    mov x0, #0x18
    mov x1, #20
    hlt #0xf000
21:
    mov x0, #0x18
    mov x1, #21
    hlt #0xf000
22:
    mov x0, #0x18
    mov x1, #22
    hlt #0xf000
23:
    mov x0, #0x18
    mov x1, #23
    hlt #0xf000
24:
    mov x0, #0x18
    mov x1, #24
    hlt #0xf000
