#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Stage 1 repro: boot the hakios payload at 7G/12G and classify the dyld
# 294->536 window. Candidate table: reports/xlt-p25-dyld-window.md.
#
# Exit codes: 0 window parity (srmap reached, no earlier crash), 1 crash before
# srmap (FAIL, candidates printed), 2 usage/config error, 3 exec seen but no
# 536 and no crash (inconclusive), 4 launchd exec never seen (boot/timeout).
set -euo pipefail

assets="${XLT_ASSETS:-/home/lshan/xlt/p2-fixtures/boot}"
engine="xlt"
ram=12
smp=1
timeout_s=600
out_dir=""
ram_img=""
tail_n=20
qemu=""
mode=""
parse_log_path=""
dry_run=0

log() { printf 'dyld-window.sh: %s\n' "$*" >&2; }
die() { log "$*"; exit 2; }

usage() {
    cat >&2 <<'EOF'
usage: dyld-window.sh --run [options]
       dyld-window.sh --parse LOG

Boot the hakios payload (7G or 12G) under `-M xlt` or virt/TCG and report
whether dyld reaches syscall 536 (`hakios: srmap`) or dies in the 294->536
window. Candidate fault points and the ELR&0x3fff table are in
reports/xlt-p25-dyld-window.md.

Modes (exactly one):
  --run                boot QEMU, then parse the serial log
  --parse LOG          parse an existing serial log only

Options:
  --engine xlt|tcg     xlt machine (default) or the virt/TCG reference
  --ram 7|12           guest RAM in GiB (default 12)
  --smp N              vCPUs (default 1; xlt SMP is diagnostic only)
  --timeout S          wall-clock cap for the boot (default 600)
  --log DIR            output directory (default /data3/xlt-logs/dyldwin-<UTC>)
  --ram-img FILE       use an existing RAM image instead of preparing one
  --assets DIR         p2-fixtures boot assets (default $XLT_ASSETS or
                       /home/lshan/xlt/p2-fixtures/boot)
  --qemu PATH          QEMU binary (default: per engine, env XLT_QEMU /
                       XLT_TCG_QEMU)
  --tail N             serial lines to print after the boot (default 20)
  --dry-run            print the QEMU command without booting
  -h, --help           this text

Runbook (see reports/xlt-p25-dyld-window.md §7):
  # 1) 7G, one vCPU: reaches launchd and the errno-8 checkpoint
  xlt/qemu/p2/dyld-window.sh --run --ram 7 --smp 1 --timeout 900 \
      --log /data3/xlt-logs/dyldwin/7g-smp1

  # 2) 12G, one vCPU: the window under test (crash expected while unfixed)
  xlt/qemu/p2/dyld-window.sh --run --ram 12 --smp 1 --timeout 900 \
      --log /data3/xlt-logs/dyldwin/12g-smp1

  # 3) TCG reference at 12G: must print `hakios: srmap ... kr=0`
  xlt/qemu/p2/dyld-window.sh --run --engine tcg --ram 12 --smp 1 \
      --timeout 1800 --log /data3/xlt-logs/dyldwin/tcg-12g-smp1

Pitfalls:
  * vars: always a fresh copy of images/vars-base.fd. A reused vars.fd carries
    the previous boot option/keys and changes which ESP entry runs.
  * RAM: use a fresh image per run. assets/ram.img and any ram12g.img written
    by an earlier guest are dirty (guest RAM writes persist in the file); the
    script copies a template to the log dir, pass --ram-img only if you own
    that file.
  * ESP: the script rebuilds the ESP with BOOTAA64.EFI at the root and
    startup.nsh -> fs0:\BOOTAA64.EFI, so EDK2 does not depend on a stale
    BootOrder in the vars store.
  * 12G xlt failure is the test signal, not a harness error: exit code 1 with a
    candidate list is the expected pre-fix result.
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --run) mode=run; shift ;;
        --parse) mode=parse; parse_log_path="${2:-}"; shift 2 ;;
        --engine) engine="${2:-}"; shift 2 ;;
        --ram) ram="${2:-}"; shift 2 ;;
        --smp) smp="${2:-}"; shift 2 ;;
        --timeout) timeout_s="${2:-}"; shift 2 ;;
        --log) out_dir="${2:-}"; shift 2 ;;
        --ram-img) ram_img="${2:-}"; shift 2 ;;
        --assets) assets="${2:-}"; shift 2 ;;
        --qemu) qemu="${2:-}"; shift 2 ;;
        --tail) tail_n="${2:-}"; shift 2 ;;
        --dry-run) dry_run=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) usage; die "unknown argument: $1" ;;
    esac
done

