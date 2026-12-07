#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# P2.5 single-run measurement harness.
#
# Runs one QEMU command under a timeout, tails its serial log and QMP
# screendumps, and prints a summary with the marker timeline, serial
# sha256, screenshot lit fraction, time-to-home and screenshot-diff fps.
# See BOOT-HARNESS.md / BOOT-BASELINE.md for the reference recipes.
#
# The caller supplies the full command (the QEMU program must already
# carry -serial file:<serial> and -qmp unix:<qmp>,server,nowait).
set -euo pipefail

out_dir=""
timeout_s=900
serial=""
qmp=""
cmd_file=""
cmd_str=""
shot_start=40
shot_every=15
max_shots=10
home_bytes=30000
home_lit=0.005
fps_interval=1.0
fps_pairs=4
keep=0
label="run"
machine=""
smp=""
mem=""
assets=""
ram_img=""
efi=""
vars=""
esp=""
argv_mode=0

log() { printf 'bench.sh: %s\n' "$*" >&2; }
die() { printf 'bench.sh: %s\n' "$*" >&2; exit 2; }

usage() {
    cat >&2 <<'EOF'
usage: bench.sh --out DIR --serial FILE --qmp SOCK --timeout SEC
                (--cmd-file FILE | --cmd STRING) [options]

  --out DIR          scratch/output directory (created)
  --serial FILE      QEMU's -serial file: path
  --qmp SOCK         QEMU's -qmp unix: socket path
  --timeout SEC      overall timeout (default 900)
  --cmd-file FILE    shell command to run (one line; QEMU must include
                     -serial file:<serial> -qmp unix:<qmp>,server,nowait)
  --cmd STRING       same, inline
  --machine virt|xlt  front-end mode: build the command with boot.sh --dry-run
  --smp N            guest CPUs for --machine (default boot.sh: 4 virt, 1 xlt)
  --mem SIZE         guest RAM for --machine (default 12G)
  --assets DIR       boot assets for --machine (default P25_BOOT_ASSETS)
  --ram-img FILE     file-backed RAM image for --machine
  --efi FILE         EDK2 firmware image for --machine
  --vars FILE        EDK2 vars seed for --machine
  --esp DIR          ESP tree for --machine
  --shot-start SEC   seconds after the 'frames in' marker before the
                     first screendump (default 40)
  --shot-every SEC   screendump interval (default 15)
  --max-shots N      maximum number of screendumps (default 10)
  --home-bytes N     home-screen PNG size threshold (default 30000)
  --home-lit F       home-screen lit-pixel fraction threshold (default 0.005)
  --fps-interval SEC screenshot interval used for the diff-fps pair (default 1.0)
  --fps-pairs N      number of 1:1 screenshot pairs used for fps (default 4)
  --keep             keep the scratch directory on failure
  --label NAME       run label written to the summary row (default run)
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --out) out_dir="$2"; shift 2 ;;
        --serial) serial="$2"; shift 2 ;;
        --qmp) qmp="$2"; shift 2 ;;
        --timeout) timeout_s="$2"; shift 2 ;;
        --cmd-file) cmd_file="$2"; shift 2 ;;
        --cmd) cmd_str="$2"; shift 2 ;;
        --machine) machine="$2"; shift 2 ;;
        --smp) smp="$2"; shift 2 ;;
        --mem) mem="$2"; shift 2 ;;
        --assets) assets="$2"; shift 2 ;;
        --ram-img) ram_img="$2"; shift 2 ;;
        --efi) efi="$2"; shift 2 ;;
        --vars) vars="$2"; shift 2 ;;
        --esp) esp="$2"; shift 2 ;;
        --shot-start) shot_start="$2"; shift 2 ;;
        --shot-every) shot_every="$2"; shift 2 ;;
        --max-shots) max_shots="$2"; shift 2 ;;
        --home-bytes) home_bytes="$2"; shift 2 ;;
        --home-lit) home_lit="$2"; shift 2 ;;
        --fps-interval) fps_interval="$2"; shift 2 ;;
        --fps-pairs) fps_pairs="$2"; shift 2 ;;
        --keep) keep=1; shift ;;
        --label) label="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown option: $1" ;;
    esac
done

[ -n "$out_dir" ] || die "--out is required"
mkdir -p "$out_dir"
command_txt="$out_dir/command.txt"

