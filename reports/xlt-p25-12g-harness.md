# xlt P2.5 — 12G capture harness: ESP `startup.nsh`, 30 s screendumps, single instance

Task t308. Goal: make the 12G `-smp 4` re-run capture deterministic after t307's
first xlt 12G run landed in the EFI Shell (stock ESP has no `startup.nsh`; xlt
`-M xlt` did not expose TCG's `Boot0001 "UEFI Misc Device"`). No xlt/src edits,
no commits; scripts live under `/data2/xlt-work/t306/`.

## Deliverables

- `boot12g-capture.sh` — `/data2/xlt-work/t306/boot12g-capture.sh`
  (single entry, `--machine=virt|xlt`, fresh sha-pinned 12 GiB image, ESP
  variant selection, 30 s QMP screendumps with size/lit/sha/status, serial
  markers, 2 KB serial tail, timeout + cleanup, single-instance pgrep guard).
- Logs: `/data3/xlt-logs/t308/` (`virt/`, `xlt/`, `virt-nostartup/`,
  `xlt-nostartup/`, plus archived first attempts).
- Gate proof (exact task command):
  `bash boot12g-capture.sh /data3/xlt-logs/t308/virt 180 --machine=virt`
  → **PASS** `payload takeover +9s; serial=217149B shots=3`.

## ESP variant and `startup.nsh`

`boot12g-capture.sh` copies `p2-fixtures/boot/esp` to `OUT/esp` and, by default,
writes:

```
fs0:\BOOTAA64.EFI
```

Because the task-specified root path requires the loader at the ESP root, the
script also mirrors `EFI/BOOT/BOOTAA64.EFI` to `esp/BOOTAA64.EFI` — byte-identical,
sha256 `90635665281d979de65cc178bb20b409a54ab395d1a0ac0f6d533090b489643a` verified
on every run (only `EFI/BOOT/BOOTAA64.EFI` is checked; the mirror copy has the
same sha). Every run keeps a no-`startup.nsh` control (`--no-startup`, which
also removes the root mirror).

Note: t307 used `fs0:\EFI\BOOT\BOOTAA64.EFI` with no root copy; that also works
(Shell executes the loader directly). The t308 form matches the task text and
works on both machines (see below).

### Can `vars.fd`'s `Boot0001` boot the guest alone?

No, not reliably — and `vars-base.fd` does not even contain it:

- `grep -a 'Boot0001' vars-base.fd` → 0 hits; `'UEFI Misc Device'` → 0 hits.
- Control run **TCG** `--no-startup` (90 s): payload took over **+9 s**, i.e.
  EDK2's own firmware fallback (`\EFI\BOOT\BOOTAA64.EFI` on removable media)
  booted it without any `startup.nsh` and without a vars boot option.
- Control run **xlt** `--no-startup` (120 s): serial shows
  `UEFI Interactive Shell`, `Press ESC … to skip startup.nsh`, `Shell>` — no
  payload (`serial=1639B`, screendumps stay 800×600, no loader marker). This
  reproduces t307.

So `startup.nsh` is the deterministic mechanism for xlt; relying on a vars
`Boot0001` entry is not portable (absent from the seed vars, and xlt's BDS did
not reach the firmware fallback that TCG uses).

## Gate run — TCG 12G `-smp 4`, 180 s

`/data3/xlt-logs/t308/virt/`

| item | value |
|---|---|
| ESP | `startup.nsh` = `fs0:\BOOTAA64.EFI`, loader sha `90635665…` |
| image | fresh 12 GiB sparse, APFS region sha `3c5c5300…` verified |
| launch | `-M virt,gic-version=3 -accel tcg,tb-size=1536 -smp 4 -m 12G` + ramfb/tablet/keyboard |
| markers | SHOT t000 `640×480 lit=0.0034`; **loader +9 s**; SHOT t031 `1125×2436 lit=0.0985`; SHOT t060 `1125×2436 lit=0.0107` |
| exit | `payload window captured (+70s)`, PASS, `serial=217149B shots=3` |
| tail | `serial.tail` = last 2,048 B |
| host | 32 CPUs, load 9.64 → 11.15 |

Screendumps now start **before** the payload marker (t000 at +1 s) and continue
every 30 s (t031, t060), then the loop stops two intervals after takeover so the
run does not have to boot to home.

## xlt validation — 12G `-smp 4`, 150 s

`/data3/xlt-logs/t308/xlt/` — same harness, `--machine=xlt`:

| item | value |
|---|---|
| markers | SHOT t000 640×480 (.0034); SHOT t031 800×600 (.0418); **loader +41 s**; SHOT t061/t090 1125×2436 **lit=0.0000** |
| exit | PASS `payload takeover +41s; serial=18389B shots=4` |
| notes | +41 s vs TCG's +9 s (4.5×, matches t307's +40 s); after payload the ramfb is black (`lit=0.0000`) — xlt display path known gap, not a harness bug; `serial.tail` 2 KB written |

