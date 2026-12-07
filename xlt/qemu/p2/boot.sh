#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# P2.5 boot harness: boot the hakios payload under virt/TCG or -M xlt and record
# markers, a QMP screenshot and the lit-pixel fraction. See BOOT-HARNESS.md.
set -euo pipefail

machine="virt"
qemu=""
assets="${P25_BOOT_ASSETS:-/home/lshan/xlt/p2-fixtures/boot}"
out_dir=""
timeout_s=900
smp=""
mem="12G"
keep=0
vars_fresh=0
dry_run=0
payload=""
efi=""
vars=""
esp=""
ram_img=""

log() { printf 'boot.sh: %s\n' "$*" >&2; }
die() { printf 'boot.sh: %s\n' "$*" >&2; exit 2; }
warn() { printf 'boot.sh: warning: %s\n' "$*" >&2; }

usage() {
    cat >&2 <<'EOF'
usage: boot.sh --machine virt|xlt [options]

  --machine virt|xlt   reference TCG run or the -M xlt target
  --qemu PATH          QEMU binary (default: per-machine, env P25_QEMU)
  --assets DIR         input assets (default /home/lshan/xlt/p2-fixtures/boot)
  --payload FILE       payload.bin (default $assets/images/payload.bin)
  --efi FILE           EDK2 pflash image (default $assets/images/efi64.fd)
  --vars FILE          AAVMF_VARS seed (default $assets/images/vars-base.fd)
  --esp DIR            ESP tree with EFI/BOOT/BOOTAA64.EFI (default $assets/esp)
  --ram-img FILE       12 GiB file-backed RAM image (default $assets/ram.img)
  --smp N              guest CPUs passed to QEMU (default: 4 for virt,
                       1 for xlt until cooperative SMP-1 lands)
  --allow-single-cpu   shorthand for --smp 1 (xlt P2.4 diagnostics)
  --mem SIZE           guest RAM as -m / memory-backend size (default 12G;
                       use 7G to reach the FP diagnostics window sooner)
  --timeout SECONDS    hard cap for the boot (default 900)
  --out DIR            output directory (kept; default mktemp -d)
  --keep               keep the temporary output directory
  --vars-fresh         force a fresh vars.fd copy from the seed
  --dry-run            print inputs and the exact QEMU command, do not boot
  -h, --help           this text

Exit: 0 home screen reached (five BOOT-BASELINE markers), 1 booted but not
home screen / markers missing, 2 usage or missing input.
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --machine) machine="${2:-}"; shift 2 ;;
        --qemu) qemu="${2:-}"; shift 2 ;;
        --assets) assets="${2:-}"; shift 2 ;;
        --payload) payload="${2:-}"; shift 2 ;;
        --efi) efi="${2:-}"; shift 2 ;;
        --vars) vars="${2:-}"; shift 2 ;;
        --esp) esp="${2:-}"; shift 2 ;;
        --ram-img) ram_img="${2:-}"; shift 2 ;;
        --timeout) timeout_s="${2:-}"; shift 2 ;;
        --smp) smp="${2:-}"; shift 2 ;;
        --mem) mem="${2:-}"; shift 2 ;;
        --allow-single-cpu) smp=1; shift ;;
        --out) out_dir="${2:-}"; shift 2 ;;
        --keep) keep=1; shift ;;
        --vars-fresh) vars_fresh=1; shift ;;
        --dry-run) dry_run=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) usage; die "unknown argument: $1" ;;
    esac
done

case "$machine" in
    virt) ;;
    xlt) ;;
    *) die "--machine must be virt or xlt (got: $machine)" ;;
esac
if [ -n "$smp" ]; then
    case "$smp" in
        ''|*[!0-9]*) die "--smp must be a positive integer (got: $smp)" ;;
    esac
    [ "$smp" -ge 1 ] || die "--smp must be a positive integer (got: $smp)"
elif [ "$machine" = xlt ]; then
    smp=1
else
    smp=4
fi
smp_diag=0
if [ "$machine" = xlt ] && [ "$smp" -lt 4 ]; then
    smp_diag=1