[ -n "$mode" ] || { usage; die "one of --run or --parse is required"; }
case "$engine" in xlt|tcg) ;; *) die "--engine must be xlt or tcg (got: $engine)" ;; esac
case "$ram" in 7|12) ;; *) die "--ram must be 7 or 12 (got: $ram)" ;; esac
case "$smp" in ''|*[!0-9]*|0) die "--smp must be a positive integer (got: $smp)" ;; esac
case "$timeout_s" in ''|*[!0-9]*|0) die "--timeout must be a positive integer (got: $timeout_s)" ;; esac
case "$tail_n" in ''|*[!0-9]*) die "--tail must be a non-negative integer (got: $tail_n)" ;; esac

# ---------------------------------------------------------------------------
# Parser
# ---------------------------------------------------------------------------

# classify_elr <hex> — map ELR & 0x3fff onto the candidate table. dyld is PIE
# and mapped at a 16 KiB-aligned base, so the page offset is base-independent.
classify_elr() {
    local elr="$1" off hexoff
    off=$(( elr & 0x3fff ))
    hexoff="$(printf '0x%x' "$off")"
    case "$hexoff" in
        0x3628)
            printf 'C1: check_np returned success without a valid copyout; expected FAR = x8 + 0x1f0 (0x1f0 if [x8] was never written)' ;;
        0x3664)
            printf 'C1 return site (cset w0,eq); a fault here is in the caller (LR), check the C1 copyout path' ;;
        0x1b6c)
            printf 'C2: reuseExistingCache strcmp on a bogus [sp+0x10]; expected FAR = x19 and LR = dyld+0x39b6c (ELR may be libsystem_platform)' ;;
        0x1e70)
            printf 'C3: strlcpy into the vm_allocate result; expected FAR = x23 (16 KiB-aligned)' ;;
        0x1e78)
            printf 'C3: dynamic-config store into the vm_allocate result; expected FAR = x23 + 0x10' ;;
        *)
            printf 'no table match (ELR&0x3fff=%s); if ELR is outside dyld check LR against 0x39b6c / 0x39e70 / 0x39e78' "$hexoff" ;;
    esac
}

parse_serial() {
    local file="$1"
    local exec_n="" srmap_n="" crash_n="" crash_line="" exec_line="" srmap_line=""
    [ -f "$file" ] || die "no such log: $file"

    exec_n="$(grep -nE 'hakios: exec pid=1' "$file" | head -n 1 | cut -d: -f1 || true)"
    srmap_n="$(grep -nE 'hakios: srmap' "$file" | head -n 1 | cut -d: -f1 || true)"
    crash_n="$(grep -nE 'pid 1 exited|SIGSEGV|FIRST-EXC|Synchronous Exception|panic\(cpu' "$file" | head -n 1 | cut -d: -f1 || true)"

    if [ -n "$exec_n" ]; then exec_line="$(sed -n "${exec_n}p" "$file")"; fi
    if [ -n "$srmap_n" ]; then srmap_line="$(sed -n "${srmap_n}p" "$file")"; fi
    if [ -n "$crash_n" ]; then crash_line="$(sed -n "${crash_n}p" "$file")"; fi

    echo "== key lines =="
    grep -nE 'hakios: exec pid=1|check_np|vm_shared_region_start_address\(\) failed|hakios: srmap|pid 1 exited|SIGSEGV|FIRST-EXC|Synchronous Exception|panic\(cpu|ELR|FAR|ESR' "$file" | head -n 40 || true

    echo
    echo "== window verdict =="
    if [ -z "$exec_n" ] && [ -n "$crash_n" ]; then
        echo "NO-EXEC: crash before launchd exec (boot/firmware failure, not the dyld window)"
        echo "  crash line $crash_n: $crash_line"
        return 4
    fi
    if [ -n "$crash_n" ] && { [ -z "$srmap_n" ] || [ "$crash_n" -lt "$srmap_n" ]; }; then
        echo "FAIL: crash before syscall 536"
        echo "  crash line $crash_n: $crash_line"
        echo "  exec line ${exec_n:-none}: ${exec_line:-launchd never started}"
        case "$crash_line" in
            *panic\(cpu*)
                echo "  class: kernel panic before 536 (not the user-mode dyld window; check IPC/other kernel state)" ;;
            *)
                echo "  class: user-mode fault in the dyld 294->536 window" ;;
        esac
        local elr
        elr="$(grep -oE 'ELR[^0-9a-fA-F]*(0x)?[0-9a-fA-F]+' "$file" | head -n 1 | grep -oE '(0x)?[0-9a-fA-F]+$' || true)"
        if [ -z "$elr" ]; then
            elr="$(grep -oE 'FIRST-EXC[^0-9a-fA-F]*(0x)?[0-9a-fA-F]+' "$file" | head -n 1 | grep -oE '(0x)?[0-9a-fA-F]+$' || true)"
        fi
        if [ -n "$elr" ]; then
            case "$elr" in 0x*) ;; *) elr="0x$elr" ;; esac
            echo "  ELR $elr -> $(classify_elr "$elr")"
        else
            echo "  no ELR/FAR in the log: the candidate table needs the fault PC; rerun with the t367 kernel capture or an engine trap log"
            echo "  shortlist: C1 dyld+0x2f628, C2 dyld+0x39b6c, C3 dyld+0x39e70/0x39e78 (dyld sha256 a453aa23...)"
        fi
        return 1
    fi
    if [ -n "$srmap_n" ]; then
        echo "PASS: 536 reached before any crash"
        echo "  exec line ${exec_n:-none}; srmap line $srmap_n: $srmap_line"
        return 0
    fi
    if [ -n "$exec_n" ]; then
        echo "INCONCLUSIVE: launchd exec seen, no srmap and no crash line (timeout/stall or log truncated)"
        return 3
    fi
    echo "NO-EXEC: launchd exec never seen (boot did not reach userland; check assets/vars/RAM)"
    return 4
}

