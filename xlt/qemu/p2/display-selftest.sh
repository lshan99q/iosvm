#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# P2.5 display self-test: boot EDK2 alone under -M xlt and prove that the
# firmware's ramfb driver owns the console, i.e. that a QMP screendump returns
# a guest-programmed frame instead of the 640x480 placeholder.
#
# This is deliberately not a payload boot: no 12 GiB RAM image, no ESP and no
# Apple payload are needed.  EDK2 runs QemuRamfbDxe early enough that the
# TianoCore logo / boot manager is already on the ramfb surface, which is the
# same path the payload's loader uses for the boot framebuffer.
#
# usage: display-selftest.sh [--qemu PATH] [--efi FD] [--vars FD]
#                            [--no-device-ramfb] [--out DIR] [--timeout SEC]
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
assets="${P25_BOOT_ASSETS:-/home/lshan/xlt/p2-fixtures/boot}"
qemu="${P25_QEMU_XLT:-/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64}"
efi="$assets/images/efi64.fd"
vars="$assets/images/vars-base.fd"
out_dir=""
timeout_s=240
with_device=1

while [ "$#" -gt 0 ]; do
    case "$1" in
        --qemu) qemu="$2"; shift 2 ;;
        --efi) efi="$2"; shift 2 ;;
        --vars) vars="$2"; shift 2 ;;
        --no-device-ramfb) with_device=0; shift ;;
        --out) out_dir="$2"; shift 2 ;;
        --timeout) timeout_s="$2"; shift 2 ;;
        -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
        *) echo "display-selftest.sh: unknown argument: $1" >&2; exit 2 ;;
    esac
done

[ -x "$qemu" ] || { echo "display-selftest.sh: no QEMU: $qemu" >&2; exit 2; }
[ -f "$efi" ] || { echo "display-selftest.sh: no firmware: $efi" >&2; exit 2; }
[ -f "$vars" ] || { echo "display-selftest.sh: no vars seed: $vars" >&2; exit 2; }

if [ -n "$out_dir" ]; then
    mkdir -p "$out_dir"
else
    out_dir="$(mktemp -d /tmp/xlt-p25-display.XXXXXX)"
fi
out_dir="$(cd "$out_dir" && pwd)"

serial="$out_dir/serial.log"
qmp="$out_dir/qmp.sock"
vars_run="$out_dir/vars.fd"
shot="$out_dir/shot.png"
cp "$vars" "$vars_run"
rm -f "$serial" "$qmp" "$shot"

dev_ramfb=()
[ "$with_device" -eq 1 ] && dev_ramfb=(-device ramfb)

qemu_cmd=(
    "$qemu" -M xlt -accel xlt -m 1G -smp 1
    -display none -no-reboot
    -drive "if=pflash,format=raw,readonly=on,file=$efi"
    -drive "if=pflash,format=raw,file=$vars_run"
    -serial "file:$serial" -monitor none
    -qmp "unix:$qmp,server=on,wait=off"
    "${dev_ramfb[@]}"
)
printf 'display-selftest.sh: %s\n' "${qemu_cmd[*]}" >&2

timeout "$timeout_s" "${qemu_cmd[@]}" >"$out_dir/qemu.out" 2>&1 &
qemu_pid=$!
cleanup() {
    kill "$qemu_pid" 2>/dev/null || true
    wait "$qemu_pid" 2>/dev/null || true
}
trap cleanup EXIT

python3 - "$qmp" "$shot" <<'PY'
import json
import os
import socket
import struct
import sys
import time
import zlib

qmp_path, shot_path = sys.argv[1], sys.argv[2]


def connect():
    deadline = time.time() + 120
    while time.time() < deadline:
        if os.path.exists(qmp_path):
            s = socket.socket(socket.AF_UNIX)
            s.settimeout(30)
            try:
                s.connect(qmp_path)
            except OSError:
                s.close()
                time.sleep(0.2)
                continue
            f = s.makefile("rwb", buffering=0)
            f.readline()                       # greeting
            f.write(b'{"execute": "qmp_capabilities"}\n')
            f.readline()
            return f
        time.sleep(0.2)
    raise SystemExit("display-selftest: QMP socket never appeared")


stream = connect()


def cmd(obj):
    stream.write(json.dumps(obj).encode() + b"\n")
    while True:
        line = stream.readline()
        if not line:
            raise SystemExit("display-selftest: QMP closed")
        reply = json.loads(line)
        if "return" in reply or "error" in reply:
            return reply


def stats(path):
    data = open(path, "rb").read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        return None
    w, h = struct.unpack(">II", data[16:24])
    colortype = data[25]
    pos, idat = 8, b""
    while pos < len(data):
        ln = struct.unpack(">I", data[pos:pos + 4])[0]
        if data[pos + 4:pos + 8] == b"IDAT":
            idat += data[pos + 8:pos + 8 + ln]
        pos += 12 + ln
    raw = zlib.decompress(idat)
    bpp = 4 if colortype == 6 else 3
    stride = w * bpp
    prev = bytearray(stride)
    lit, p = 0, 0
    for _ in range(h):
        ft = raw[p]; p += 1
        line = bytearray(raw[p:p + stride]); p += stride
        if ft == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 0xFF
        elif ft == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif ft == 3:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ft == 4:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 0xFF
        for x in range(w):
            o = x * bpp
            if line[o] | line[o + 1] | line[o + 2]:
                lit += 1
        prev = line
    return w, h, lit, w * h


deadline = time.time() + 210
surface = "none"
while time.time() < deadline:
    reply = cmd({"execute": "screendump",
                 "arguments": {"filename": shot_path, "format": "png"}})
    if "error" in reply:
        print("display-selftest: screendump: %s" %
              reply["error"].get("desc", reply["error"]), flush=True)
        time.sleep(5)
        continue
    time.sleep(1.0)
    if not os.path.exists(shot_path):
        time.sleep(2)
        continue
    st = stats(shot_path)
    if st is None:
        time.sleep(2)
        continue
    w, h, lit, total = st
    surface = "%dx%d" % (w, h)
    print("display-selftest: frame %dx%d lit=%d (%.3f%%)" %
          (w, h, lit, 100.0 * lit / total), flush=True)
    if w >= 800 and h >= 600 and lit / total >= 0.01:
        print("display-selftest: PASS (guest owns an %dx%d ramfb surface)" %
              (w, h), flush=True)
        raise SystemExit(0)
    time.sleep(5)

print("display-selftest: FAIL (surface %s; QemuRamfbDxe never programmed "
      "etc/ramfb)" % surface, flush=True)
raise SystemExit(1)
PY
