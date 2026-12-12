#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# M1.5f smoke: prove the guest's own generic timer reaches the accelerator as an IRQ.
#
# The guest arms CNTV_TVAL/CNTV_CTL (EL1 virtual timer).  QEMU's ARM generic timer fires,
# asserts PPI 27 on the redistributor (`gicv3_redist_set_irq ... interrupt 27 level changed
# to 1`), the GIC forwards it to the accelerator's line sink, and the engine enters the
# VBAR_EL1+0x280 IRQ vector.  Nothing injects an interrupt from the host side, so a pass
# means the CNTVCT/CNTV_* delegation and QEMU's timer state share one clock domain.
#
#   QEMU=/path/to/qemu-system-aarch64 ./run-tick-smoke.sh xlt
#   ./run-tick-smoke.sh tcg          # same payload on TCG, for parity
#
# Environment: QEMU, TIMEOUT (default 30), VPHONE_TARGET_PAGE_BITS, KEEP_TMP.
# Exit status: 0 pass, 1 mismatch, 2 setup error.

set -euo pipefail

accel=${1:-xlt}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
qemu=${QEMU:-/data3/ios27/vphone-linux/qemu/build/qemu-system-aarch64}
timeout_s=${TIMEOUT:-30}

case "$accel" in
    xlt|tcg) ;;
    *) echo "run-tick-smoke.sh: unknown accelerator '$accel' (xlt|tcg)" >&2; exit 2 ;;
esac

tmp=$(mktemp -d /tmp/xlt-qemu-gt.XXXXXX)
cleanup() { [ "${KEEP_TMP:-0}" = 1 ] || rm -rf "$tmp"; }
trap cleanup EXIT

"$here/build-tick.sh" "$tmp" >/dev/null
truncate -s 1M "$tmp/aux.bin"
truncate -s 1M "$tmp/root.bin"

log=$tmp/serial.log
set +e
timeout "$timeout_s" "$qemu" \
    -M vresearch101 \
    -accel "$accel" \
    -bios "$tmp/tick.bin" \
    -drive if=pflash,format=raw,file="$tmp/aux.bin" \
    -drive if=pflash,format=raw,file="$tmp/root.bin" \
    -m 1024 -display none -serial stdio -monitor none \
    -trace gicv3_redist_set_irq \
    >"$log" 2>&1
rc=$?
set -e

cat "$log"
if [ $rc -ne 0 ]; then
    echo "run-tick-smoke.sh: $accel exited $rc (timeout ${timeout_s}s)" >&2
    exit 1
fi
if ! grep -q 'XLT-TICK' "$log"; then
    echo "run-tick-smoke.sh: $accel did not take the timer IRQ" >&2
    exit 1
fi
if ! grep -q 'interrupt 27 level changed to 1' "$log"; then
    echo "run-tick-smoke.sh: $accel never asserted PPI 27" >&2
    exit 1
fi
echo "run-tick-smoke.sh: $accel took the guest timer IRQ (PPI 27) and powered off (exit 0)"
