# P2.5 measurement baseline: bench.sh, TCG control, xlt starting point

Status: final.  TCG home-screen reproduction succeeded once (attempt 2, with the documented load/timing deviations); the xlt starting point is measured.

## 1. Scope and environment

- Repo commit for the engine baseline: `ac3f3a25360d6e816c831d72557cfe851745a4d3`
  (`feat(xlt): implement 128-bit pair CASP atomics`, parent `e0b4383`).
  Built from a clean `git archive` snapshot in
  `/data2/xlt-work/t198/verify` (753 files, `make -j16`, no worktree WIP).
- Host: 32-thread Xeon E5-2698B v3.  Other load during these runs came from
  an unrelated Windows VM (`qemu-system-x86_64`, vfio, ~230% CPU), another
  teammate's xlt `-M xlt` 7G run, and gcc builds; per-run `uptime` is recorded
  with each measurement.  TCG boot wall time is sensitive to this load
  (frames marker moved from ~346 s in the frozen baseline to ~560 s here).
- QEMU for TCG: pristine build `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`
  (upstream 8.2.2, no xlt patches).
- QEMU for the xlt run: built from the `ac3f3a2` snapshot with
  `xlt/qemu/build-xlt.sh` (pristine tarball sha256 `847346c1…` plus the two
  repo patches); binary path recorded below.

## 2. bench.sh

`xlt/qemu/p2/bench.sh` (SPDX MIT, `shellcheck -S warning` clean) runs one
already-assembled QEMU command line and measures it:

```
bench.sh --out DIR --serial FILE --qmp SOCK --timeout SEC \
         (--cmd-file FILE | --cmd STRING) \
         [--shot-start 40] [--shot-every 15] [--max-shots 10] \
         [--home-bytes 30000] [--home-lit 0.005] \
         [--fps-interval 1.0] [--fps-pairs 4] [--keep]
```

The caller supplies the command; QEMU must already contain
`-serial file:<serial>` and `-qmp unix:<sock>,server,nowait`.  bench.sh:

- tails the serial log every 0.25 s and records the first occurrence of the
  markers `loader`, `jumping`, `darwin`, `pages`, `mac`, `lsd`, `frames`,
  `panic`, `static_fault` into `markers.tsv` (byte offset + elapsed seconds);
- starts QMP screendumps `--shot-start` seconds after the `frames` marker,
  every `--shot-every` seconds; each shot is decoded to a cropped
  1125x2436 PNG, with lit fraction (max channel > 32) and sha256 saved to
  `shots.tsv`;
- declares the home screen when the PNG is at least `--home-bytes` and the
  lit fraction is at least `--home-lit`, then immediately takes
  `--fps-pairs` screenshot pairs at `--fps-interval`, reports the fraction
  of pair transitions whose pixels changed (and the mean changed-pixel
  fraction), and stops the guest;
- writes `summary.txt` with rc, wall time, serial bytes+sha256, markers,
  home time/bytes/lit/sha, and fps; also prints matching `bench:` lines.

An explicit `--cmd-file` keeps the measured QEMU command reproducible and
lets the report quote it verbatim.

## 3. TCG control run

Recipe (BOOT-BASELINE §3; 4 vCPU, 12 GiB, EDK2 2024.02 64 MiB pflash pair,
vvfat ESP as virtio-blk, 1440 s payload via `-device loader` at
0xF0000000, file-backed RAM, virtio tablet/keyboard, ramfb, no display):

```
qemu-system-aarch64 -M virt,gic-version=3,memory-backend=ram \
  -cpu cortex-a76 -smp 4 -m 12G -accel tcg,tb-size=1536 \
  -drive if=pflash,format=raw,readonly=on,file=efi64.fd \
  -drive if=pflash,format=raw,file=vars.fd \
  -drive file=fat:rw:<esp>,format=raw,if=virtio,readonly=off \
  -device loader,file=payload.bin,addr=0xF0000000,force-raw=on \
  -object memory-backend-file,id=ram,size=12884901888,\
mem-path=ram.img,share=on \
  -global virtio-mmio.force-legacy=false \
  -device virtio-tablet-device,id=tablet \
  -device virtio-keyboard-device,id=keys -device ramfb \
  -display none -serial file:<serial> \
  -monitor unix:<mon>,server,nowait -qmp unix:<qmp>,server,nowait -no-reboot
```

Assets: `efi64.fd` sha256 `d37119b2…` (67,108,864 B), vars seed `4e51be77…`,
payload `74a987b8…` (19,969,368 B, cmdline `loader_return_after=1440
epoch=… virtio_input=1 cpus=4 fb_beat=0`), ESP `90635665…`/`8e918e04…`,
12 GiB sparse `ram.img` freshly copied per attempt.

