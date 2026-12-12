// SPDX-License-Identifier: MIT
/* Fixed even-register wrappers for CASP, so the C fixtures never have to rely
 * on the inline-asm register allocator producing consecutive pairs. */

    .text

// void casp64(uint64_t *mem, uint64_t cs, uint64_t ct, uint64_t cn,
//             uint64_t cm, uint64_t old[2])
    .global casp64
    .type casp64, %function
casp64:
    mov     x6, x1
    mov     x7, x2
    mov     x8, x3
    mov     x9, x4
    casp    x6, x7, x8, x9, [x0]
    stp     x6, x7, [x5]
    ret

// void casa64(...)
    .global casa64
    .type casa64, %function
casa64:
    mov     x6, x1
    mov     x7, x2
    mov     x8, x3
    mov     x9, x4
    caspa   x6, x7, x8, x9, [x0]
    stp     x6, x7, [x5]
    ret

// void caspl64(...)
    .global caspl64
    .type caspl64, %function
caspl64:
    mov     x6, x1
    mov     x7, x2
    mov     x8, x3
    mov     x9, x4
    caspl   x6, x7, x8, x9, [x0]
    stp     x6, x7, [x5]
    ret

// void caspal64(...)
    .global caspal64
    .type caspal64, %function
caspal64:
    mov     x6, x1
    mov     x7, x2
    mov     x8, x3
    mov     x9, x4
    caspal  x6, x7, x8, x9, [x0]
    stp     x6, x7, [x5]
    ret

// void casp32(uint32_t *mem, uint32_t cs, uint32_t ct, uint32_t cn,
//             uint32_t cm, uint32_t old[2])
    .global casp32
    .type casp32, %function
casp32:
    mov     w6, w1
    mov     w7, w2
    mov     w8, w3
    mov     w9, w4
    casp    w6, w7, w8, w9, [x0]
    stp     w6, w7, [x5]
    ret

// void casp64_overlap(uint64_t *mem, uint64_t cs, uint64_t ct, uint64_t old[2])
    .global casp64_overlap
    .type casp64_overlap, %function
casp64_overlap:
    mov     x6, x1
    mov     x7, x2
    casp    x6, x7, x6, x7, [x0]
    stp     x6, x7, [x3]
    ret
