#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# 12G `-M xlt` acceptance capture: the single gate script for the P2.5 home screen.
#
# Home is defined by the ACCEPTANCE rule: the guest serial contains a `frames in ... ms`
# marker AND a QMP screendump is 1125x2436 with lit >= 0.30.  A black 1125x2436 shot with no
# frames marker is the pre-draw window, not home (t351).
#
# Exit codes: 0 = home reached, 1 = panic/timeout without home, 2 = usage/config error.
set -euo pipefail

usage() {
  cat <<'EOF'
usage: xlt12g-capture.sh [options]

Run the 12 GiB `-M xlt -accel xlt` payload boot and capture screendumps until the home
criterion is met, the guest panics, or the timeout expires.

Options:
  --smp N          vCPUs (default 1)
  --out DIR        output directory (default /data3/xlt-logs/xlt12g-<label>-<UTC timestamp>)
  --timeout S      wall-clock timeout in seconds (default 1800)
  --label NAME     label used in the default --out and in logs
  --ram IMG        pre-made 12 GiB sparse RAM image (default: fresh copy from the asset tree)
  --qemu PATH      QEMU binary (default $XLT_QEMU or /home/lshan/xlt/qemu-8.2.2-xlt-build/...)
  --assets DIR     p2-fixtures/boot asset directory (default /home/lshan/xlt/p2-fixtures/boot)
  --dry-run        validate options/assets and print the command without launching QEMU
  -h, --help       show this help

Home rule (ACCEPTANCE.md): serial has `frames in .* ms` AND a 1125x2436 screendump with
lit >= 0.30.  Outputs: command.txt, serial.log, markers.log, shots/*.ppm, qmp.err.
EOF
}

SMP=1
OUT=""
TIMEOUT=1800
LABEL=""
RAM=""
QEMU="${XLT_QEMU:-/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64}"
ASSETS="${XLT_ASSETS:-/home/lshan/xlt/p2-fixtures/boot}"
DRY=0

# Backwards compatibility with the t351 positional form: <smp> <out> <timeout> [ram].
if [ $# -ge 3 ] && [[ "$1" =~ ^[0-9]+$ ]]; then
  SMP=$1; OUT=$2; TIMEOUT=$3; [ $# -ge 4 ] && RAM=$4
  echo "warning: positional form is deprecated; use --smp/--out/--timeout" >&2
  shift $(( $# >= 4 ? 4 : 3 ))
fi

while [ $# -gt 0 ]; do
  case "$1" in
    --smp)     SMP=${2:?}; shift 2 ;;
    --out)     OUT=${2:?}; shift 2 ;;
    --timeout) TIMEOUT=${2:?}; shift 2 ;;
    --label)   LABEL=${2:?}; shift 2 ;;
    --ram)     RAM=${2:?}; shift 2 ;;
    --qemu)    QEMU=${2:?}; shift 2 ;;
    --assets)  ASSETS=${2:?}; shift 2 ;;
    --dry-run) DRY=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

case "$SMP" in ''|*[!0-9]*|0) echo "--smp must be a positive integer" >&2; exit 2 ;; esac
case "$TIMEOUT" in ''|*[!0-9]*|0) echo "--timeout must be a positive integer" >&2; exit 2 ;; esac
[ -x "$QEMU" ] || { echo "QEMU not executable: $QEMU" >&2; exit 2; }
for a in esp images/efi64.fd images/vars-base.fd images/payload.bin; do
  [ -e "$ASSETS/$a" ] || { echo "missing asset: $ASSETS/$a" >&2; exit 2; }
done

STAMP=$(date -u +%Y%m%d-%H%M%S)
OUT=${OUT:-/data3/xlt-logs/xlt12g${LABEL:+-$LABEL}-$STAMP}
mkdir -p "$OUT/shots"
OUT=$(cd "$OUT" && pwd)

if [ -z "$RAM" ]; then
  RAM=$OUT/ram12g.img
  if [ "$DRY" = 0 ]; then
    if [ -f /data3/xlt-work/t339/ram12g.img ]; then
      cp --sparse=always /data3/xlt-work/t339/ram12g.img "$RAM"
    elif [ -f /data3/xlt-work/t313/ram12g.img ]; then
      cp --sparse=always /data3/xlt-work/t313/ram12g.img "$RAM"
    else
      echo "no 12G RAM template found; pass --ram IMG" >&2; exit 2
    fi
  fi
elif [ ! -f "$RAM" ]; then
  echo "--ram image not found: $RAM" >&2; exit 2
fi

ESP=$OUT/esp
if [ "$DRY" = 0 ]; then
  rm -rf "$ESP"; cp -a "$ASSETS/esp" "$ESP"
  cp "$ESP/EFI/BOOT/BOOTAA64.EFI" "$ESP/BOOTAA64.EFI"
  printf 'fs0:\\BOOTAA64.EFI\r\n' > "$ESP/startup.nsh"
  cp "$ASSETS/images/vars-base.fd" "$OUT/vars.fd"
fi

# shellcheck disable=SC2054  # -device/-drive options contain commas but are single argv items
CMD=("$QEMU" -M xlt -accel xlt -cpu cortex-a76 -smp "$SMP" -m 12G
  -drive "if=pflash,format=raw,readonly=on,file=$ASSETS/images/efi64.fd"
  -drive "if=pflash,format=raw,file=$OUT/vars.fd"
  -device "loader,file=$ASSETS/images/payload.bin,addr=0xF0000000,force-raw=on"
  -object "memory-backend-file,id=ram,size=12884901888,mem-path=$RAM,share=on"
  -machine memory-backend=ram
  -drive "file=fat:rw:$ESP,if=none,id=esp0,format=raw"
  -device virtio-blk-device,drive=esp0,bus=virtio-mmio-bus.0
  -device virtio-tablet-device,id=tablet -device virtio-keyboard-device,id=keys -device ramfb
  -display none -serial "file:$OUT/serial.log" -qmp "unix:$OUT/qmp.sock,server,nowait"
  -monitor none -no-reboot)
printf '%s\n' "${CMD[@]}" > "$OUT/command.txt"
printf '%s\n' "label=${LABEL:-none} smp=$SMP timeout=$TIMEOUT out=$OUT" > "$OUT/config.txt"

if [ "$DRY" = 1 ]; then
  echo "dry-run ok: assets and qemu present; command at $OUT/command.txt"
  echo "smp=$SMP timeout=$TIMEOUT out=$OUT parser=$QEMU"
  exit 0
fi

"${CMD[@]}" >"$OUT/qemu.out" 2>"$OUT/qemu.err" & QPID=$!
trap 'kill $QPID 2>/dev/null || true' EXIT
for _ in $(seq 1 100); do [ -S "$OUT/qmp.sock" ] && break; sleep 0.1; done

shot() {
  python3 - "$OUT/qmp.sock" "$OUT/shots/$1.ppm" 2>>"$OUT/qmp.err" <<'PY'
import hashlib, json, socket, sys
sock, out = sys.argv[1:3]
s = socket.socket(socket.AF_UNIX); s.settimeout(15); s.connect(sock)
buf = b""
def rd():
    global buf
    while b"\n" not in buf:
        buf += s.recv(65536)
    line, buf = buf.split(b"\n", 1)
    return json.loads(line)
def q(o):
    s.sendall((json.dumps(o) + "\n").encode()); return rd()
rd(); q({"execute": "qmp_capabilities"})
r = q({"execute": "screendump", "arguments": {"filename": out}})
s.close()
if "error" in r:
    print("ERR", r["error"]); sys.exit(1)
d = open(out, "rb").read(); parts = d.split(b"\n", 3)
w, h = map(int, parts[1].split()); px = parts[3]; n = w * h
lit = sum(1 for i in range(0, 3 * n, 3) if px[i] > 40 or px[i+1] > 40 or px[i+2] > 40)
print(f"{w}x{h} lit={lit/n:.4f} sha={hashlib.sha256(d).hexdigest()[:16]}")
PY
}

start=$(date +%s); shot_at=0; home=0; framed=0; panic=0; last=""
while kill -0 "$QPID" 2>/dev/null; do
  el=$(( $(date +%s) - start )); s=$OUT/serial.log
  grep -aq 'frames in .* ms' "$s" 2>/dev/null && framed=1
  grep -aq 'panic(cpu' "$s" 2>/dev/null && panic=1
  if [ "$el" -ge "$shot_at" ]; then
    shot_at=$((el + 20)); tag=$(printf 't%03d' "$el")
    r=$(shot "$tag" 2>/dev/null || true)
    if [ -n "$r" ]; then
      last=$r
      echo "$(date +%H:%M:%S) SHOT $tag $r" | tee -a "$OUT/markers.log"
      if [ "$framed" = 1 ] && [[ "$r" == 1125x2436* ]]; then
        lit=${r#*lit=}; lit=${lit%% *}
        if awk -v l="$lit" 'BEGIN { exit !(l >= 0.30) }'; then home=1; fi
      fi
    fi
  fi
  if [ "$home" = 1 ]; then
    echo "HOME at +${el}s ($last)"; break
  fi
  if [ "$panic" = 1 ]; then echo "PANIC at +${el}s"; break; fi
  [ "$el" -ge "$TIMEOUT" ] && { echo "timeout +${el}s"; break; }
  sleep 2
done
sleep 3; kill "$QPID" 2>/dev/null || true; wait "$QPID" 2>/dev/null || true

ser=$OUT/serial.log
bytes=$(stat -c%s "$ser" 2>/dev/null || echo 0)
sha=$(sha256sum "$ser" 2>/dev/null | cut -d' ' -f1 || true)
shots=$(find "$OUT/shots" -name '*.ppm' 2>/dev/null | wc -l)
if [ "$home" = 1 ]; then
  echo "result: PASS (home) serial=${bytes}B sha256=${sha:-none} shots=$shots last=$last"
  exit 0
fi
echo "result: FAIL (no home) serial=${bytes}B sha256=${sha:-none} shots=$shots last=${last:-none} framed=$framed panic=$panic"
exit 1
