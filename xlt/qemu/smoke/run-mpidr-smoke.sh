#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# M1.32bf smoke: MPIDR_EL1 must report the machine's mp-affinity, not the vCPU
# index, under the xlt accelerator (same values as TCG).
#
#   1. AP run (default single AP): CPU0 prints XLT-CPU0-MPIDR=0000000080000000, CPU_ON starts
#      CPU1 which prints XLT-AP1-MPIDR=0000000080000001, then SYSTEM_OFF.
#   2. SEP run (-smp 2,maxcpus=3,sep-rom=mpidr-sep.bin): the SEP core (vCPU index 2,
#      mp-affinity 0) prints XLT-SEP-MPIDR=0000000080000000; the AP payload waits
#      for it and powers off.
#
#   QEMU=/path/to/qemu-system-aarch64 ./run-mpidr-smoke.sh xlt
#   ./run-mpidr-smoke.sh tcg          # reference behaviour
#
# Environment:
#   QEMU        qemu-system-aarch64 binary (default: the shared qemu 10.2.2 tree)
#   TIMEOUT     seconds before the run is declared hung (default 30)
#
# Exit status: 0 if both runs reached the expected MPIDR lines and exited 0.

set -euo pipefail

accel=${1:-xlt}
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
qemu=${QEMU:-/data3/ios27/vphone-linux/qemu/build/qemu-system-aarch64}
timeout_s=${TIMEOUT:-30}

case "$accel" in
    xlt|tcg) ;;
    *) echo "run-mpidr-smoke.sh: unknown accelerator '$accel' (xlt|tcg)" >&2; exit 2 ;;
esac

tmp=$(mktemp -d /tmp/xlt-qemu-mpidr.XXXXXX)
cleanup() { [ "${KEEP_TMP:-0}" = 1 ] || rm -rf "$tmp"; }
trap cleanup EXIT

"$here/build-mpidr.sh" "$tmp" >/dev/null
truncate -s 1M "$tmp/aux.bin"
truncate -s 1M "$tmp/root.bin"

# --- 1. AP run: CPU0 + PSCI CPU_ON CPU1 ---
serial=$tmp/serial-ap.log
set +e
timeout "$timeout_s" "$qemu" \
    -M vresearch101 \
    -accel "$accel" \
    -bios "$tmp/mpidr-ap.bin" \
    -drive if=pflash,format=raw,file="$tmp/aux.bin" \
    -drive if=pflash,format=raw,file="$tmp/root.bin" \
    -m 1024 -display none -serial "file:$serial" -monitor none \
    >"$tmp/ap.log" 2>&1
rc=$?
set -e
cat "$serial"
if [ $rc -ne 0 ]; then
    echo "run-mpidr-smoke.sh: AP run on $accel exited $rc" >&2
    exit 1
fi
for want in 'XLT-CPU0-MPIDR=0000000080000000' 'XLT-AP1-MPIDR=0000000080000001' \
            'XLT-CPUON-RET=0000000000000000'; do
    if ! grep -q "$want" "$serial"; then
        echo "run-mpidr-smoke.sh: AP run on $accel missing '$want'" >&2
        exit 1
    fi
done

# --- 2. SEP run: the SEP core (index 2, mp-affinity 0) prints its own MPIDR ---
serial=$tmp/serial-sep.log
set +e
timeout "$timeout_s" "$qemu" \
    -M "vresearch101,sep-rom=$tmp/mpidr-sep.bin" \
    -accel "$accel" \
    -smp 2,maxcpus=3 \
    -bios "$tmp/mpidr-sep-ap.bin" \
    -drive if=pflash,format=raw,file="$tmp/aux.bin" \
    -drive if=pflash,format=raw,file="$tmp/root.bin" \
    -m 1024 -display none -serial "file:$serial" -monitor none \
    >"$tmp/sep.log" 2>&1
rc=$?
set -e
cat "$serial"
if [ $rc -ne 0 ]; then
    echo "run-mpidr-smoke.sh: SEP run on $accel exited $rc" >&2
    exit 1
fi
if ! grep -q 'XLT-SEP-MPIDR=0000000080000000' "$serial"; then
    echo "run-mpidr-smoke.sh: SEP run on $accel missing XLT-SEP-MPIDR=0000000080000000" >&2
    exit 1
fi

echo "run-mpidr-smoke.sh: $accel MPIDR OK (AP0=0x80000000, AP1=0x80000001, SEP=0x80000000)"