| attempt | rc | wall | serial | markers (elapsed) | home | note |
|---|---|---|---|---|---|---|
| 1 (04:00) | 124 (timeout 700 s) | 710.4 s | 1,141,297 B sha `b4334826…` | frames @511.7 s | not reached | spinner/black shots; SpringBoard restarted |
| 2 (04:16) | killed by operator | ~940 s | 1,154,306 B sha `0bf0cff1…` | loader 7.29, jumping 7.58, darwin 8.70, pages 8.98, mac 9.54, lsd 12.56, frames 559.6 | **+725.57 s**, 322,165 B lit 0.4324 sha `95c7db39…` | screenshot matches baseline size/lit (322,078 B / 0.4339) but not the exact PNG sha; fps pair 1/1 changed (0.4368 changed-pixel fraction) |
| 3 (04:36) | 0 (guest panic/exit) | 706.4 s | 942,158 B sha `d53e82dc…` | loader 7.29, jumping 7.86, darwin 8.97, pages 9.26, mac 9.81, lsd 12.84, frames 572.3 | not reached | spinner (lit 0.0107) then SpringBoard panic; QEMU exited rc0, no home |
| 4 (05:22) | aborted | — | (partial, 257,360 B before abort) | frames not reached | — | `/data2` filled up (four sparse 12 GiB `ram.img` copies at ~5 GiB allocated each + PPM shots); QEMU got SIGBUS and bench.sh could not write its summary |

Notes:

- The frozen BOOT-BASELINE reference is 486.96 s to home, 322,078 B
  screenshot, lit 0.4339, sha256 `08fd041d…`, serial ~627,800 B.
- Attempt 2 reached the same home-screen milestone (PNG 322,165 B,
  lit 0.4324) but at 725.57 s because of host load; the serial is larger
  (1.15 MB vs 0.63 MB) because SpringBoard/widget logging continues while
  the screen is up.  The exact PNG sha differs from the baseline snapshot
  because the home screen is animated (clock/widgets), so the byte-size and
  lit-fraction are the stable comparison, not the sha.
- The known ~40% HomeScreen race was observed: attempt 1 stayed on the
  spinner (lit 0.0107) and SpringBoard restarted; attempt 3 panicked during
  the same window.  Attempt 2 is the one successful home-screen run.
- Exact BOOT-BASELINE numbers were **not** reproduced under the current
  host load: attempt 2 took 725.57 s to home (reference 486.96 s), its
  serial was 1,154,306 B (reference ~627,800 B), and the home PNG sha256 is
  `95c7db39…` rather than `08fd041d…`.  The home-screen **milestone** did
  reproduce (PNG 322,165 B vs 322,078 B, lit 0.4324 vs 0.4339); the PNG
  sha is not stable because the home UI is animated, and the extra serial
  bytes are SpringBoard/widget logging after the screen is up.  Attempts
  1–3 all reached `frames` at 512–572 s (reference ~346 s), consistent with
  the measured host load.
- Attempt 4 was lost to a full `/data2` filesystem (sparse copies still
  allocate ~5 GiB each); the disk was cleaned afterwards and only the
  saved serial/screenshots are kept.
- Attempt 2's `summary.txt` was lost when the operator stopped the guest by
  pid (the bench process was accidentally killed by a `pgrep -f` pattern
  match), but its complete evidence is preserved: `markers.tsv`,
  `shots.tsv` (shot 9 = home), the 1,154,306-byte serial log (sha
  `0bf0cff1…`), and a manual one-second fps pair (0/1 vs 1/1 changed
  pixels, 0.4368 changed fraction).  The reconstructed summary is
  `t198 143 930.3 1,154,306 0bf0cff1… 725.57 322165/0.4324/95c7db39…
  markers… 1 1 0.4368`.- `pkill`/`pgrep -f` with a pattern that appears in the shell's own
  command line is dangerous here; kill QEMU by explicit PID only.

## 4. xlt starting point

Engine snapshot `ac3f3a2`, QEMU built from the same clean archive with
`xlt/qemu/build-xlt.sh`:

- QEMU: `/data3/xlt-work/t198/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`,
  113,319,792 B, sha256 `b16beaf5af666e2a25efee7955a2d7d81973b8384d1447c4700a2de97fbdd177`
  (`-M xlt` reported as "P2.4", `-accel` lists xlt/tcg).
- libxlt linked into QEMU: /data2/xlt-work/t198/verify/xlt/build/qemu/libxlt.a,
  sha256 `578f3055b6b685f8707b5d629ab10f2bbc6cc015f55dbe991880d3e50ee70686`.
