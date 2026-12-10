/* SPDX-License-Identifier: MIT */
ENTRY(_start)
SECTIONS {
  . = 0x40080000;
  .text : { *(.text.start) *(.text*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  .bss : { *(.bss*) }
  . = ALIGN(16);
  __stack_top = 0x40180000;
}