if [ -n "$machine" ]; then
    boot="$(dirname -- "$0")/boot.sh"
    [ -x "$boot" ] || die "missing $boot"
    boot_args=(--machine "$machine" --out "$out_dir" --dry-run)
    [ -n "$smp" ] && boot_args+=(--smp "$smp")
    [ -n "$mem" ] && boot_args+=(--mem "$mem")
    [ -n "$assets" ] && boot_args+=(--assets "$assets")
    [ -n "$ram_img" ] && boot_args+=(--ram-img "$ram_img")
    [ -n "$efi" ] && boot_args+=(--efi "$efi")
    [ -n "$vars" ] && boot_args+=(--vars "$vars")
    [ -n "$esp" ] && boot_args+=(--esp "$esp")
    "$boot" "${boot_args[@]}" >/dev/null || die "boot.sh --dry-run failed"
    [ -r "$command_txt" ] || die "boot.sh did not write $command_txt"
    serial="${serial:-$out_dir/serial.log}"
    qmp="${qmp:-$out_dir/qmp.sock}"
    cmd_file="$command_txt"
    argv_mode=1
fi

[ -n "$serial" ] || die "--serial is required"
[ -n "$qmp" ] || die "--qmp is required"
[ -n "$cmd_file$cmd_str" ] || die "--cmd-file, --cmd or --machine is required"

if [ -n "$cmd_file" ] && [ "$cmd_file" != "$command_txt" ]; then
    [ -r "$cmd_file" ] || die "cannot read $cmd_file"
    cp "$cmd_file" "$command_txt"
elif [ -z "$cmd_file" ]; then
    printf '%s\n' "$cmd_str" > "$command_txt"
fi

markers_tsv="$out_dir/markers.tsv"
shots_tsv="$out_dir/shots.tsv"
summary_txt="$out_dir/summary.txt"
: > "$markers_tsv"
: > "$shots_tsv"

# QMP screendump helper: prints "shot <n> <bytes> <lit> <w> <h> <sha>".
# The second mode prints "diff <pairs> <changed_pairs> <mean_fraction>".
IFS= read -r -d '' shot_py <<'PY' || true
import hashlib, json, os, socket, struct, sys, time, zlib

qmp_path, out_dir, prefix, count, interval, start_delay = sys.argv[1:7]
count, interval, start_delay = int(count), float(interval), float(start_delay)

sock = socket.socket(socket.AF_UNIX)
sock.settimeout(20)
sock.connect(qmp_path)
stream = sock.makefile("rwb", buffering=0)

def qmp(obj):
    stream.write(json.dumps(obj).encode() + b"\n")
    while True:
        line = stream.readline()
        if not line:
            raise SystemExit("qmp closed")
        reply = json.loads(line)
        if "return" in reply or "error" in reply:
            return reply

stream.readline()
qmp({"execute": "qmp_capabilities"})

def shot(idx):
    ppm = os.path.join(out_dir, "%s-%02d.ppm" % (prefix, idx))
    png = os.path.join(out_dir, "%s-%02d.png" % (prefix, idx))
    for p in (ppm, png):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass
    reply = qmp({"execute": "screendump", "arguments": {"filename": ppm}})
    if "error" in reply:
        raise SystemExit("screendump failed: %s" % reply["error"])
    deadline = time.time() + 8
    last, stable = -1, 0
    while time.time() < deadline:
        if os.path.exists(ppm):
            size = os.path.getsize(ppm)
            if size == last and size > 0:
                stable += 1
                if stable >= 2:
                    break
            else:
                stable, last = 0, size
        time.sleep(0.15)
    data = open(ppm, "rb").read()
    if not data.startswith(b"P6"):
        raise SystemExit("not a P6 PPM")
    idxp = data.find(b"\n") + 1
    fields = []
    while len(fields) < 3:
        end = data.find(b"\n", idxp)
        if end < 0:
            raise SystemExit("bad PPM header")
        line = data[idxp:end].split()
        idxp = end + 1
        if line and not line[0].startswith(b"#"):
            fields.extend(line)
    width, height = int(fields[0]), int(fields[1])
    pixels = data[idxp:]
    stride = len(pixels) // height
    crop_w, crop_h = min(1125, width), min(2436, height)
    rows, lit = [], 0
    for y in range(crop_h):
        row = pixels[y * stride:y * stride + stride][: crop_w * 3]
        rows.append(row)
        for x in range(crop_w):
            r, g, b = row[3 * x], row[3 * x + 1], row[3 * x + 2]
            if max(r, g, b) > 32:
                lit += 1
    raw = b"".join(b"\x00" + row for row in rows)
    def chunk(kind, payload):
        body = kind + payload
        return struct.pack(">I", len(payload)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)
    ihdr = struct.pack(">IIBBBBB", crop_w, crop_h, 8, 2, 0, 0, 0)
    png_data = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
                + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
    open(png, "wb").write(png_data)
    return len(png_data), lit / float(crop_w * crop_h), crop_w, crop_h, hashlib.sha256(png_data).hexdigest(), raw