fi
if [ "$smp_diag" -eq 1 ]; then
    printf 'boot.sh: P2.4 diagnostic only: payload needs 4 guest CPUs for home-screen parity; single-vCPU results are not parity evidence\n' >&2
fi

case "$mem" in
    *[Gg]) mem_num="${mem%[Gg]}"; mem_bytes=$((mem_num * 1073741824)) ;;
    *[Mm]) mem_num="${mem%[Mm]}"; mem_bytes=$((mem_num * 1048576)) ;;
    *) die "--mem must look like 12G or 4096M (got: $mem)" ;;
esac
case "$mem_num" in
    ''|*[!0-9]*) die "--mem must start with a positive integer (got: $mem)" ;;
esac
[ "$mem_bytes" -ge 536870912 ] || die "--mem must be at least 512M (got: $mem)"


# ---------------------------------------------------------------------------
# Inputs
# ---------------------------------------------------------------------------
if [ -z "$qemu" ]; then
    if [ -n "${P25_QEMU:-}" ]; then
        qemu="$P25_QEMU"
    elif [ "$machine" = virt ]; then
        qemu="${P25_QEMU_VIRT:-/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64}"
    else
        qemu="${P25_QEMU_XLT:-/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64}"
    fi
fi

payload="${payload:-$assets/images/payload.bin}"
efi="${efi:-$assets/images/efi64.fd}"
vars="${vars:-$assets/images/vars-base.fd}"
esp="${esp:-$assets/esp}"
ram_img="${ram_img:-$assets/ram.img}"

[ -f "$payload" ] || die "payload not found: $payload"
[ -f "$efi" ] || die "EDK2 pflash image not found: $efi (set --efi; EDK2 2024.02 needed)"
[ -f "$vars" ] || die "vars seed not found: $vars (set --vars)"
[ -d "$esp" ] || die "ESP tree not found: $esp (set --esp)"
[ -f "$esp/EFI/BOOT/BOOTAA64.EFI" ] || die "ESP has no EFI/BOOT/BOOTAA64.EFI: $esp"
if [ ! -f "$ram_img" ]; then
    apfs=""
    for candidate in "$assets/system.apfs" "$assets/images/system.apfs" "$assets/userland/system.apfs"; do
        if [ -f "$candidate" ]; then apfs="$candidate"; break; fi
    done
    [ -n "$apfs" ] || die "RAM image not found: $ram_img (set --ram-img or provide system.apfs)"
    log "creating $ram_img from $apfs (12 GiB sparse, system.apfs at 0xBC000000)"
    python3 - "$apfs" "$ram_img" <<'PY'
import shutil
import sys

src, dst = sys.argv[1], sys.argv[2]
size = 12 * 1024 * 1024 * 1024
offset = 0xBC000000
with open(dst, "wb") as f:
    f.truncate(size)
with open(src, "rb") as s, open(dst, "r+b") as d:
    d.seek(offset)
    shutil.copyfileobj(s, d, 1024 * 1024)
PY
fi
ram_size="$(stat -c%s "$ram_img")"
[ "$ram_size" -eq 12884901888 ] || die "RAM image must be 12 GiB (12884901888 bytes), got $ram_size: $ram_img"

payload_seconds="$(grep -a -o 'loader_return_after=[0-9]*' "$payload" | head -n 1 | cut -d= -f2 || true)"
if [ "$payload_seconds" != "1440" ]; then
    warn "payload cmdline reports loader_return_after=${payload_seconds:-unknown}; BOOT-BASELINE.md expects 1440"
fi

if [ "$dry_run" -eq 0 ]; then
    [ -x "$qemu" ] || die "QEMU binary not executable: $qemu (set --qemu)"
fi

# ---------------------------------------------------------------------------
# Output directory
# ---------------------------------------------------------------------------
if [ -n "$out_dir" ]; then
    mkdir -p "$out_dir"
    out_dir="$(cd "$out_dir" && pwd)"
    keep=1
else
    out_dir="$(mktemp -d /tmp/xlt-p25-boot.XXXXXX)"
fi

# shellcheck disable=SC2317  # cleanup is invoked from the EXIT trap
cleanup() {
    if [ "$keep" -eq 0 ] && [ -n "${out_dir:-}" ] && [ -d "$out_dir" ]; then
        rm -rf "$out_dir"
    fi
}
trap cleanup EXIT

