    .section .text
    .global _start
_start:
    // report current EL
    mrs x20, CurrentEL
    lsr x20, x20, #2
    // set VBAR_EL1 and VBAR_EL2 to vectors
    adr x0, vectors
    msr vbar_el1, x0
    isb
    // print "el=" and value
    adr x1, msg_el
    bl puts
    mov x0, x20
    bl puthex
    bl newline
    // execute undefined instructions
    adr x1, msg_before
    bl puts
    .word 0xe7ffdeff              // Apple invalid-instruction sentinel
    .word 0x00001234              // A64 UDF #0x1234
    .word 0xdeadbeef              // unallocated encoding
after:
    adr x1, msg_after
    bl puts
    // exit semihosting
    mov x0, #0x18
    mov x1, #0
    hlt #0xf000
1:  b 1b

// vector table, 2KB aligned; only current-EL SPx sync at 0x200
    .balign 2048
vectors:
    .space 0x200
    b sync_handler
    .space 0x5e0
sync_handler:
    mrs x9, esr_el1
    mrs x10, elr_el1
    mrs x11, spsr_el1
    adr x1, msg_undef
    bl puts
    mov x0, x9
    bl puthex
    adr x1, msg_elr
    bl puts
    mov x0, x10
    bl puthex
    adr x1, msg_spsr
    bl puts
    mov x0, x11
    bl puthex
    bl newline
    add x10, x10, #4
    msr elr_el1, x10
    eret

puts:   // x1 = string
    mov x0, #4
    hlt #0xf000
    ret
puthex: // x0 value
    adr x2, hexdigits
    adr x3, hexbuf
    mov x4, #16
1:  lsr x5, x0, #60
    ldrb w6, [x2, x5]
    strb w6, [x3], #1
    lsl x0, x0, #4
    subs x4, x4, #1
    b.ne 1b
    adr x1, hexbuf
    mov x0, #4
    hlt #0xf000
    ret
newline:
    adr x1, nl
    mov x0, #4
    hlt #0xf000
    ret

    .section .rodata
msg_el: .asciz "el="
msg_before: .asciz "before-undef\n"
msg_undef: .asciz "undef esr="
msg_elr: .asciz " elr="
msg_spsr: .asciz " spsr="
msg_after: .asciz "after-undef\n"
nl: .asciz "\n"
hexdigits: .ascii "0123456789abcdef"
    .section .bss
    .balign 8
hexbuf: .space 16
