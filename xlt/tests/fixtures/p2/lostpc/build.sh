#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build the ENGINE_LOST_PC regression fixture (lost successor / requested stop).
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../../../.." && pwd)"
out="${1:-$repo/build/fixtures/p2/lostpc.elf}"
mkdir -p "$(dirname "$out")"
clang --target=aarch64-unknown-elf -O2 -ffreestanding -nostdlib -fno-pic \
    -mgeneral-regs-only -mno-outline-atomics -fuse-ld=lld \
    -Wl,-T,"$here/link.ld" "$here/start.S" -o "$out"
echo "built $out"