serial="$out_dir/serial.log"
qemu_out="$out_dir/qemu.stdout"
qemu_err="$out_dir/qemu.err"
qmp="$out_dir/qmp.sock"
monitor="$out_dir/monitor.sock"
cmd_file="$out_dir/command.txt"

vars_run="$out_dir/vars.fd"
if [ -f "$vars_run" ] && [ "$vars_fresh" -eq 0 ]; then
    warn "reusing $vars_run (pass --vars-fresh for a clean AAVMF_VARS copy)"
else
    rm -f "$vars_run"
    cp "$vars" "$vars_run"
fi

# ---------------------------------------------------------------------------
# QEMU command
# ---------------------------------------------------------------------------
loader_dev="loader,file=$payload,addr=0xF0000000,force-raw=on"
ram_backend="memory-backend-file,id=ram,size=$mem_bytes,mem-path=$ram_img,share=on"

# shellcheck disable=SC2054  # comma-separated QEMU option values
common_opts=(
    -cpu cortex-a76
    -smp "$smp"
    -m "$mem"
    -drive "if=pflash,format=raw,readonly=on,file=$efi"
    -drive "if=pflash,format=raw,file=$vars_run"
    -device "$loader_dev"
    -object "$ram_backend"
    -machine memory-backend=ram
    -global virtio-mmio.force-legacy=false
    -display none
    -serial "file:$serial"
    -monitor "unix:$monitor,server,nowait"
    -qmp "unix:$qmp,server,nowait"
    -no-reboot
)
if [ "$machine" = virt ]; then
    machine_opts=(-M "virt,gic-version=3" -accel "tcg,tb-size=1536")
    # shellcheck disable=SC2054  # comma-separated QEMU option values
    device_opts=(
        -drive "file=fat:rw:$esp,format=raw,if=virtio,readonly=off"
        -device virtio-tablet-device,id=tablet,bus=virtio-mmio-bus.1
        -device virtio-keyboard-device,id=keys,bus=virtio-mmio-bus.2
        -device ramfb
    )
else
    machine_opts=(-M xlt -accel xlt)
    # P2.5.0: ESP block plus ramfb and virtio tablet/keyboard on virtio-mmio.
    # shellcheck disable=SC2054  # comma-separated QEMU option values
    device_opts=(
        -drive "file=fat:rw:$esp,if=none,id=esp0,format=raw"
        -device virtio-blk-device,drive=esp0,bus=virtio-mmio-bus.0
        -device virtio-tablet-device,id=tablet
        -device virtio-keyboard-device,id=keys
        -device ramfb
    )
fi
qemu_cmd=("$qemu" "${machine_opts[@]}" "${device_opts[@]}" "${common_opts[@]}")

printf '%s\n' "${qemu_cmd[@]}" > "$cmd_file"

if [ "$dry_run" -eq 1 ]; then
    if [ ! -x "$qemu" ]; then
        warn "QEMU not executable yet: $qemu (expected before the P2.4 machine lands for --machine xlt)"
    fi
    printf 'boot.sh: machine=%s\n' "$machine"
    printf 'boot.sh: smp=%s%s\n' "$smp" "$( [ "$smp_diag" -eq 1 ] && printf ' (P2.4 diagnostic only, not parity evidence)' )"
    printf 'boot.sh: mem=%s (%s bytes)\n' "$mem" "$mem_bytes"
    printf 'boot.sh: qemu=%s\n' "$qemu"
    printf 'boot.sh: payload=%s (%s bytes, loader_return_after=%s)\n' \
        "$payload" "$(stat -c%s "$payload")" "${payload_seconds:-unknown}"
    printf 'boot.sh: efi=%s\n' "$efi"
    printf 'boot.sh: vars=%s (run copy %s)\n' "$vars" "$vars_run"
    printf 'boot.sh: esp=%s\n' "$esp"
    printf 'boot.sh: ram=%s (%s bytes)\n' "$ram_img" "$ram_size"
    printf 'boot.sh: command:\n  '
    printf '%s ' "${qemu_cmd[@]}"
    printf '\n'
    exit 0
