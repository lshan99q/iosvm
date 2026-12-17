#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# M1.32bk smoke: GICv2m MSI doorbell delivery parity between -accel tcg and xlt.
#
# The guest configures its GICv3 (group 1, SPI 0x4c/0x43 edge-triggered), reads
# MSI_TYPER, rings the gicv2m doorbell at 0x1fff0040 three times and takes the
# resulting IRQs at VBAR_EL1+0x280 (printing the ICC_IAR1_EL1 INTID), then masks
# SPI 0x4c and rings once more (must not be delivered).  Output must be:
#   XLT-MSI-BEGIN
#   XLT-MSI-TYPER=80400040
#   XLT-MSI-IRQ=000000000000004c
#   XLT-MSI-IRQ=0000000000000043
#   XLT-MSI-IRQ=000000000000004c
#   XLT-MSI-DONE count=0000000000000003
#
#   QEMU=/path/to/qemu-system-aarch64 ./run-msi-smoke.sh xlt
#   ./run-msi-smoke.sh tcg          # same payload on TCG, for parity
#
# Environment:
#   QEMU        qemu-system-aarch64 binary (default: the qemu 10.2.2 tree this work targets)
#   TIMEOUT     seconds before the run is declared hung (default 30)
#   VPHONE_TARGET_PAGE_BITS  forwarded to QEMU (e.g. 14 for the 16 KiB guest granule)
#   KEEP_TMP    1 to keep the scratch directory

set -euo pipefail

accel=${1:-xlt}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
qemu=${QEMU:-/data3/ios27/vphone-linux/qemu/build/qemu-system-aarch64}
timeout_s=${TIMEOUT:-30}

case "$accel" in
    xlt|tcg) ;;
    *) echo "run-msi-smoke.sh: unknown accelerator '$accel' (xlt|tcg)" >&2; exit 2 ;;
esac

tmp=$(mktemp -d /tmp/xlt-qemu-msi.XXXXXX)
cleanup() { [ "${KEEP_TMP:-0}" = 1 ] || rm -rf "$tmp"; }
trap cleanup EXIT

"$here/build-msi-irq.sh" "$tmp" >/dev/null
truncate -s 1M "$tmp/aux.bin"
truncate -s 1M "$tmp/root.bin"

log=$tmp/serial.log
set +e
timeout "$timeout_s" "$qemu" \
    -M vresearch101 \
    -accel "$accel" \
    -bios "$tmp/msi-irq.bin" \
    -drive if=pflash,format=raw,file="$tmp/aux.bin" \
    -drive if=pflash,format=raw,file="$tmp/root.bin" \
    -m 1024 -display none -serial stdio -monitor none \
    >"$log" 2>&1
rc=$?
set -e

cat "$log"
if [ $rc -ne 0 ]; then
    echo "run-msi-smoke.sh: $accel exited $rc (timeout ${timeout_s}s)" >&2
    exit 1
fi
expected='XLT-MSI-BEGIN
XLT-MSI-TYPER=0000000080400040
XLT-MSI-IRQ=000000000000004c
XLT-MSI-IRQ=0000000000000043
XLT-MSI-IRQ=000000000000004c
XLT-MSI-DONE count=0000000000000003'
got=$(grep -E '^XLT-MSI' "$log" || true)
if [ "$got" != "$expected" ]; then
    echo "run-msi-smoke.sh: $accel output mismatch" >&2
    printf 'expected:\n%s\n\ngot:\n%s\n' "$expected" "$got" >&2
    exit 1
fi
echo "run-msi-smoke.sh: $accel delivered 3 gicv2m MSI IRQs (INTID 0x4c/0x43) and and masked the 4th (exit 0)"