- CLI xlt: 11,692,136 B, sha256 `76bbcd38e1f6d502b445e9764a94cb2e7f9ca336c995741d55e4cc86dddf8f47`;
  `make -C xlt test` PASS, 22 test binaries.
- Run: 1 vCPU, 7G, DEBUG 64M pflash pair (fresh vars), vvfat ESP
  (`/data2/xlt-work/t133/esp`), 1440 s payload at 0xF0000000, timeout 2400 s.

```
/data3/xlt-work/t198/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64   -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G   -drive if=pflash,format=raw,readonly=on,file=QEMU_EFI_64M.fd   -drive if=pflash,format=raw,file=vars-run.fd   -drive file=fat:rw:.../t133/esp,format=raw,if=none,id=esp0   -device virtio-blk-device,drive=esp0   -device loader,file=payload.bin,addr=0xF0000000,force-raw=on   -display none -serial file:serial.log   -qmp unix:qmp.sock,server,nowait -no-reboot
```

Result: rc=70 at wall **1732.28 s**, serial **30,968 B** sha256
`1794b7764c977c7875eb78be2100459ad498925657f8bca398e2c15228bfcda9`.
The first 26,628 B are byte-identical to the frozen TCG prefix
(sha256 `cf8a777b…`).  Markers: `== XNULOADER v3 ==` at 535.33 s
(offset 25,318), `jumping to f745d4a8` at 690.40 s (26,607), first
`Darwin Kernel Version 22.5.0` line at 1104.55 s (26,628),
`vm_page_bootstrap` at 1375.45 s (26,870).  The engine then stopped at:

```
xlt: unsupported P2 instruction 0ea19402 at fffffff007853e04
```

`0x0ea19402` decodes as `mla v2.2s, v0.2s, v1.2s` (AdvSIMD three-same
MLA, 32-bit lanes); the address is kernel `__TEXT` + 0x84FE04, nearest
symbol `_compute_averunnable+0x28`.  There is no home screen: the guest
stalls at this trap and QEMU exits rc70, so no screenshot/fps pair exists
for the xlt run (shots.tsv empty).

Starting-point comparison (same payload/firmware; TCG successful home run
from §3; `frames`/home not reached by xlt):

| milestone | TCG run 2 (elapsed) | xlt (elapsed) | ratio |
|---|---|---|---|
| `== XNULOADER v3 ==` | 7.29 s | 535.33 s | ~73x |
| `jumping to f745d4a8` | 7.58 s | 690.40 s | ~91x |
| first `Darwin Kernel Version` | 8.70 s | 1104.55 s | ~127x |
| `vm_page_bootstrap` | 8.98 s | 1375.45 s | ~153x |
| home screen | 725.57 s | never (tail: `_compute_averunnable`) | — |
| serial bytes | 1,154,306 | 30,968 | — |

So the current engine does pass Darwin and reaches `vm_page_bootstrap`
under `-M xlt`, but it is ~100–150x slower than TCG to each milestone and
stops on the next missing SIMD instruction (`mla v2.2s`) before the
window server/home screen.  This is the P2.5 starting point; note the
task text expected a kernel "static fault" stop, while the actual current
stop is this unsupported SIMD instruction (no static-fault message was
emitted).

## 5. Known deviations and limits

- TCG wall times here are not comparable one-to-one with BOOT-BASELINE
  because of host load; per-run `uptime` is recorded and the marker table
  gives the internal boot structure.
- Home-screen PNG sha256 is not stable across runs (animated UI); compare
  size/lit and markers instead.
- bench.sh requires a command file that already contains the serial and QMP
  arguments; it does not construct the QEMU command line itself.
- A full `cp --sparse=always` of the 12 GiB `ram.img` allocates ~5 GiB on
  /data2; only one copy should exist at a time.  The QMP screenshots are
  8.2 MB PPM + PNG per shot, so long shot sequences need cleanup too.
- The xlt run's actual stop is `mla v2.2s` (`0x0ea19402`), not the "static
  fault" mentioned in the task text; no static-fault message was seen.

## 6. Artifacts

- `/data2/xlt-work/t198/tcg/{cmd3.txt,serial3.log,out3/}` (attempt 3),
  `{cmd2.txt,serial2.log,out2/}` (attempt 2), `{cmd.txt,serial.log,out/}`
  (attempt 1)
- `/data2/xlt-work/t198/verify` (clean `ac3f3a2` snapshot)
- `/data3/xlt-logs/t198/` (bench stdout/stderr, if copied)