time.sleep(start_delay)
prev = None
changed = 0
fractions = []
for i in range(count):
    size, lit, w, h, sha, raw = shot(i)
    print("shot %d %d %.4f %d %d %s" % (i, size, lit, w, h, sha), flush=True)
    if prev is not None and len(prev) == len(raw):
        total = 0
        for a, b in zip(prev, raw):
            if abs(a - b) > 8:
                total += 1
        frac = total / float(len(raw))
        fractions.append(frac)
        if frac > 0.0005:
            changed += 1
        print("diff %d %.6f" % (i, frac), flush=True)
    prev = raw
    if i + 1 < count:
        time.sleep(interval)
if fractions:
    print("diffsum %d %d %.6f" % (len(fractions), changed, sum(fractions) / len(fractions)), flush=True)
else:
    print("diffsum 0 0 0", flush=True)
PY
shot_helper="$out_dir/bench_shot.py"
printf '%s\n' "$shot_py" > "$shot_helper"

qmp_ready() {
    python3 - "$qmp" <<'PY' 2>/dev/null
import json, socket, sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(3)
s.connect(sys.argv[1])
f = s.makefile("rwb", buffering=0)
f.readline()
f.write(b'{"execute": "qmp_capabilities"}\n')
while True:
    line = f.readline()
    if not line or b"return" in line or b"error" in line:
        break
PY
}

wait_qmp() {
    local _
    for _ in $(seq 1 100); do
        [ -S "$qmp" ] || { sleep 0.1; continue; }
        if qmp_ready; then return 0; fi
        sleep 0.1
    done
    return 1
}

# Marker table (first occurrence; byte offset and elapsed seconds).
markers=(
    "loader|== XNULOADER v3 =="
    "jumping|jumping to f745d4a8"
    "darwin|Darwin Kernel Version"
    "pages|vm_page_bootstrap"
    "mac|MAC Framework successfully"
    "lsd|lsd"
    "frames|frames in .* ms"
    "panic|panic(cpu"
    "static_fault|static fault"
)

elapsed() { awk -v a="$1" -v b="$2" 'BEGIN { printf "%.3f", a - b }'; }

start_ts=$(date +%s.%N)
printf 'bench: cmd=%s\n' "$command_txt" >&2
if [ "$argv_mode" = 1 ]; then
    mapfile -t qemu_argv < "$command_txt"
    "${qemu_argv[@]}" >"$out_dir/qemu.out" 2>"$out_dir/qemu.err" &
else
    bash -c "$(cat "$command_txt")" >"$out_dir/qemu.out" 2>"$out_dir/qemu.err" &
fi
qpid=$!
qrc=0

frames_at=0
home_at=0
home_json=""
shots_done=0
next_shot_at=0
deadline_ts=$(awk -v t="$start_ts" -v d="$timeout_s" 'BEGIN { printf "%.3f", t + d }')

while kill -0 "$qpid" 2>/dev/null; do
    now=$(date +%s.%N)
    if awk -v n="$now" -v d="$deadline_ts" 'BEGIN { exit !(n > d) }'; then
        log "timeout after ${timeout_s}s"
        kill "$qpid" 2>/dev/null || true
        qrc=124
        break
    fi
    if [ -f "$serial" ]; then
        for entry in "${markers[@]}"; do
            key="${entry%%|*}"
            pat="${entry#*|}"
            if ! grep -qE "^${key}\b" "$markers_tsv" 2>/dev/null; then
                if grep -qE "$pat" "$serial" 2>/dev/null; then
                    off=$(grep -aboE "$pat" "$serial" | head -1 | cut -d: -f1)
                    t=$(elapsed "$now" "$start_ts")
                    printf '%s\t%s\t%s\n' "$key" "$off" "$t" >> "$markers_tsv"
                    if [ "$key" = frames ]; then
                        frames_at=$now
                        next_shot_at=$(awk -v f="$frames_at" -v s="$shot_start" 'BEGIN { printf "%.3f", f + s }')
                    fi
                fi
            fi
        done
    fi
    if [ "$frames_at" != 0 ] && [ "$shots_done" -lt "$max_shots" ] \
        && awk -v n="$now" -v t="$next_shot_at" 'BEGIN { exit !(n >= t) }'; then
        if wait_qmp; then
            if shot_out=$(python3 "$shot_helper" "$qmp" "$out_dir" "shot-$shots_done" 1 0 0 2>>"$out_dir/qmp.err"); then
                read -r _ _ bytes lit w h sha <<<"$(printf '%s\n' "$shot_out" | head -1)"
                t=$(elapsed "$now" "$start_ts")
                printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$shots_done" "$t" "$bytes" "$lit" "$w$h" "$sha" >> "$shots_tsv"
                if [ "$bytes" -ge "$home_bytes" ] && awk -v l="$lit" -v m="$home_lit" 'BEGIN { exit !(l >= m) }'; then
                    home_at=$t
                    home_json="$bytes $lit $sha"
                    # Home reached: measure fps from a short screenshot burst, then stop.
                    if wait_qmp; then
                        if fps_out=$(python3 "$shot_helper" "$qmp" "$out_dir" "fps" "$fps_pairs" "$fps_interval" 0 2>>"$out_dir/qmp.err"); then
                            read -r _ fps_pairs_seen fps_changed fps_mean <<<"$(printf '%s\n' "$fps_out" | grep '^diffsum' | tail -1)"
                        fi
                    fi
                    kill "$qpid" 2>/dev/null || true
                    break
                fi
                shots_done=$((shots_done + 1))
            fi
            next_shot_at=$(awk -v n="$now" -v e="$shot_every" 'BEGIN { printf "%.3f", n + e }')
        else
            log "QMP socket not ready; skipping screenshot"
            next_shot_at=$(awk -v n="$now" -v e="$shot_every" 'BEGIN { printf "%.3f", n + e }')
        fi
    fi
    sleep 0.25
