#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build the P2 CASP fixtures (aligned semantics + alignment-fault probe).
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
repo="$(cd "$here/../../../.." && pwd)"
outdir="${1:-$repo/build/fixtures/p2}"
mkdir -p "$outdir"

common=(
    --target=aarch64-unknown-elf -march=armv8.2-a -O2 -ffreestanding -nostdlib -fno-pic
    -fno-stack-protector -mgeneral-regs-only -mno-outline-atomics
    -fno-asynchronous-unwind-tables -fuse-ld=lld
    -Wl,-T,"$here/link.ld" -Wl,--build-id=none
    "$here/start.S" "$here/helpers.S"
)

clang "${common[@]}" "$here/casp.c" -o "$outdir/casp.elf"
clang "${common[@]}" "$here/casp_align.c" -o "$outdir/casp-align.elf"
echo "$outdir"
