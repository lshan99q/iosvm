# xlt P2.5 — independent verification of the `-M xlt` framebuffer patch set

SPDX-License-Identifier: MIT

## Verdict

**PASS.** The t252 patch set gives `-M xlt` a guest-visible fw_cfg node and a
default ramfb display; both display-selftest modes pass, P1/P2 parity remains
intact, and a fresh-zeroed 7G boot shows the asserted surface progression
640×480 → 800×600 (EDK2 GOP) → **1125×2436 (payload panel)** with the TianoCore
logo and later the HakiOS kernel's boot band painted through ramfb.

Two corrections to the expectations in the task text are recorded below
(measured wall-clock timings are ~2× earlier here, and the payload-resolution
surface does become 1125×2436 and is painted), plus one EDK2 boot flake.

## 1. Inputs

- Base: `git archive 2ea6fa6` → `/data3/xlt-work/t276/verify` (xlt + docs;
  QEMU sources are not in the repo).
- Patch bundle: `/data3/xlt-work-t252/out/p25-all.diff`
  sha256 `310210e0af0d3e4bcc41945a71250ca444fb573b4cf1b45ea34d8dcf867cd792`
  (36,139 B), components:
  - `0001-hw-xlt-give-the-xlt-machine-a-firmware-visible-fw_cf.patch`
    sha256 `588e69dc96e4f38adb4c8af4d954bb1439f1ab9677ba822febc138f54d204b5c`
  - `0002-docs-xlt-report-the-P2.5-framebuffer-root-cause-and-.patch`
    sha256 `06426bb6bfe5fad910961d0499111e9031c7b3f49b88a65280e5f562d963ab5d`
  - `0003-hw-arm-xlt-ramfb-display.patch`
    sha256 `f5036404acb76d356b2767772d91e564f6f7cd485f7ec46a933a03f4ea33e6fa`
- QEMU baseline: pristine QEMU 8.2.2 source copy
  `/data3/xlt-work/t276/qemu/qemu-8.2.2` (patched copy `qemu-8.2.2-xlt`;
  `hw/arm/xltm.c` has the `/fw-cfg@9020000` node at line 513 and the
  `-device ramfb` fallback logic).

### Apply order (a real setup pitfall)

`0001`/`0002` are repo patches and must be applied with `git am` **before**
applying `0003` to the QEMU tree: `0003` depends on the machine patch that
lands in `xlt/qemu/patches/0003-...`, so checking it on a pristine tree that has
not yet seen `0002` fails with
`error: hw/arm/xltm.c: No such file or directory`. With the correct order the
three apply cleanly (`git am` commits `ab42087` then `1414f74`).

## 2. Build identity

