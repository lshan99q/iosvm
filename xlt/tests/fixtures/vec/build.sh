#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
mkdir -p "$repo/xlt/build/fixtures/vec"
clang --target=aarch64-unknown-elf -O2 -ffreestanding -nostdlib -fno-pic \
    -march=armv8-a+fp -mno-outline-atomics -fuse-ld=lld -Wl,-T,"$here/link.ld" \
    "$here/simd.S" -o "$repo/xlt/build/fixtures/vec/simd.elf"
