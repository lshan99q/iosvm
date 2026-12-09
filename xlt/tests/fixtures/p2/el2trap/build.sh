#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -e
cd "$(dirname "$0")/../../../../.."
mkdir -p xlt/build/fixtures/p2
clang-18 --target=aarch64-unknown-elf -O2 -ffreestanding -nostdlib -fno-pic -mgeneral-regs-only -mno-outline-atomics -fuse-ld=lld -Wl,-T,xlt/tests/fixtures/p2/el2trap/link.ld xlt/tests/fixtures/p2/el2trap/start.S xlt/tests/fixtures/p2/el2trap/main.c -o xlt/build/fixtures/p2/el2trap.elf
