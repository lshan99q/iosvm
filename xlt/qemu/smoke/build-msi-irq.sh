#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Build the M1.32bk GICv2m MSI doorbell smoke image.
#
# Unlike payload.S (assembled by an LLVM toolchain in build.sh), this one only needs the
# GNU AArch64 cross binutils, which is what the CI hosts have installed.
#
# Usage: ./build-msi-irq.sh [output-dir]     (default: this directory)

set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
out=${1:-$here}
cc=${CROSS_CC:-aarch64-linux-gnu-gcc}
ld=${CROSS_LD:-aarch64-linux-gnu-ld}
objcopy=${CROSS_OBJCOPY:-aarch64-linux-gnu-objcopy}
entry=0x100000

for tool in "$cc" "$ld" "$objcopy"; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "build-msi-irq.sh: $tool not found (set CROSS_CC/CROSS_LD/CROSS_OBJCOPY)" >&2
        exit 2
    fi
done

"$cc" -c -o "$out/msi-irq.o" "$here/msi-irq.S"
"$ld" -Ttext="$entry" --oformat=elf64-littleaarch64 -o "$out/msi-irq.elf" "$out/msi-irq.o"
"$objcopy" -O binary "$out/msi-irq.elf" "$out/msi-irq.bin"

printf 'built %s (%s bytes, entry %s)\n' "$out/msi-irq.bin" \
    "$(stat -c %s "$out/msi-irq.bin")" "$entry"