fi

# ---------------------------------------------------------------------------
# QMP screendump + PPM -> PNG + lit fraction
# ---------------------------------------------------------------------------
take_shot() {
    local tag="$1" ppm png
    ppm="$out_dir/shot-$tag.ppm"
    png="$out_dir/shot-$tag.png"
    python3 - "$qmp" "$ppm" "$png" 2>>"$out_dir/qmp.err" <<'PY'
import hashlib
import json
import os
import socket
import struct
import sys
import time
import zlib

sock_path, ppm_path, png_path = sys.argv[1], sys.argv[2], sys.argv[3]
sock = socket.socket(socket.AF_UNIX)
sock.settimeout(15)
sock.connect(sock_path)
stream = sock.makefile("rwb", buffering=0)


def qmp(obj):
    stream.write(json.dumps(obj).encode() + b"\n")
    while True:
        line = stream.readline()
        if not line:
            raise SystemExit("qmp: connection closed")
        reply = json.loads(line)
        if "return" in reply or "error" in reply:
            return reply


stream.readline()  # greeting
qmp({"execute": "qmp_capabilities"})
for path in (ppm_path, png_path):
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass
reply = qmp({"execute": "screendump", "arguments": {"filename": ppm_path}})
if "error" in reply:
    raise SystemExit("screendump error: %s" % reply["error"])

deadline = time.time() + 8.0
last_size = -1
stable = 0
while time.time() < deadline:
    if os.path.exists(ppm_path):
        size = os.path.getsize(ppm_path)
        if size == last_size and size > 0:
            stable += 1
            if stable >= 2:
                break
        else:
            stable = 0
            last_size = size
    time.sleep(0.2)
if not os.path.exists(ppm_path):
    raise SystemExit("screendump file missing")

data = open(ppm_path, "rb").read()
if not data.startswith(b"P6"):
    raise SystemExit("screendump is not a P6 PPM")
idx = data.find(b"\n") + 1
if idx <= 0:
    raise SystemExit("truncated PPM header")
fields = []
while len(fields) < 3:
    end = data.find(b"\n", idx)
    if end < 0:
        raise SystemExit("truncated PPM header")
    line = data[idx:end].split()
    idx = end + 1
    if not line or line[0].startswith(b"#"):
        continue
    fields.extend(line)
width, height = int(fields[0]), int(fields[1])
pixels = data[idx:]
stride = len(pixels) // height
crop_w = min(1125, width)
crop_h = min(2436, height)

rows = []
lit = 0
for y in range(crop_h):
    row = pixels[y * stride:y * stride + stride][: crop_w * 3]
    rows.append(row)
    for x in range(crop_w):
        r, g, b = row[3 * x], row[3 * x + 1], row[3 * x + 2]
        if max(r, g, b) > 32:
            lit += 1
lit_fraction = lit / float(crop_w * crop_h) if crop_w and crop_h else 0.0
raw = b"".join(b"\x00" + row for row in rows)


def chunk(kind, payload):
    body = kind + payload
    return struct.pack(">I", len(payload)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)


ihdr = struct.pack(">IIBBBBB", crop_w, crop_h, 8, 2, 0, 0, 0)
png = (
    b"\x89PNG\r\n\x1a\n"
    + chunk(b"IHDR", ihdr)
    + chunk(b"IDAT", zlib.compress(raw, 9))
    + chunk(b"IEND", b"")
)
open(png_path, "wb").write(png)
print("%d %.4f %d %d %s" % (len(png), lit_fraction, crop_w, crop_h,
                            hashlib.sha256(png).hexdigest()))
PY
}

marker_pattern() {
    case "$1" in
        loader) echo "== XNULOADER v3 ==" ;;
        darwin) echo "Darwin Kernel Version" ;;
        pages) echo "vm_page_bootstrap" ;;
        mac) echo "MAC Framework successfully" ;;
        lsd) echo "process lsd[" ;;
        *) die "unknown marker $1" ;;
    esac
}

marker_seen() {
    local key="$1"
    case "$key" in
        frames) grep -Eq "frames in .* ms" "$serial" ;;
        *) grep -Fq "$(marker_pattern "$key")" "$serial" ;;
    esac
}

