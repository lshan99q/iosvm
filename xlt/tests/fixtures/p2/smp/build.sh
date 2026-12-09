#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
out="$repo/build/fixtures/p2"
mkdir -p "$out"
flags=(--target=aarch64-unknown-elf -O2 -ffreestanding -nostdlib -fno-pic
       -mgeneral-regs-only -mno-outline-atomics -fuse-ld=lld
       -Wl,-T,"$here/link.ld" -Wl,-e,_start)
clang "${flags[@]}" "$here/start.S" -o "$out/smp-smoke.elf"
clang "${flags[@]}" "$here/ticket.S" -o "$out/smp-ticket.elf"
echo "$out/smp-smoke.elf"
echo "$out/smp-ticket.elf"