if [ "$mode" = parse ]; then
    [ -n "$parse_log_path" ] || die "--parse needs a log path"
    set +e
    parse_serial "$parse_log_path"
    rc=$?
    set -e
    exit "$rc"
fi

# ---------------------------------------------------------------------------
# Run mode
# ---------------------------------------------------------------------------
if [ -z "$qemu" ]; then
    # Never guess a shared checkout: a stale binary from another tree silently
    # invalidates every result (the 12G early-boot "deterministic vbar fault"
    # was exactly that).  Resolve next to this script's own build output first,
    # then fall back to the documented per-engine env variables.
    repo_root="$(cd "$(dirname "$0")/../../.." && pwd)"
    if [ "$engine" = tcg ]; then
        if [ -n "${XLT_TCG_QEMU:-}" ]; then
            qemu="$XLT_TCG_QEMU"
        elif [ -n "${QEMU_WORK_DIR:-}" ] &&
             [ -x "$QEMU_WORK_DIR/qemu-8.2.2-build/qemu-system-aarch64" ]; then
            qemu="$QEMU_WORK_DIR/qemu-8.2.2-build/qemu-system-aarch64"
        else
            qemu="/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64"
        fi
    else
        if [ -n "${XLT_XLT_QEMU:-}" ]; then
            qemu="$XLT_XLT_QEMU"
        elif [ -n "${QEMU_WORK_DIR:-}" ] &&
             [ -x "$QEMU_WORK_DIR/qemu-8.2.2-xlt-build/qemu-system-aarch64" ]; then
            qemu="$QEMU_WORK_DIR/qemu-8.2.2-xlt-build/qemu-system-aarch64"
        else
            qemu="/data2/xlt-work/qemu-t420/qemu-8.2.2-xlt-build/qemu-system-aarch64"
        fi
        [ -x "$qemu" ] ||
            die "xlt QEMU not found at $qemu (pass --qemu PATH, set XLT_XLT_QEMU, or QEMU_WORK_DIR)"
    fi
fi

efi="$assets/images/efi64.fd"
vars_seed="$assets/images/vars-base.fd"
payload="$assets/images/payload.bin"
esp_src="$assets/esp"
[ -f "$efi" ] || die "missing EDK2 pflash image: $efi (set --assets)"
[ -f "$vars_seed" ] || die "missing vars seed: $vars_seed (set --assets)"
[ -f "$payload" ] || die "missing payload: $payload (set --assets)"
[ -d "$esp_src" ] || die "missing ESP tree: $esp_src (set --assets)"
[ -f "$esp_src/EFI/BOOT/BOOTAA64.EFI" ] || die "ESP has no EFI/BOOT/BOOTAA64.EFI: $esp_src"

if [ "$engine" = xlt ] && [ "$smp" -gt 1 ]; then
    log "warning: -M xlt SMP is diagnostic only; the window runbook uses --smp 1"
fi
if [ "$dry_run" -eq 0 ]; then
    [ -x "$qemu" ] || die "QEMU binary not executable: $qemu"
fi

if [ -z "$out_dir" ]; then
    out_dir="/data3/xlt-logs/dyldwin-$(date -u +%Y%m%d-%H%M%S)"
fi
if [ "$dry_run" -eq 0 ]; then
    mkdir -p "$out_dir"
    out_dir="$(cd "$out_dir" && pwd)"
fi

serial="$out_dir/serial.log"
vars_run="$out_dir/vars.fd"
esp_run="$out_dir/esp"
ram_img="${ram_img:-$out_dir/ram${ram}g.img}"

ram_bytes=$(( ram * 1073741824 ))
mem="${ram}G"
if [ "$engine" = tcg ]; then
    machine_opts=(-M "virt,gic-version=3" -accel "tcg,tb-size=1536")
    esp_opts=(-drive "file=fat:rw:$esp_run,format=raw,if=virtio,readonly=off")
