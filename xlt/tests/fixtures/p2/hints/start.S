    .section .text
    .global _start
_start:
    mrs x0, cpacr_el1
    orr x0, x0, #(3 << 20)
    msr cpacr_el1, x0
    isb
    mov x0, #0
    sev
    hint #0
    add x0, x0, #1
    sev
    hint #1
    add x0, x0, #1
    sev
    hint #2
    add x0, x0, #1
    sev
    hint #4
    add x0, x0, #1
    sev
    hint #5
    add x0, x0, #1
    sev
    hint #6
    add x0, x0, #1
    sev
    hint #7
    add x0, x0, #1
    sev
    hint #8
    add x0, x0, #1
    sev
    hint #9
    add x0, x0, #1
    sev
    hint #10
    add x0, x0, #1
    sev
    hint #11
    add x0, x0, #1
    sev
    hint #12
    add x0, x0, #1
    sev
    hint #13
    add x0, x0, #1
    sev
    hint #14
    add x0, x0, #1
    sev
    hint #15
    add x0, x0, #1
    sev
    hint #16
    add x0, x0, #1
    sev
    hint #17
    add x0, x0, #1
    sev
    hint #18
    add x0, x0, #1
    sev
    hint #19
    add x0, x0, #1
    sev
    hint #20
    add x0, x0, #1
    sev
    hint #21
    add x0, x0, #1
    sev
    hint #22
    add x0, x0, #1
    sev
    hint #23
    add x0, x0, #1
    sev
    hint #24
    add x0, x0, #1
    sev
    hint #25
    add x0, x0, #1
    sev
    hint #26
    add x0, x0, #1
    sev
    hint #27
    add x0, x0, #1
    sev
    hint #28
    add x0, x0, #1
    sev
    hint #29
    add x0, x0, #1
    sev
    hint #30
    add x0, x0, #1
    sev
    hint #31
    add x0, x0, #1
    sev
    hint #32
    add x0, x0, #1
    sev
    hint #33
    add x0, x0, #1
    sev
    hint #34
    add x0, x0, #1
    sev
    hint #35
    add x0, x0, #1
    sev
    hint #36
    add x0, x0, #1
    sev
    hint #37
    add x0, x0, #1
    sev
    hint #38
    add x0, x0, #1
    sev
    hint #39
    add x0, x0, #1
    sev
    hint #40
    add x0, x0, #1
    sev
    hint #41
    add x0, x0, #1
    sev
    hint #42
    add x0, x0, #1
    sev
    hint #43
    add x0, x0, #1
    sev
    hint #44
    add x0, x0, #1
    sev
    hint #45
    add x0, x0, #1
    sev
    hint #46
    add x0, x0, #1
    sev
    hint #47
    add x0, x0, #1
    sev
    hint #48
    add x0, x0, #1
    sev
    hint #49
    add x0, x0, #1
    sev
    hint #50
    add x0, x0, #1
    sev
    hint #51
    add x0, x0, #1
    sev
    hint #52
    add x0, x0, #1
    sev
    hint #53
    add x0, x0, #1
    sev
    hint #54
    add x0, x0, #1
    sev
    hint #55
    add x0, x0, #1
    sev
    hint #56
    add x0, x0, #1
    sev
    hint #57
    add x0, x0, #1
    sev
    hint #58
    add x0, x0, #1
    sev
    hint #59
    add x0, x0, #1
    sev
    hint #60
    add x0, x0, #1
    sev
    hint #61
    add x0, x0, #1
    sev
    hint #62
    add x0, x0, #1
    sev
    hint #63
    add x0, x0, #1
    sev
    hint #64
    add x0, x0, #1
    sev
    hint #65
    add x0, x0, #1
    sev
    hint #66
    add x0, x0, #1
    sev
    hint #67
    add x0, x0, #1
    sev
    hint #68
    add x0, x0, #1
    sev
    hint #69
    add x0, x0, #1
    sev
    hint #70
    add x0, x0, #1
    sev
    hint #71
    add x0, x0, #1
    sev
    hint #72
    add x0, x0, #1
    sev
    hint #73
    add x0, x0, #1
    sev
    hint #74
    add x0, x0, #1
    sev
    hint #75
    add x0, x0, #1
    sev
    hint #76
    add x0, x0, #1
    sev
    hint #77
    add x0, x0, #1
    sev
    hint #78
    add x0, x0, #1
    sev
    hint #79
    add x0, x0, #1
    sev
    hint #80
    add x0, x0, #1
    sev
    hint #81
    add x0, x0, #1
    sev
    hint #82
    add x0, x0, #1
    sev
    hint #83
    add x0, x0, #1
    sev
    hint #84
    add x0, x0, #1
    sev
    hint #85
    add x0, x0, #1
    sev
    hint #86
    add x0, x0, #1
    sev
    hint #87
    add x0, x0, #1
    sev
    hint #88
    add x0, x0, #1
    sev
    hint #89
    add x0, x0, #1
    sev
    hint #90
    add x0, x0, #1
    sev
    hint #91
    add x0, x0, #1
    sev
    hint #92
    add x0, x0, #1
    sev
    hint #93
    add x0, x0, #1
    sev
    hint #94
    add x0, x0, #1
    sev
    hint #95
    add x0, x0, #1
    sev
    hint #96
    add x0, x0, #1
    sev
    hint #97
    add x0, x0, #1
    sev
    hint #98
    add x0, x0, #1
    sev
    hint #99
    add x0, x0, #1
    sev
    hint #100
    add x0, x0, #1
    sev
    hint #101
    add x0, x0, #1
    sev
    hint #102
    add x0, x0, #1
    sev
    hint #103
    add x0, x0, #1
    sev
    hint #104
    add x0, x0, #1
    sev
    hint #105
    add x0, x0, #1
    sev
    hint #106
    add x0, x0, #1
    sev
    hint #107
    add x0, x0, #1
    sev
    hint #108
    add x0, x0, #1
    sev
    hint #109
    add x0, x0, #1
    sev
    hint #110
    add x0, x0, #1
    sev
    hint #111
    add x0, x0, #1
    sev
    hint #112
    add x0, x0, #1
    sev
    hint #113
    add x0, x0, #1
    sev
    hint #114
    add x0, x0, #1
    sev
    hint #115
    add x0, x0, #1
    sev
    hint #116
    add x0, x0, #1
    sev
    hint #117
    add x0, x0, #1
    sev
    hint #118
    add x0, x0, #1
    sev
    hint #119
    add x0, x0, #1
    sev
    hint #120
    add x0, x0, #1
    sev
    hint #121
    add x0, x0, #1
    sev
    hint #122
    add x0, x0, #1
    sev
    hint #123
    add x0, x0, #1
    sev
    hint #124
    add x0, x0, #1
    sev
    hint #125
    add x0, x0, #1
    sev
    hint #126
    add x0, x0, #1
    sev
    hint #127
    add x0, x0, #1
    bl print_x0
    mov x0, #0x18
    mov x1, #0
    hlt #0xf000
1:  b 1b

print_x0:
    mov x27, x0
    mov x28, x1
    adr x19, buf
    str x0, [x19]
    adr x20, hexbuf
    mov x21, #0
1:
    ldrb w22, [x19, x21]
    lsr w23, w22, #4
    and w22, w22, #0xf
    adr x24, hexdigits
    ldrb w23, [x24, w23, uxtw]
    add x25, x21, x21
    add x25, x20, x25
    strb w23, [x25]
    ldrb w22, [x24, w22, uxtw]
    strb w22, [x25, #1]
    add x21, x21, #1
    cmp x21, #8
    b.ne 1b
    mov x0, #4
    adr x1, hexbuf
    hlt #0xf000
    mov x0, #4
    adr x1, newline
    hlt #0xf000
    mov x0, x27
    mov x1, x28
    ret

    .section .data
hexdigits: .ascii "0123456789abcdef"
newline: .byte 0x0a
    .section .bss
    .balign 8
buf: .space 8
hexbuf: .space 24
