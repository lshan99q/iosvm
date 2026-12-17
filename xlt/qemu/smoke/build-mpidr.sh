#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Build the M1.32bf MPIDR smoke images (LLVM AArch64 tools).
#
# Produces:
#   mpidr-ap.bin      AP payload at VR_FIRMWARE (0x100000): CPU0 + CPU_ON CPU1
#   mpidr-sep.bin     SEP payload at SEP_ROM_BASE (0x2000000)
#   mpidr-sep-ap.bin  AP payload at VR_FIRMWARE for the SEP run (waits + powers off)
#
# Usage: ./build-mpidr.sh [output-dir]     (default: this directory)

set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
out=${1:-$here}
asm=${LLVM_MC:-llvm-mc-18}
ld=${LD_LLD:-ld.lld-18}
objcopy=${LLVM_OBJCOPY:-llvm-objcopy-18}

build_one() {
    local src=$1 base=$2 entry=$3
    "$asm" -triple=aarch64 -filetype=obj -o "$out/$base.o" "$here/$src"
    "$ld" -Ttext="$entry" --oformat=elf64-littleaarch64 -o "$out/$base.elf" "$out/$base.o"
    "$objcopy" -O binary "$out/$base.elf" "$out/$base.bin"
    printf 'built %s (%s bytes, entry %s)\n' "$out/$base.bin" \
        "$(stat -c %s "$out/$base.bin")" "$entry"
}

build_one mpidr-ap.S mpidr-ap 0x100000
build_one mpidr-sep.S mpidr-sep 0x2000000
build_one mpidr-sep-ap.S mpidr-sep-ap 0x100000
