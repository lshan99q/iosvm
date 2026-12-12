#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# M1.3 smoke: boot the freestanding payload on vresearch101 through a chosen accelerator and
# check that the guest reaches its milestone (UART banner + PSCI SYSTEM_OFF, QEMU exit 0).
#
#   QEMU=/path/to/qemu-system-aarch64 ./run-smoke.sh xlt
#   ./run-smoke.sh tcg          # same payload on TCG, for parity
#
# Environment:
#   QEMU        qemu-system-aarch64 binary (default: the qemu 10.2.2 tree this work targets)
#   TIMEOUT     seconds before the run is declared hung (default 30)
#   KEEP_TMP    1 to keep the scratch directory
#
# Exit status: 0 if the banner appears and QEMU exits 0, 1 on mismatch, 2 on setup errors.

set -euo pipefail

accel=${1:-xlt}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
qemu=${QEMU:-/data3/ios27/vphone-linux/qemu/build/qemu-system-aarch64}
timeout_s=${TIMEOUT:-30}

case "$accel" in
    xlt|tcg) ;;
    *) echo "run-smoke.sh: unknown accelerator '$accel' (xlt|tcg)" >&2; exit 2 ;;
esac

tmp=$(mktemp -d /tmp/xlt-qemu-smoke.XXXXXX)
cleanup() { [ "${KEEP_TMP:-0}" = 1 ] || rm -rf "$tmp"; }
trap cleanup EXIT

"$here/build.sh" "$tmp" >/dev/null
truncate -s 1M "$tmp/aux.bin"
truncate -s 1M "$tmp/root.bin"

log=$tmp/serial.log
set +e
timeout "$timeout_s" "$qemu" \
    -M vresearch101 \
    -accel "$accel" \
    -bios "$tmp/payload.bin" \
    -drive if=pflash,format=raw,file="$tmp/aux.bin" \
    -drive if=pflash,format=raw,file="$tmp/root.bin" \
    -m 1024 -display none -serial stdio -monitor none \
    >"$log" 2>&1
rc=$?
set -e

cat "$log"
if [ $rc -ne 0 ]; then
    echo "run-smoke.sh: $accel exited $rc (timeout $timeout_s s)" >&2
    exit 1
fi
if ! grep -q 'XLT-QEMU-BOOT-OK' "$log"; then
    echo "run-smoke.sh: $accel did not reach the UART banner" >&2
    exit 1
fi
if [ "$accel" = xlt ] && ! grep -q 'PSCI SYSTEM_OFF' "$log"; then
    # The xlt accelerator services the HVC PSCI conduit itself and logs the call; TCG's
    # generic PSCI is silent, so only the xlt side is required to show it.
    echo "run-smoke.sh: xlt did not reach PSCI SYSTEM_OFF" >&2
    exit 1
fi
echo "run-smoke.sh: $accel reached the milestone (banner, power-off, exit 0)"