# ---------------------------------------------------------------------------
# Boot + marker/screenshot loop
# ---------------------------------------------------------------------------
: > "$serial"
: > "$qemu_out"
: > "$qemu_err"
start_epoch="$(date +%s)"
start_load="$(cat /proc/loadavg)"
log "booting machine=$machine (timeout ${timeout_s}s, out $out_dir)"

"${qemu_cmd[@]}" >"$qemu_out" 2>"$qemu_err" &
qemu_pid=$!
trap 'kill "$qemu_pid" 2>/dev/null || true' INT TERM
trap cleanup EXIT

declare -A marker_sec=()
marker_keys=(loader darwin pages mac lsd frames)
deadline=$((start_epoch + timeout_s))
frames_at=0
home=0
home_at=0
last_shot_bytes=0
last_shot_lit=0
last_shot_png=""
last_shot_sha=""
stalled=0
timed_out=0
last_size=0
stall_since="$start_epoch"
next_shot_at=0
elapsed=0

while kill -0 "$qemu_pid" 2>/dev/null; do
    now="$(date +%s)"
    elapsed=$((now - start_epoch))
    for key in "${marker_keys[@]}"; do
        if [ -z "${marker_sec[$key]:-}" ] && marker_seen "$key"; then
            marker_sec[$key]="$elapsed"
            printf 'marker %-7s +%ss\n' "$key" "$elapsed"
            if [ "$key" = frames ] && [ "$frames_at" -eq 0 ]; then
                frames_at="$now"
                next_shot_at=$((now + 30))
            fi
        fi
    done

    size="$(stat -c%s "$serial" 2>/dev/null || echo 0)"
    if [ "$size" -ne "$last_size" ]; then
        last_size="$size"
        stall_since="$now"
    fi
    if [ "$machine" = virt ] && [ "$frames_at" -eq 0 ] && [ "$elapsed" -ge 240 ] && [ $((now - stall_since)) -ge 180 ]; then
        stalled=1
        log "stall detected (serial unchanged for $((now - stall_since))s, no frames marker)"
        break
    fi

    if [ "$machine" = virt ] && [ "$frames_at" -ne 0 ] && [ "$now" -ge "$next_shot_at" ]; then
        shot_tag="t$elapsed"
        if read -r shot_bytes shot_lit shot_w shot_h shot_sha < <(take_shot "$shot_tag" 2>>"$out_dir/qmp.err"); then
            last_shot_bytes="$shot_bytes"
            last_shot_lit="$shot_lit"
            last_shot_png="$out_dir/shot-$shot_tag.png"
            last_shot_sha="$shot_sha"
            printf 'screenshot %-8s +%ss %s bytes lit=%s %sx%s\n' "$shot_tag" "$elapsed" "$shot_bytes" "$shot_lit" "$shot_w" "$shot_h"
            if [ "$shot_bytes" -ge 30000 ] && awk -v l="$shot_lit" 'BEGIN { exit !(l >= 0.005) }'; then
                home=1
                home_at="$elapsed"
                break
            fi
        else
            warn "screendump failed at +${elapsed}s (see $out_dir/qmp.err)"
        fi
        next_shot_at=$((now + 20))
    fi

    if [ "$now" -ge "$deadline" ]; then
        timed_out=1
        break
    fi
    sleep 2
done

if [ "$home" -eq 0 ] && [ "$machine" = virt ]; then
    shot_tag="final"
    if read -r shot_bytes shot_lit shot_w shot_h shot_sha < <(take_shot "$shot_tag" 2>>"$out_dir/qmp.err"); then
        last_shot_bytes="$shot_bytes"
        last_shot_lit="$shot_lit"
        last_shot_png="$out_dir/shot-$shot_tag.png"
        last_shot_sha="$shot_sha"
    else
        warn "final screendump failed (see $out_dir/qmp.err)"
    fi
fi

kill "$qemu_pid" 2>/dev/null || true
wait "$qemu_pid" 2>/dev/null || true
end_epoch="$(date +%s)"
end_load="$(cat /proc/loadavg)"
duration=$((end_epoch - start_epoch))

