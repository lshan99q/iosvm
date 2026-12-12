// SPDX-License-Identifier: MIT
// UDIV/SDIV semantics: divide by zero yields 0 (no trap), SDIV overflow
// (INT_MIN / -1) yields INT_MIN, W-form divides the low 32 bits and writes the
// quotient zero-extended.  The JIT used to lower these to a bare host div with
// the divisor untouched, which raised SIGFPE on zero; the P2 interpreter used
// 64-bit math for W-form.  Operands are loaded from memory so the JIT cannot
// constant-fold the division away.
    .section .text.start, "ax"
    .global _start
_start:
    ldr  x0, =__stack_top
    mov  sp, x0

    adr  x9, vals
    // 1: udiv 100 / 0 -> 0
    ldr  x1, [x9, #0]
    ldr  x2, [x9, #8]
    udiv x0, x1, x2
    adr  x1, s1
    bl   report
    // 2: sdiv 100 / 0 -> 0
    ldr  x1, [x9, #16]
    ldr  x2, [x9, #24]
    sdiv x0, x1, x2
    adr  x1, s2
    bl   report
    // 3: sdiv INT64_MIN / -1 -> INT64_MIN
    ldr  x1, [x9, #32]
    ldr  x2, [x9, #40]
    sdiv x0, x1, x2
    adr  x1, s3
    bl   report
    // 4: sdiv w: 0x80000000 / -1 -> 0x0000000080000000
    ldr  w1, [x9, #48]
    ldr  w2, [x9, #52]
    sdiv w0, w1, w2
    adr  x1, s4
    bl   report
    // 5: udiv 100 / 7 -> 14
    ldr  x1, [x9, #56]
    ldr  x2, [x9, #64]
    udiv x0, x1, x2
    adr  x1, s5
    bl   report
    // 6: sdiv -100 / 7 -> -14 (truncating toward zero)
    ldr  x1, [x9, #72]
    ldr  x2, [x9, #80]
    sdiv x0, x1, x2
    adr  x1, s6
    bl   report
    // 7: sdiv w: -5 / 2 -> 0x00000000fffffffe (truncating toward zero)
    ldr  w1, [x9, #88]
    ldr  w2, [x9, #92]
    sdiv w0, w1, w2
    adr  x1, s7
    bl   report
    // 8: udiv w: 0xffffffff / 3 -> 0x0000000055555555
    ldr  w1, [x9, #96]
    ldr  w2, [x9, #100]
    udiv w0, w1, w2
    adr  x1, s8
    bl   report
    // 9: sdiv w: 7 / 0 -> 0
    ldr  w1, [x9, #104]
    ldr  w2, [x9, #108]
    sdiv w0, w1, w2
    adr  x1, s9
    bl   report
    // 10: sdiv -100 / 7 with all 64 bits of the dividend holding the sign
    ldr  x1, [x9, #112]
    ldr  x2, [x9, #120]
    sdiv x0, x1, x2
    adr  x1, s10
    bl   report

    mov  x0, #0x18
    mov  x1, #0
    hlt  #0xf000
1:  b 1b

report:                             // x1 = label, x0 = value
    stp  x29, x30, [sp, #-32]!
    mov  x29, sp
    stp  x19, x20, [sp, #16]
    mov  x19, x0
    mov  x0, #4
    hlt  #0xf000                  // SYS_WRITE0: "caseN: "
    adr  x20, hexbuf
    mov  w2, #'0'
    strb w2, [x20]
    mov  w2, #'x'
    strb w2, [x20, #1]
    mov  x2, #15
2:  and  x3, x19, #0xf
    cmp  x3, #10
    b.lo 3f
    add  x3, x3, #('a'-10)
    b    4f
3:  add  x3, x3, #'0'
4:  add  x4, x20, x2
    strb w3, [x4, #2]
    lsr  x19, x19, #4
    subs x2, x2, #1
    b.pl 2b
    mov  w2, #'\n'
    strb w2, [x20, #18]
    mov  x1, x20
    mov  x0, #4
    hlt  #0xf000                  // SYS_WRITE0: "0x<hex>\n"
    ldp  x19, x20, [sp, #16]
    ldp  x29, x30, [sp], #32
    ret

    .section .data
    .balign 8
vals:
    .quad 100, 0                      // 1: udiv 100 / 0
    .quad 100, 0                      // 2: sdiv 100 / 0
    .quad 0x8000000000000000, -1      // 3: sdiv INT64_MIN / -1
    .word 0x80000000, -1              // 4: sdiv w
    .quad 100, 7                      // 5: udiv 100 / 7
    .quad -100, 7                     // 6: sdiv -100 / 7
    .word -5, 2                       // 7: sdiv w
    .word 0xffffffff, 3               // 8: udiv w
    .word 7, 0                        // 9: sdiv w
    .quad -100, 7                     // 10: sdiv 64-bit -100 / 7

    .section .rodata
s1:  .asciz "case1:  "
s2:  .asciz "case2:  "
s3:  .asciz "case3:  "
s4:  .asciz "case4:  "
s5:  .asciz "case5:  "
s6:  .asciz "case6:  "
s7:  .asciz "case7:  "
s8:  .asciz "case8:  "
s9:  .asciz "case9:  "
s10: .asciz "case10: "
    .section .bss
    .balign 8
hexbuf: .skip 24
