#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Build the M1.3 freestanding QEMU/xlt smoke image.
#
# The payload is plain AArch64 EL1 code linked at VR_FIRMWARE (0x00100000, the address
# hw/vmapple/vresearch101.c resets cpu0 to). It programs the PL011 at 0x20010000, prints a
# banner plus CNTVCT_EL0/CNTFRQ_EL0, and powers the machine off through the HVC PSCI conduit.
#
# Usage: ./build.sh [output-dir]     (default: this directory)

set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
out=${1:-$here}
asm=${LLVM_MC:-llvm-mc-18}
ld=${LD_LLD:-ld.lld-18}
objcopy=${LLVM_OBJCOPY:-llvm-objcopy-18}
entry=0x100000

"$asm" -triple=aarch64 -filetype=obj -o "$out/payload.o" "$here/payload.S"
"$ld" -Ttext="$entry" --oformat=elf64-littleaarch64 -o "$out/payload.elf" "$out/payload.o"
"$objcopy" -O binary "$out/payload.elf" "$out/payload.bin"

printf 'built %s (%s bytes, entry %s)\n' "$out/payload.bin" \
    "$(stat -c %s "$out/payload.bin")" "$entry"
