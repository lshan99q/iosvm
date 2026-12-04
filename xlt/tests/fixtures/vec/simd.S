// SPDX-License-Identifier: MIT
// q-register load/store smoke test: stage known qword values in memory, move them
// through q0/q1 and q2/q3, then verify the scalar halves. Exit code 0 on success.
.section .text
.global _start
_start:
    movz x0, #0xf000
    movk x0, #0x4007, lsl #16
    mov sp, x0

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

    mov x0, #0x18
    mov x1, #0
    hlt #0xf000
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
