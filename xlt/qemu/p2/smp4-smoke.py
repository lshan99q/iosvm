#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Boot EDK2 on -M xlt with -smp N and require a real 800x600 ramfb console.

The P2.5 display parity gate needs more than "the machine did not crash": the
firmware has to start its secondary CPUs through PSCI, bring up the GIC
redistributor frames, program ramfb and actually draw on the 800x600 surface.
This smoke test boots the firmware shell on a fresh vars copy, polls QMP
screendump, and passes only when the guest surface reaches 800x600 *with
content* (more than one distinct pixel row), which is what the TianoCore splash
and the shell produce and what the 640x480 placeholder never does.

Usage:
    smp4-smoke.py [--qemu QEMU] [--assets DIR] [--cpus N] [--timeout SECONDS]
                  [--out DIR]

Exit: 0 display parity reached, 1 booted but no content at 800x600,
      2 usage or missing input.
"""
import argparse
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import zlib


def die(msg):
    print("smp4-smoke: " + msg, file=sys.stderr)
    sys.exit(2)


def png_shape(path):
    """Return (w, h, distinct rows) for a PNG screendump, or None."""
    try:
        data = open(path, "rb").read()
    except OSError:
        return None
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        return None
    w, h = int.from_bytes(data[16:20], "big"), int.from_bytes(data[20:24], "big")
    color_type = data[25]
    pos, idat = 8, b""
    while pos < len(data):
        length = int.from_bytes(data[pos:pos + 4], "big")
        if data[pos + 4:pos + 8] == b"IDAT":
            idat += data[pos + 8:pos + 8 + length]
        pos += 12 + length
    try:
        raw = zlib.decompress(idat)
    except zlib.error:
        return None
    bpp = 4 if color_type == 6 else 3
    stride = w * bpp
    prev = bytearray(stride)
    rows = set()
    for y in range(h):
        off = y * (stride + 1)
        if off >= len(raw):
            break
        filt = raw[off]
        row = bytearray(raw[off + 1:off + 1 + stride])
        if filt == 1:
            for x in range(bpp, stride):
                row[x] = (row[x] + row[x - bpp]) & 0xff
        elif filt == 2:
            for x in range(stride):
                row[x] = (row[x] + prev[x]) & 0xff
        elif filt != 0:
            # Paeth/Average are rare on framebuffer dumps; treat as unfiltered.
            pass
        prev = row
        rows.add(bytes(row[::37]))
    return w, h, len(rows)


def qmp_connect(path, deadline):
    while time.time() < deadline:
        try:
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            sock.connect(path)
            sock.settimeout(30)
            stream = sock.makefile("rwb")
            stream.readline()  # greeting
            qmp(stream, {"execute": "qmp_capabilities"})
            return stream
        except OSError:
            time.sleep(0.2)
    return None


def qmp(stream, command):
    stream.write((json.dumps(command) + "\n").encode())
    stream.flush()
    while True:
        line = stream.readline()
        if not line:
            raise OSError("QMP closed")
        reply = json.loads(line)
        if "event" in reply:
            continue
        return reply


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--qemu", default=os.environ.get(
        "P25_QEMU_XLT", "/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64"))
    parser.add_argument("--assets", default=os.environ.get(
        "P25_BOOT_ASSETS", "/home/lshan/xlt/p2-fixtures/boot"))
    parser.add_argument("--cpus", type=int, default=4)
    parser.add_argument("--timeout", type=float, default=400.0)
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    if not os.access(args.qemu, os.X_OK):
        die("missing QEMU: " + args.qemu)
    efi = os.path.join(args.assets, "images", "efi64.fd")
    seed = os.path.join(args.assets, "images", "vars-base.fd")
    for path in (efi, seed):
        if not os.path.isfile(path):
            die("missing firmware image: " + path)

    out = args.out or tempfile.mkdtemp(prefix="xlt-smp-smoke.")
    os.makedirs(out, exist_ok=True)
    vars_fd = os.path.join(out, "vars.fd")
    shutil.copyfile(seed, vars_fd)
    serial = os.path.join(out, "serial.log")
    shot = os.path.join(out, "smp4.png")
    qmp_path = os.path.join(out, "qmp.sock")

    cmd = [
        args.qemu, "-M", "xlt", "-accel", "xlt", "-m", "1G",
        "-smp", str(args.cpus), "-display", "none", "-no-reboot",
        "-drive", "if=pflash,format=raw,readonly=on,file=" + efi,
        "-drive", "if=pflash,format=raw,file=" + vars_fd,
        "-serial", "file:" + serial, "-monitor", "none",
        "-qmp", "unix:%s,server=on,wait=off" % qmp_path,
    ]
    print("smp4-smoke: " + " ".join(cmd), flush=True)
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    started = time.time()
    try:
        stream = qmp_connect(qmp_path, started + 30)
        if stream is None:
            die("QMP socket did not come up")
        shape = None
        while time.time() - started < args.timeout:
            if proc.poll() is not None:
                break
            reply = qmp(stream, {"execute": "screendump",
                                 "arguments": {"filename": shot, "format": "png"}})
            if "error" not in reply:
                shape = png_shape(shot)
                if shape and shape[0] == 800 and shape[1] == 600 and shape[2] > 1:
                    shutil.copyfile(shot, os.path.join(out, "home-800x600.png"))
                    break
            time.sleep(0.5)
        elapsed = time.time() - started
        serial_text = open(serial, "rb").read().decode("utf-8", "replace")
        firmware = "UEFI firmware" in serial_text
        if shape and shape[0] == 800 and shape[1] == 600 and shape[2] > 1:
            print("smp4-smoke: PASS cpus=%d 800x600 with %d distinct rows at %.1fs "
                  "(firmware=%s) out=%s" % (args.cpus, shape[2], elapsed, firmware, out))
            return 0
        print("smp4-smoke: FAIL cpus=%d last surface=%s at %.1fs (firmware=%s) "
              "serial=%d bytes out=%s" % (args.cpus, shape, elapsed, firmware,
                                          len(serial_text), out), file=sys.stderr)
        return 1
    finally:
        if proc.poll() is None:
            proc.kill()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pass


if __name__ == "__main__":
    sys.exit(main())