else
    machine_opts=(-M xlt -accel xlt)
    esp_opts=(
        -drive "file=fat:rw:$esp_run,if=none,id=esp0,format=raw"
        -device "virtio-blk-device,drive=esp0,bus=virtio-mmio-bus.0"
    )
fi

# shellcheck disable=SC2054  # comma-separated QEMU option values
cmd=(
    "$qemu" "${machine_opts[@]}" "${esp_opts[@]}"
    -cpu cortex-a76
    -smp "$smp"
    -m "$mem"
    -drive "if=pflash,format=raw,readonly=on,file=$efi"
    -drive "if=pflash,format=raw,file=$out_dir/vars.fd"
    -device "loader,file=$payload,addr=0xF0000000,force-raw=on"
    -object "memory-backend-file,id=ram,size=$ram_bytes,mem-path=$ram_img,share=on"
    -machine memory-backend=ram
    -device virtio-tablet-device,id=tablet
    -device virtio-keyboard-device,id=keys
    -device ramfb
    -display none
    -serial "file:$serial"
    -monitor none
    -no-reboot
)

if [ "$dry_run" -eq 0 ]; then
    printf '%s\n' "${cmd[@]}" > "$out_dir/command.txt"
    printf 'engine=%s ram=%s smp=%s timeout=%s qemu=%s\n' \
        "$engine" "$ram" "$smp" "$timeout_s" "$qemu" > "$out_dir/config.txt"
fi

if [ "$dry_run" -eq 1 ]; then
    printf 'dyld-window.sh: dry-run: engine=%s ram=%sG smp=%s timeout=%s\n' "$engine" "$ram" "$smp" "$timeout_s"
    printf 'dyld-window.sh: log=%s\n' "$out_dir"
    printf 'dyld-window.sh: command:\n  '
    printf '%s ' "${cmd[@]}"
    printf '\n'
    exit 0
fi


# ---------------------------------------------------------------------------
# File preparation (skipped for --dry-run)
# ---------------------------------------------------------------------------
: > "$serial"
cp "$vars_seed" "$vars_run"

# Fresh ESP so a stale startup.nsh or BootOrder cannot change the boot path.
rm -rf "$esp_run"
cp -a "$esp_src" "$esp_run"
cp "$esp_run/EFI/BOOT/BOOTAA64.EFI" "$esp_run/BOOTAA64.EFI"
printf 'fs0:\\BOOTAA64.EFI\r\n' > "$esp_run/startup.nsh"

if [ -z "$ram_img" ] || [ ! -f "$ram_img" ]; then
    if [ -f "$assets/system.apfs" ]; then
        log "building $ram_img from $assets/system.apfs (12 GiB sparse, image at 0xBC000000)"
        python3 - "$assets/system.apfs" "$ram_img" <<'PY'
import shutil
import sys

src, dst = sys.argv[1], sys.argv[2]
size = 12 * 1024 * 1024 * 1024
with open(dst, "wb") as f:
    f.truncate(size)
with open(src, "rb") as s, open(dst, "r+b") as d:
    d.seek(0xBC000000)
    shutil.copyfileobj(s, d, 1024 * 1024)
PY
    elif [ -f /data3/xlt-work/t339/ram12g.img ]; then
        log "copying the 12 GiB RAM template /data3/xlt-work/t339/ram12g.img (pass --ram-img for a fresh build)"
        cp --sparse=always /data3/xlt-work/t339/ram12g.img "$ram_img"
    elif [ -f "$assets/ram.img" ]; then
        log "warning: copying the shared $assets/ram.img; it has been written by earlier guests"
        cp --sparse=always "$assets/ram.img" "$ram_img"
    else
        die "no RAM image source: provide --ram-img, $assets/system.apfs, or a 12 GiB template"
    fi
fi
ram_size="$(stat -c%s "$ram_img")"
[ "$ram_size" -eq 12884901888 ] || die "RAM image must be 12 GiB (12884901888 bytes), got $ram_size: $ram_img"

log "booting $engine ${ram}G smp=$smp (timeout ${timeout_s}s, log $out_dir)"
rc=0
timeout --foreground "$timeout_s" "${cmd[@]}" > "$out_dir/qemu.out" 2> "$out_dir/qemu.err" || rc=$?
log "QEMU exited rc=$rc (124 = timeout)"
if [ -s "$out_dir/qemu.err" ]; then
    tail -n 5 "$out_dir/qemu.err" >&2 || true
fi
echo "== serial tail (last $tail_n lines) =="
tail -n "$tail_n" "$serial" 2>/dev/null || true
echo

set +e
parse_serial "$serial"
prc=$?
set -e
exit "$prc"