done

if [ "$home_at" = 0 ] && [ "$max_shots" -gt 0 ] && [ -S "$qmp" ]; then
    # Final attempt after the guest exits/stalls.
    if wait_qmp; then
        if shot_out=$(python3 "$shot_helper" "$qmp" "$out_dir" "final" 1 0 0 2>>"$out_dir/qmp.err"); then
            read -r _ _ bytes lit w h sha <<<"$(printf '%s\n' "$shot_out" | head -1)"
            t=$(elapsed "$(date +%s.%N)" "$start_ts")
            printf 'final\t%s\t%s\t%s\t%s\t%s\n' "$t" "$bytes" "$lit" "$w$h" "$sha" >> "$shots_tsv"
            if [ "$bytes" -ge "$home_bytes" ] && awk -v l="$lit" -v m="$home_lit" 'BEGIN { exit !(l >= m) }'; then
                home_at=$t
                home_json="$bytes $lit $sha"
            fi
        fi
    fi
fi

wait "$qpid" || qrc=$?
end_ts=$(date +%s.%N)
wall=$(elapsed "$end_ts" "$start_ts")

serial_bytes=0
serial_sha="missing"
if [ -f "$serial" ]; then
    serial_bytes=$(stat -c %s "$serial")
    serial_sha=$(sha256sum "$serial" | cut -d' ' -f1)
fi

fps_changed=0
fps_pairs_seen=0
fps_mean=0
if [ "$fps_pairs_seen" = 0 ] && [ -S "$qmp" ] && wait_qmp; then
    if fps_out=$(python3 "$shot_helper" "$qmp" "$out_dir" "fps" "$fps_pairs" "$fps_interval" 0 2>>"$out_dir/qmp.err"); then
        read -r _ fps_pairs_seen fps_changed fps_mean <<<"$(printf '%s\n' "$fps_out" | grep '^diffsum' | tail -1)"
    fi
fi

mk_line() { awk -F'\t' -v k="$1" '$1==k { printf "%s@%ss(off %s)", $1, $3, $2; exit }' "$markers_tsv"; }
summary=""
for key in loader jumping darwin pages mac lsd frames panic static_fault; do
    line=$(mk_line "$key")
    [ -n "$line" ] && summary="$summary $line"
done
printf 'run\trc\twall_s\tserial_bytes\tserial_sha256\thome_at\thome_png\tmarkers\tfps_pairs\tfps_changed\tfps_mean_diff\n' > "$summary_txt"
printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
    "$label" \
    "$qrc" "$wall" "$serial_bytes" "$serial_sha" "${home_at:-0}" "${home_json:-none}" \
    "${summary# }" "$fps_pairs_seen" "$fps_changed" "$fps_mean" >> "$summary_txt"

printf 'bench: rc=%s wall=%ss serial=%sB sha256=%s\n' "$qrc" "$wall" "$serial_bytes" "$serial_sha"
printf 'bench: markers%s\n' "${summary:- none}"
if [ "$home_at" != 0 ]; then
    printf 'bench: home +%ss %s lit=%s sha256=%s\n' "$home_at" "$(awk '{print $1}' <<<"$home_json")" "$(awk '{print $2}' <<<"$home_json")" "$(awk '{print $3}' <<<"$home_json")"
else
    printf 'bench: home not reached (threshold bytes>=%s lit>=%s)\n' "$home_bytes" "$home_lit"
fi
printf 'bench: fps changed_pairs=%s/%s mean_diff=%s\n' "$fps_changed" "$fps_pairs_seen" "$fps_mean"
printf 'bench: summary %s\n' "$(tail -1 "$summary_txt")"

if [ "$qrc" -ne 0 ] && [ "$keep" -eq 0 ] && [ "$qrc" -ne 124 ] && [ "${home_at:-0}" = 0 ]; then
    log "run failed (rc=$qrc); scratch kept in $out_dir"
else
    log "scratch kept in $out_dir"
fi
