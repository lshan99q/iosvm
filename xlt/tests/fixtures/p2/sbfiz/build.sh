#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build the SBFIZ insert-form regression fixture.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../../../.." && pwd)"
out="$repo/build/fixtures/p2"
mkdir -p "$out"
clang --target=aarch64-unknown-elf -O2 -ffreestanding -nostdlib -fno-pic \
    -mgeneral-regs-only -mno-outline-atomics -fuse-ld=lld \
    -Wl,-T,"$here/link.ld" "$here/start.S" -o "$out/sbfiz.elf"
echo "built $out/sbfiz.elf"
