#!/usr/bin/env bash
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../../../.." && pwd)"
out="${1:-$repo/build/fixtures/p2/fpmin.elf}"
mkdir -p "$(dirname "$out")"
clang --target=aarch64-unknown-elf -c "$here/start.S" -o "$(dirname "$out")/fpmin.o" -fno-pic
ld.lld -flavor gnu -T "$here/link.ld" -o "$out" "$(dirname "$out")/fpmin.o"
echo "$out"
