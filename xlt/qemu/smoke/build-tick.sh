#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Build the M1.4 GIC IRQ smoke image.
#
# Unlike payload.S (assembled by an LLVM toolchain in build.sh), this one only needs the
# GNU AArch64 cross binutils, which is what the CI hosts have installed.
#
# Usage: ./build-tick.sh [output-dir]     (default: this directory)

set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
out=${1:-$here}
cc=${CROSS_CC:-aarch64-linux-gnu-gcc}
ld=${CROSS_LD:-aarch64-linux-gnu-ld}
objcopy=${CROSS_OBJCOPY:-aarch64-linux-gnu-objcopy}
entry=0x100000

for tool in "$cc" "$ld" "$objcopy"; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "build-tick.sh: $tool not found (set CROSS_CC/CROSS_LD/CROSS_OBJCOPY)" >&2
        exit 2
    fi
done

"$cc" -c -o "$out/tick.o" "$here/tick.S"
"$ld" -Ttext="$entry" --oformat=elf64-littleaarch64 -o "$out/tick.elf" "$out/tick.o"
"$objcopy" -O binary "$out/tick.elf" "$out/tick.bin"

printf 'built %s (%s bytes, entry %s)\n' "$out/tick.bin" \
    "$(stat -c %s "$out/tick.bin")" "$entry"
