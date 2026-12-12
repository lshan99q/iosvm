#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# M1.4 smoke: prove the machine routes QEMU's GIC IRQ output to the accelerator sink.
#
# The guest enables its GICv3 redistributor + CPU interface, sends itself SGI 1, unmasks
# IRQ and waits for the handler.  On success it prints XLT-GIC-IRQ-OK and issues PSCI
# SYSTEM_OFF, so QEMU must also exit 0 (this exercises the shutdown path with a line that
# was pending when the guest powered off).
#
#   QEMU=/path/to/qemu-system-aarch64 ./run-irq-smoke.sh xlt
#   ./run-irq-smoke.sh tcg          # same payload on TCG, for parity
#
# Environment:
#   QEMU        qemu-system-aarch64 binary (default: the qemu 10.2.2 tree this work targets)
#   TIMEOUT     seconds before the run is declared hung (default 30)
#   VPHONE_TARGET_PAGE_BITS  forwarded to QEMU (e.g. 14 for the 16 KiB guest granule)
#   KEEP_TMP    1 to keep the scratch directory
#
# Exit status: 0 if the IRQ handler ran and QEMU exited 0, 1 on mismatch, 2 on setup errors.

set -euo pipefail

accel=${1:-xlt}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
qemu=${QEMU:-/data3/ios27/vphone-linux/qemu/build/qemu-system-aarch64}
timeout_s=${TIMEOUT:-30}

case "$accel" in
    xlt|tcg) ;;
    *) echo "run-irq-smoke.sh: unknown accelerator '$accel' (xlt|tcg)" >&2; exit 2 ;;
esac

tmp=$(mktemp -d /tmp/xlt-qemu-irq.XXXXXX)
cleanup() { [ "${KEEP_TMP:-0}" = 1 ] || rm -rf "$tmp"; }
trap cleanup EXIT

"$here/build-gic-irq.sh" "$tmp" >/dev/null
truncate -s 1M "$tmp/aux.bin"
truncate -s 1M "$tmp/root.bin"

log=$tmp/serial.log
set +e
timeout "$timeout_s" "$qemu" \
    -M vresearch101 \
    -accel "$accel" \
    -bios "$tmp/gic-irq.bin" \
    -drive if=pflash,format=raw,file="$tmp/aux.bin" \
    -drive if=pflash,format=raw,file="$tmp/root.bin" \
    -m 1024 -display none -serial stdio -monitor none \
    >"$log" 2>&1
rc=$?
set -e

cat "$log"
if [ $rc -ne 0 ]; then
    echo "run-irq-smoke.sh: $accel exited $rc (timeout ${timeout_s}s)" >&2
    exit 1
fi
if ! grep -q 'XLT-GIC-IRQ-OK' "$log"; then
    echo "run-irq-smoke.sh: $accel did not take the injected IRQ" >&2
    exit 1
fi
echo "run-irq-smoke.sh: $accel took the GIC IRQ and powered off (exit 0)"
