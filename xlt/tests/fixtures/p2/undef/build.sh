#!/bin/bash
set -e
here=$(cd "$(dirname "$0")" && pwd)
repo=${XLT_REPO:-/home/lshan/iosvm&o}
out=${1:-$repo/build/fixtures/p2/undef.elf}
mkdir -p "$(dirname "$out")"
clang --target=aarch64-unknown-elf -c "$here/start.S" -o /tmp/undef.o -fno-pic -march=armv8.2-a
ld.lld -flavor gnu -T "$here/link.ld" -o "$out" /tmp/undef.o
echo "$out"
