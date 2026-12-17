#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# M1.32bo (t153) smoke: 512 WFI wake-ups from the guest's own EL1 virtual timer.
#
# The guest arms CNTV_TVAL with a 100 us period, unmasks IRQ and executes "wfi" in a
# loop.  Each wake-up must enter VBAR_EL1+0x280 with ICC_IAR1_EL1 == 27 (PPI 27) and
# be counted; the payload prints the count and bad-INTID count and powers off.
# This is the stress target for the accelerator's park path (see wfi-stress.S).
#
#   QEMU=/path/to/qemu-system-aarch64 ./run-wfi-stress.sh xlt
#   ./run-wfi-stress.sh tcg          # same payload on TCG, for parity
#
# Environment: QEMU, TIMEOUT (default 60), KEEP_TMP.  Exit 0 pass, 1 fail, 2 setup.

set -euo pipefail

accel=${1:-xlt}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
qemu=${QEMU:-/data3/ios27/vphone-linux/qemu/build/qemu-system-aarch64}
timeout_s=${TIMEOUT:-60}

case "$accel" in
    xlt|tcg) ;;
    *) echo "run-wfi-stress.sh: unknown accelerator '$accel' (xlt|tcg)" >&2; exit 2 ;;
esac

tmp=$(mktemp -d /tmp/xlt-qemu-wfi.XXXXXX)
cleanup() { [ "${KEEP_TMP:-0}" = 1 ] || rm -rf "$tmp"; }
trap cleanup EXIT

"$here/build-wfi-stress.sh" "$tmp" >/dev/null
truncate -s 1M "$tmp/aux.bin"
truncate -s 1M "$tmp/root.bin"

log=$tmp/serial.log
set +e
timeout "$timeout_s" "$qemu" \
    -M vresearch101 \
    -accel "$accel" \
    -bios "$tmp/wfi-stress.bin" \
    -drive if=pflash,format=raw,file="$tmp/aux.bin" \
    -drive if=pflash,format=raw,file="$tmp/root.bin" \
    -m 1024 -display none -serial stdio -monitor none \
    >"$log" 2>&1
rc=$?
set -e

cat "$log"
if [ $rc -ne 0 ]; then
    echo "run-wfi-stress.sh: $accel exited $rc (timeout ${timeout_s}s)" >&2
    exit 1
fi
if ! tr -d '\r' < "$log" | grep -q '^XLT-WFI-STRESS count=0x0000000000000200 bad=0x0000000000000000$'; then
    echo "run-wfi-stress.sh: $accel did not complete 512 WFI wake-ups (expected count=0x200 bad=0)" >&2
    exit 1
fi
if ! tr -d '\r' < "$log" | grep -q '^XLT-WFI-STRESS-OK$'; then
    echo "run-wfi-stress.sh: $accel missing XLT-WFI-STRESS-OK" >&2
    exit 1
fi
echo "run-wfi-stress.sh: $accel completed 512 PPI-27 WFI wake-ups and powered off (exit 0)"
