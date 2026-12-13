#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Build the M1.24 UNDEF smoke image (GNU AArch64 binutils only).
#
# Usage: ./build-undef.sh [output-dir]     (default: this directory)

set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
out=${1:-$here}
cc=${CROSS_CC:-aarch64-linux-gnu-gcc}
ld=${CROSS_LD:-aarch64-linux-gnu-ld}
objcopy=${CROSS_OBJCOPY:-aarch64-linux-gnu-objcopy}
entry=0x100000

for tool in "$cc" "$ld" "$objcopy"; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "build-undef.sh: $tool not found (set CROSS_CC/CROSS_LD/CROSS_OBJCOPY)" >&2
        exit 2
    fi
done

"$cc" -c -o "$out/undef.o" "$here/undef.S"
"$ld" -Ttext="$entry" --oformat=elf64-littleaarch64 -o "$out/undef.elf" "$out/undef.o"
"$objcopy" -O binary "$out/undef.elf" "$out/undef.bin"

printf 'built %s (%s bytes, entry %s)\n' "$out/undef.bin" \
    "$(stat -c %s "$out/undef.bin")" "$entry"