serial_bytes=0
serial_sha=""
if [ -f "$serial" ]; then
    serial_bytes="$(stat -c%s "$serial")"
    serial_sha="$(sha256sum "$serial" | cut -d' ' -f1)"
fi
qemu_err_tail=""
if [ -s "$qemu_err" ]; then
    qemu_err_tail="$(tail -n 12 "$qemu_err")"
fi

# ---------------------------------------------------------------------------
# Summary
# ---------------------------------------------------------------------------
printf '\n=== P2.5 boot harness summary ===\n'
printf 'machine:  %s (%s)\n' "$machine" "${machine_opts[*]}"
printf 'smp:      %s%s\n' "$smp" "$( [ "$smp_diag" -eq 1 ] && printf ' (P2.4 diagnostic only, not parity evidence)' )"
printf 'mem:      %s (%s bytes)\n' "$mem" "$mem_bytes"
printf 'out:      %s\n' "$out_dir"
printf 'serial:   %s (%s bytes, sha256 %s)\n' "$serial" "$serial_bytes" "${serial_sha:-missing}"
printf 'qemu.err: %s\n' "$qemu_err"
if [ -n "$last_shot_png" ] && [ -f "$last_shot_png" ]; then
    printf 'screen:   %s (%s bytes, lit=%s, sha256 %s)\n' \
        "$last_shot_png" "$last_shot_bytes" "$last_shot_lit" "${last_shot_sha:-}"
elif [ "$machine" = xlt ]; then
    printf 'screen:   (no screenshot captured)\n'
else
    printf 'screen:   (no screenshot)\n'
fi
printf 'duration: %ss (load %s -> %s)\n' "$duration" "$start_load" "$end_load"
if [ "$stalled" -eq 1 ]; then printf 'stop:     serial stall\n'; fi
if [ "$timed_out" -eq 1 ]; then printf 'stop:     timeout\n'; fi
if [ "$home" -eq 1 ]; then printf 'stop:     home screen\n'; fi

failed=0
printf '\nmarkers (BOOT-BASELINE five + progress):\n'
for key in loader darwin pages mac lsd frames; do
    if [ -n "${marker_sec[$key]:-}" ]; then
        printf '  %-7s PASS +%ss\n' "$key" "${marker_sec[$key]}"
    else
        printf '  %-7s FAIL\n' "$key"
        case "$key" in loader|darwin|pages|frames) failed=1 ;; esac
    fi
done
if [ "$home" -eq 1 ]; then
    printf '  %-7s PASS +%ss (%s bytes, lit=%s)\n' home "$home_at" "$last_shot_bytes" "$last_shot_lit"
else
    printf '  %-7s FAIL\n' home
    failed=1
fi

if [ "$machine" = xlt ] && [ "$home" -eq 0 ]; then
    if [ "$smp_diag" -eq 1 ]; then
        printf '\nboot.sh: P2.4 diagnostic only: payload needs 4 guest CPUs for home-screen parity; single-vCPU results are not parity evidence\n' >&2
    fi
    if [ -z "${marker_sec[loader]:-}" ]; then
        printf 'boot.sh: -M xlt did not reach the loader marker; see QEMU stderr below.\n' >&2
    fi
    if grep -q "Invalid SMP CPUs" "$qemu_err" 2>/dev/null; then
        printf 'boot.sh: this -M xlt build is single-vCPU; rerun with --smp 1 (P2.4 diagnostic only).\n' >&2
    fi
    if grep -q -- "-kernel <elf> is required" "$qemu_err" 2>/dev/null; then
        printf 'boot.sh: this -M xlt build still uses the P1 -kernel ELF loader; P2.4 adds the pflash/loader wiring.\n' >&2
    fi
    if [ -n "$qemu_err_tail" ]; then
        printf 'boot.sh: QEMU stderr tail:\n%s\n' "$qemu_err_tail" >&2
    fi
fi

if [ "$failed" -eq 0 ]; then
    printf '\nresult: PASS (home screen reached)\n'
    exit 0
fi
printf '\nresult: FAIL (see markers above; artifacts in %s)\n' "$out_dir"
exit 1
