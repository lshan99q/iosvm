/* SPDX-License-Identifier: MIT
 * Linker script for freestanding KVM Ring-0 Monitor image loaded at HWMMU_MONITOR_VA_BASE.
 */
ENTRY(_start)

SECTIONS
{
    . = 0xffff810000000000;

    .text : {
        *(.text.start)
        *(.text .text.*)
    }

    .rodata : ALIGN(16) {
        *(.rodata .rodata.*)
        *(.got .got.*)
    }

    .data : ALIGN(16) {
        *(.data .data.*)
    }

    .bss : ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.*)
        *(COMMON)
        . = ALIGN(4096);
        __bss_end = .;
    }

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note*)
        *(.comment*)
    }
}
