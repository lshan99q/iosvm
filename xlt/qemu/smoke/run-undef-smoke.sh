#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# M1.24 smoke: delegated MRS/MSR that QEMU would reject must take UNDEF (EC=0) under
# the xlt accelerator, with ELR_EL1 pointing at the trapping instruction.  The guest
# probes SCTLR_EL2/HCR_EL2 from EL1, an unallocated encoding, an SCTLR_EL1 control
# (must not trap), and SCTLR_EL1 from EL0; on success it prints XLT-UNDEF-OK and
# powers off, so QEMU must exit 0.
#
#   QEMU=/path/to/qemu-system-aarch64 ./run-undef-smoke.sh xlt
#   ./run-undef-smoke.sh tcg          # same payload on TCG, the reference behaviour
#
# Environment:
#   QEMU        qemu-system-aarch64 binary (default: the shared qemu 10.2.2 tree)
#   TIMEOUT     seconds before the run is declared hung (default 30)
#
# Exit status: 0 if every probe trapped as TCG does and QEMU exited 0, 1 on mismatch,
# 2 on setup errors.

set -euo pipefail

accel=${1:-xlt}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
qemu=${QEMU:-/data3/ios27/vphone-linux/qemu/build/qemu-system-aarch64}
timeout_s=${TIMEOUT:-30}

case "$accel" in
    xlt|tcg) ;;
    *) echo "run-undef-smoke.sh: unknown accelerator '$accel' (xlt|tcg)" >&2; exit 2 ;;
esac

tmp=$(mktemp -d /tmp/xlt-qemu-undef.XXXXXX)
cleanup() { [ "${KEEP_TMP:-0}" = 1 ] || rm -rf "$tmp"; }
trap cleanup EXIT

"$here/build-undef.sh" "$tmp" >/dev/null
truncate -s 1M "$tmp/aux.bin"
truncate -s 1M "$tmp/root.bin"

log=$tmp/serial.log
set +e
timeout "$timeout_s" "$qemu" \
    -M vresearch101 \
    -accel "$accel" \
    -bios "$tmp/undef.bin" \
    -drive if=pflash,format=raw,file="$tmp/aux.bin" \
    -drive if=pflash,format=raw,file="$tmp/root.bin" \
    -m 1024 -display none -serial stdio -monitor none \
    >"$log" 2>&1
rc=$?
set -e

cat "$log"
if [ $rc -ne 0 ]; then
    echo "run-undef-smoke.sh: $accel exited $rc (timeout ${timeout_s}s)" >&2
    exit 1
fi
if ! grep -q 'XLT-UNDEF-OK' "$log"; then
    echo "run-undef-smoke.sh: $accel did not take UNDEF as TCG does" >&2
    exit 1
fi
echo "run-undef-smoke.sh: $accel took UNDEF on every rejected probe (exit 0)"
