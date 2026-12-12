#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build the P2 AT/PAR_EL1 fixture for aarch64-unknown-elf.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../../../.." && pwd)"
out="${1:-$repo/build/fixtures/p2/pan.elf}"
mkdir -p "$(dirname "$out")"

clang --target=aarch64-unknown-elf -march=armv8.2-a -O2 -ffreestanding -nostdlib -fno-pic \
    -fno-stack-protector -mgeneral-regs-only -mno-outline-atomics \
    -fno-asynchronous-unwind-tables -fuse-ld=lld \
    -Wl,-T,"$here/link.ld" -Wl,--build-id=none \
    "$here/start.S" "$here/pan.c" -o "$out"

echo "$out"
