#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build the F1 (high-half / bad-PA) mmio-guard fixture for aarch64-unknown-elf.
#
#   build.sh [OUT]             build the oracle ELF (default build/fixtures/p2/mmio_guard.elf)
#   MMIO_GUARD_PROBE=1 build.sh [OUT]
#                              probe build: dump raw device registers, no verdict lines
#   MMIO_GUARD_EXTENDED=1 build.sh [OUT]
#                              extended build: adds the CPU1 GICR case (see mmio_guard.c)
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../../../.." && pwd)"
out="${1:-$repo/build/fixtures/p2/mmio_guard.elf}"
mkdir -p "$(dirname "$out")"

extra=()
if [ -n "${MMIO_GUARD_PROBE:-}" ]; then
    extra+=(-DMMIO_GUARD_PROBE)
fi
if [ -n "${MMIO_GUARD_EXTENDED:-}" ]; then
    extra+=(-DMMIO_GUARD_EXTENDED)
fi

clang --target=aarch64-unknown-elf -O2 -ffreestanding -nostdlib -fno-pic \
    -fno-stack-protector -mgeneral-regs-only -mno-outline-atomics \
    -fno-asynchronous-unwind-tables -fuse-ld=lld \
    "${extra[@]}" \
    -Wl,-T,"$here/link.ld" -Wl,--build-id=none \
    "$here/start.S" "$here/mmio_guard.c" -o "$out"

echo "$out"
sha256sum "$out"