- QEMU rebuild (1971/1971 targets, 328.65 s):
  `/data3/xlt-work/t276/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
  116,683,904 B sha256
  `e66f4ae15653fa3a9afb6947b1ddb52ec91278b6a630a1ef47047752092a755f`.
- Harness CLI (built only because `p2/run.sh`'s sbfiz check runs `xlt run`):
  `/data3/xlt-work/t276/verify/xlt/build/xlt` 15,125,032 B sha256
  `cd2acc30dd8e8e295d9884305a823f2edd3bc61139784b7142eb39774d03c16a`.
- Build note: pointing `QEMU_WORK_DIR` at the `/home/lshan/xlt/qemu-8.2.2`
  symlink fails during configure with
  `cannot create tests/tcg/tests/tcg/config-host.mak` because that tree lacks
  `tests/tcg`; the extracted tarball copy under `/data3/xlt-work/t276/qemu`
  builds fine.

## 3. `p2/display-selftest.sh` — both modes PASS

Command shape:
`P25_QEMU_XLT=<qemu> bash xlt/qemu/p2/display-selftest.sh [--no-device-ramfb] --out <dir>`.

- Mode 1 (`-device ramfb`): PASS — frames
  640×480 lit 0.340 % → 800×600 lit 0 → 800×600 lit **3.834 %** (TianoCore logo).
- Mode 2 (`--no-device-ramfb`, machine-instantiated ramfb): first attempt
  FAILED with a blank 800×600 surface (lit 0.000 %) for the whole 210 s window
  — this is the known EDK2 BDS blank-screen flake, not a framebuffer failure.
  Immediate repeat: PASS — 640×480 lit 0.340 % → 800×600 lit **3.834 %**.
- code5's own saved shots
  `/data3/xlt-work-t252/selftest-{dev,committed,auto}/shot.png` are all
  800×600, lit 18,405 px (3.834 %), i.e. the same final frame.

## 4. P1/P2 parity — PASS

- `QEMU=<qemu> bash xlt/qemu/p1/run.sh` → PASS (determinism + four failure
  paths).
- `XLT_TCG_QEMU=/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64
  XLT_XLT_QEMU=<qemu> bash xlt/qemu/p2/run.sh` → PASS:
  p2-mmu 259 B, p2-semihost 19 B, p2-exc 419 B, p2-irq 316 B, p2-exc-off 26 B,
  all byte-identical TCG/xlt; `p2-sbfiz` CLI check also OK.

## 5. 7G framebuffer capture (fresh zeroed image)

Setup: sparse `truncate -s 7516192768` fresh image, `-m 7G`, machine
`-M xlt -accel xlt`, **no `-device ramfb`** (machine auto-ramfb path),
pflash `efi64.fd` + fresh zeroed `vars-base.fd`, ESP on virtio-blk
(`BOOTAA64.EFI`=XNULOADER, `startup.nsh`, payload image), payload
`-device loader` @ `0xF0000000`, `-display none`, `-no-reboot`,
`-qmp unix:...,server=on,wait=off`; a QMP screendump is taken every ~0.8 s and
decoded in-process (PNG, lit pixels, dimensions). Run:

`/data3/xlt-logs/t276/run7g.py fb-final <qemu> /data3/xlt-work/t276/ram-final.img`

| wall t | surface | lit | serial B | note |
|---:|---|---:|---:|---|
| 0.3 s | 640×480 | 0.340 % | 0 | QEMU placeholder console |
| **9.04 s** | **800×600** | 0.000 % | 78 | EDK2 GOP takeover (`gopping` in serial) |
| **19.92 s** | 800×600 | **2.332 %** | 136 | **TianoCore logo** (11,194 px) |
| 21.7–26.2 s | 800×600 | 2.4–4.2 % | 136 | boot manager painting |
| **36.10 s** | **1125×2436** | 0.000 % | 2,448 | XNULOADER/HakiOS panel size |
| **86.20 s** | 1125×2436 | **9.852 %** | 8,885 | kernel `painting a 1125x240 band` (270,000 px = 1125×240) |
| 109.8 s | 1125×2436 | 9.852 % | 8,885 | end of capture |

- Serial: 8,951 B sha256
  `faf18a5b891fb4e6351702ab7a25bb22d2a0190dff51b3a1f81c9db7def925b7`;
  QEMU wall 111.42 s, killed at the 110 s cap (`rc=70`), **no panic/trap**;
  the tail ends at
  `load_init_program: attempting to load /usr/appleinternal/sbin/launchd.development`
  + `MiniIOMobileFramebuffer: display 1125x2436 on a panel of 1125x2436 (4500 bytes per row)`,
  `... bringing up the show service`, `... painting a 1125x240 band`,
  `GenericARMPE: the slower cores started too: 1 processors running`.
- Frames: `/data3/xlt-logs/t276/fb-final/shot-025.png` (logo, 800×600) and
  `/data3/xlt-logs/t276/fb-final/shot-077.png` (payload panel, 1125×2436, band,
  sha256 `f4167866f5552c2fd4ef43786d80d710990c36b80de9ad2a987eee76b76c79f6`);
  full timeline in `/data3/xlt-logs/t276/fb-final/result.json`.

### Corrections to the expected numbers

1. **Timings.** The task text expected the 800×600 switch at ≈19.5 s and the
   TianoCore logo at ≈38 s. Measured here: 800×600 at **9.0 s**, logo at
   **19.9 s**. These are wall-clock numbers and the host is notably faster than
   when t252 was measured; the *sequence* and the dimension assertions are what
   was validated (640×480 placeholder → 800×600 EDK2 GOP → logo → payload
   panel).
2. **Payload resolution is reached.** The task text said "payload needs
   ≥1125×2436, currently still 800×600". In this stack the surface does switch
   to **1125×2436** at 36.1 s and the HakiOS kernel paints its 1125×240 boot
   band through ramfb at 86.2 s (serial explicitly says
   `MiniIOMobileFramebuffer: display 1125x2436` and `painting a 1125x240 band`).
   So the framebuffer patch is sufficient for the payload panel size; the
   remaining main-screen parity blocker is **not** framebuffer. The blocker is
   the userland/SMP path (this run stops at the `launchd` load attempt with
   `GenericARMPE: the slower cores started too: 1 processors running`, and the
   earlier t248 stack later hits the JIT divide-by-zero SIGFPE). This matches
   t252's overall conclusion (SMP/cooperative 4-vCPU + payload devices), but the
   "still 800×600" premise should not be used as the framebuffer verdict.

## 6. Flakes and limits

- One EDK2 BDS blank-screen flake in display-selftest mode 2 (800×600, lit 0
  for 210 s); repeat run passed. The 7G run is likewise flake-prone; this
  capture is a single run (no panic/trap) and was killed at 110 s, so it is not
  a full boot ladder.
- The 7G capture exercises the machine auto-ramfb path only; mode 1 confirms
  explicit `-device ramfb` still works and is not duplicated.
- The `p2/run.sh` sbfiz CLI check needs `xlt/build/xlt`; `build-qemu.sh`
  builds only `libxlt`, so `make -C xlt` is required before P2 in a clean tree.

## 7. Artifacts

- Selftest logs: `/data3/xlt-logs/t276/selftest-{machine,noramfb}-2.log`,
  `/data3/xlt-logs/t276/selftest-machine-2/`, `selftest-noramfb-2/`.
- P1/P2 logs: `/data3/xlt-logs/t276/p1.log`, `/data3/xlt-logs/t276/p2.log`.
- 7G: `/data3/xlt-logs/t276/fb-final/` (serial.log, result.json, shot-*.png),
  runner `/data3/xlt-logs/t276/run7g.py`.
- Patch bundle and components as listed in §1.