## Harness behaviour / log layout

`OUT/` contains `command.txt`, `meta.txt` (machine/smp/mem/load before+after),
`serial.log`, `serial.tail` (last 2 KB), `markers.log` (timestamps),
`shots/tNNN.ppm` (raw P6), `qmp.err`, `qemu.{stdout,err}`.

- Single instance: `pgrep -af qemu-system-aarch64 | grep -E '-M (xlt|virt)'`
  aborts with rc 3 listing the PIDs; `XLT_ALLOW_MULTI=1` overrides. This caught a
  teammate's 7G `-M xlt` guest during the xlt control run.
- Cleanup: `trap` kills the QEMU child on EXIT/INT/TERM and writes
  `serial.tail`; timeout exits 1, setup errors 2, guard 3, payload PASS 0.
- `--ram-image=IMG` reuses an existing image; `--dry-run` prints the QEMU
  command only; `--shot-interval=N` changes the 30 s cadence.

## Known limits

- PPM at 1125×2436 is ~8.2 MB per shot (30 s cadence → ~1 GB per hour if run to
  home); compress after runs.
- The loop stops 2×interval after `XNULOADER`; use a longer `TIMEOUT` only if a
  later phase must be captured.
- Serial marker set is `XNULOADER` (loader) and `EFI Shell` (control); Darwin/
  pages/mac/lsd/frames are left to `boot.sh`/`BOOT-BASELINE.md` parsing.

## Reproduce

```bash
# gate (TCG, 180 s, must print PASS +9s and 3 shots)
bash /data2/xlt-work/t306/boot12g-capture.sh /data3/xlt-logs/t308/virt 180 --machine=virt

# xlt 12G (expect loader ~+41 s, black framebuffer after)
bash /data2/xlt-work/t306/boot12g-capture.sh /data3/xlt-logs/t308/xlt 150 --machine=xlt

# controls: TCG boots via firmware fallback, xlt needs startup.nsh
bash /data2/xlt-work/t306/boot12g-capture.sh /data3/xlt-logs/t308/virt-nostartup 90 --machine=virt --no-startup
bash /data2/xlt-work/t306/boot12g-capture.sh /data3/xlt-logs/t308/xlt-nostartup 120 --machine=xlt --no-startup
```

## Verdict

- Gate satisfied: `virt 180` → PASS, `startup.nsh` effective (no EFI Shell,
  loader +9 s), 3 screendumps, 2,048 B serial tail.
- xlt path validated: `startup.nsh` is required on xlt (control lands in the
  UEFI Interactive Shell) and yields payload takeover +41 s.
- No xlt/src changes, no commits; harness + ESP variants only under
  `/data2/xlt-work/t306/` and `/data3/xlt-logs/t308/`.

## Addendum — t309-fix review (guard + exit-status)

Two harness defects found in review, fixed in
`/data2/xlt-work/t306/boot12g-capture.sh` (version comment:
`t308 (2026-12-08) -> t309-fix (2026-12-09)`). No long run was needed.

1. **Single-instance guard false positive.** `pgrep -f 'qemu-system-aarch64'`
   matched any *command line* containing that string (bash wrapper, editor,
   `pkill -f` itself — the latter killed the test shell during this work). The
   guard now reads process names only:

   ```sh
   other_guests=$(ps -eo pid=,comm= | awk '$2 ~ /^qemu-system-aar/ {printf "%s %s\n", $1, $2}')
   ```

   `comm` is truncated to 15 chars, so `qemu-system-aar` covers every aarch64
   QEMU while the always-running libvirt x86 guest (`qemu-system-x86`) no longer
   blocks 12G runs. Tests: a bash command line containing the QEMU path → rc 0;
   a fake process named `qemu-system-aarch64` → rc 3 listing its pid.

2. **QEMU exit status was not recorded.** `wait "$QPID" || true` swallowed it.
   Cleanup now does `wait "$QPID" 2>/dev/null || rc=$?` and appends
   `qemu_exit=$rc` to `meta.txt` (deduplicated with `QRC_RECORDED`, `127`
   = already reaped suppressed). The early-death and in-loop exit branches log
   the same value, e.g. `qemu died before QMP ready (rc=1)`.

   Verification: normal 40 s TCG run → `PASS payload takeover +8s; serial=93381B
   shots=2`, `serial.tail` 2,048 B, single `qemu_exit=0` (QEMU handles SIGTERM
   cleanly). Forced `QEMU_XLT=/bin/false` → rc 2 from the harness with exactly one
   `qemu_exit=1` in `meta.txt`.

Logs: `/data3/xlt-logs/t309-fix/`, `/data3/xlt-logs/t309-fix-run2/`,
`/data3/xlt-logs/t309-fix-false{2,3}/`.
