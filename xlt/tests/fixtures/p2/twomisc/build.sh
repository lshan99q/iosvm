#!/usr/bin/env bash
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../../../.." && pwd)"
out="${1:-$repo/build/fixtures/p2/twomisc.elf}"
mkdir -p "$(dirname "$out")"
clang --target=aarch64-unknown-elf -c "$here/start.S" -o "$(dirname "$out")/twomisc.o" -fno-pic
ld.lld -flavor gnu -T "$here/link.ld" -o "$out" "$(dirname "$out")/twomisc.o"
echo "$out"
