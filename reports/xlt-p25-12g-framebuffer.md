# xlt P2.5 — 12G `-M xlt` home capture and the black screendump (t351)

Status: framebuffer path **verified working**; home **not reached** on this build because the
guest panics first. Blockers and the harness fix are below. All numbers from a clean build of
`5f60c1b` (p25-merge tip), 2026-12-10.

## Build

| artifact | value |
|---|---|
| tree | `git worktree` at `5f60c1b`, `/data3/xlt-work/t351/tree` |
| xlt binary | 16,499,336 B, sha256 `c49f81bd49579c15aa4cda3b…` |
| QEMU | `/data3/xlt-work/t351/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`, 118,015,216 B, sha256 `8b4f76d099be6cc846baa8db…` (rebuild: 1971/1971, patches 0001–0005) |
| image | fresh 12 GiB sparse from pristine `system.apfs` (APFS region sha256 `3c5c5300…`), rebuilt per run (`cp --sparse=always`) |

`-M xlt -accel xlt -cpu cortex-a76 -smp N -m 12G`, pflash `efi64.fd` + fresh `vars-base.fd`,
payload loader at `0xF0000000`, ESP with `startup.nsh` (`fs0:\BOOTAA64.EFI`), virtio-blk bus 0,
tablet/keyboard, `ramfb`, QMP socket, `-no-reboot`.

## What the screendumps show (12G, `-smp 1`, run `xlt-smp1`)

| host t | surface | lit | sha256[:16] | stage |
|---|---|---|---|---|
| 0 s | 640×480 | 0.0034 | `15e7d086f38e02fb` | QEMU placeholder (no ramfb yet) |
| 21 s | 800×600 | 0.0000 | `c3b3d73f6bbb08ab` | EDK2 console ramfb (firmware programmed it) |
| 41 s | 1125×2436 | 0.0000 | `32192932b9557618` | payload took over: **panel-size surface, black** |
| 60 s | 1125×2436 | 0.0000 | `32192932b9557618` | kernel booting, nothing drawn |
| 81 s | 1125×2436 | 0.0000 | `32192932b9557618` | still black |
| 100 s | 1125×2436 | 0.0985 | `56bab1d08bbcf8c3` | first guest pixels (boot UI) |
| panic | — | — | — | +115 s, `ipc_entry.c:247` |

Guest serial: `== XNULOADER v3 ==`, `display 1125 x 2436 at 33b5f9000` — i.e. the loader
programmed ramfb to the panel size and QEMU validated it (surface is 1,125×2,436, not the
640×480 placeholder). `-smp 4` runs behave the same up to the takeover and then panic earlier
(see below); their black 1,125×2,436 shots are before the first draw.

So the black frames are **not** "ramfb never configured": the surface is published, and pixels
appear as soon as the guest draws (0.0985 at t100 in this run). They are simply the pre-draw
window (loader +40 s, first draw ≈+80–100 s), and the old harness stopped 60 s after the loader.

## Why home is not reached (two blockers, neither is the framebuffer)

1. `-smp 4`: nested panic cascade + `psci: cpu 1 did not stop` / `THE KERNEL LEFT CORE 1
   RUNNING (the firmware says 0)`; serial 14,834 B (run `xlt2`), 0 frames marker. This matches
   the t327 SMP forensics (0/6 runs reached launchd; QMP exposes no CPU objects). XNU never
   issues PSCI `CPU_ON`, so `-smp 4` is effectively one running vCPU plus three registered.
2. `-smp 1`: the boot **reaches launchd** (`hakios: exec pid=1 path=/sbin/launchd`, MAC
   framework, BSD root, APFS) and then panics in the exec path:

   ```
   panic(cpu 0 caller 0xfffffff007aed1c0): ipc_entry.c:247 Assertion failed: MACH_PORT_VALID(new_name)
   backtrace: _ipc_entry_claim+0x19c ← _ipc_object_copyout+0x204 ← _ipc_port_copyout_send+0x44
              ← _exec_add_apple_strings+0x9b4 ← _exec_mach_imgact+0x720 ← _exec_activate_image+0x48c
              ← ___mac_execve+0x168 ← _load_init_program_at_path+0x118 ← _load_init_program+0x180
              ← _bsdinit_task+0x74
   ```

   Assert site: `0xfffffff00729f6bc` (`mov w1,#0xf7; bl _panic_with_options`), reached from the
   `tbz w8,#0` at `0xfffffff00729f5d0` after the call to `0xfffffff00733bf38`; the value under
   test is built at `0xfffffff00729f69c` (`mov w8,#0x3000000; bfi w8,w0,#0x16,#2`).
   `qemu.err` is empty (no unsupported-op exit), TCG passes the same point, so this is a silent
   semantic divergence in the exec path, not a missing translation.

Reproducibility: `-smp 1` panic reproduced 2/2 (`xlt-smp1` serial sha `3afb41a0…`,
`xlt-smp1-r2` sha `8fbef5fd…`, same panic, same backtrace; different log length only because
of SMP/nested output interleaving).

## Harness fix (`xlt/qemu/p2/xlt12g-capture.sh`, new)

`boot12g-capture.sh` stops 60 s after the loader and `boot.sh` never takes screenshots for
`--machine xlt`, so the 40–100 s pre-draw window was captured and labelled "home". The new
script:

* runs until the serial shows a **frames marker** (`frames in .* ms`), a panic, or the timeout;
* screendumps every 20 s and records `w×h lit sha`;
* stops only on real progress (`marker`/`panic`), never on a fixed timer.

Home判定规则 (report §2 of the task): **home = serial `frames in .* ms` AND a 1,125×2,436 shot
with `lit ≥ 0.30`**. A black 1,125×2,436 shot with no frames marker is *pre-draw*, not home.

Usage: `xlt/qemu/p2/xlt12g-capture.sh <smp> <out> <timeout> [ram_img]`
(QEMU override `XLT_QEMU=…`; default `/home/lshan/xlt/qemu-8.2.2-xlt-build/…`).

## Verification of the build used here

| gate | result |
|---|---|
| `make -C xlt` | clean |
| `make -C xlt test` | pass, 38 test binaries |
| `bash xlt/qemu/p2/run.sh` (with `XLT_XLT_QEMU=` this build) | PASS, incl. `p2-uaddlp` 759 B |
| `bash xlt/qemu/p1/run.sh` | PASS |

Note: `run.sh` defaults to `/home/lshan/xlt/qemu-8.2.2-xlt-build/…`, which in this session was
a stale `7b28244` build without UADDLP; that fails `p2-uaddlp` with rc=70. Setting
`XLT_XLT_QEMU` to the build under test fixes it (this is a harness default, not a regression).

## Open items / handoff

* Reproduce the docs claim "12G `-smp 4` home-screen state 22.9 s on `5f60c1b`": on this build
  the same recipe reaches loader +40 s and panics at +85–115 s; no `frames` marker exists in any
  12G xlt serial here. Need exp's original serial/markers (if it was not `-smp 1` and not a
  different image) to reconcile; until then the claim should be marked unverified.
* Blocking engine work: `ipc_entry_claim` assert (smp1) and SMP4 nested panic (t327). Both must
  be fixed before a home capture can exist; neither involves `ramfb`/`fw_cfg`/screendump timing.
