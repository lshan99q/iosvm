#!/usr/bin/env bash
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../../../.." && pwd)"
out="${1:-$repo/build/fixtures/p2/vecimm.elf}"
mkdir -p "$(dirname "$out")"
clang --target=aarch64-unknown-elf -march=armv8.2-a+fp16 -c "$here/start.S" -o "$(dirname "$out")/vecimm.o" -fno-pic
ld.lld -flavor gnu -T "$here/link.ld" -o "$out" "$(dirname "$out")/vecimm.o"
echo "$out"
