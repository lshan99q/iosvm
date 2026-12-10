<div align="center">

# IOSVM

**iOS booting in QEMU on Linux, operable from a web browser.**

[![status](https://img.shields.io/badge/status-boots%20to%20the%20home%20screen-brightgreen)]()
[![platform](https://img.shields.io/badge/host-Linux%20x86__64-blue)]()
[![guest](https://img.shields.io/badge/guest-Darwin%2016.5%20%C2%B7%20arm64-blue)]()
[![renderer](https://img.shields.io/badge/renderer-Mesa%20softpipe%20or%20host%20GL%20replay-orange)]()
[![license](https://img.shields.io/badge/license-MIT-lightgrey)](LICENSE)

[![中文文档](https://img.shields.io/badge/%E4%B8%AD%E6%96%87-README-E53935?style=for-the-badge)](README.zh-CN.md)

<img src="docs/demo/control-center.png" width="230" alt="Control Center">
<img src="docs/demo/settings-app.png" width="230" alt="Settings">
<img src="docs/demo/screen-time-from-host.png" width="230" alt="Screen Time">

<sub>Screens from a machine booted by this project. Settings and Screen Time were reached by clicking in a browser.</sub>

</div>

---

## What this is

A Darwin/XNU port that boots Apple's **iOS 16.5 user space** in QEMU on ordinary Linux, draws its
system UI, and lets you drive it from the host or a browser: taps, swipes and the software keyboard.
Nothing of Apple's is in this repository; you supply your own IPSW.

```
    browser ──► webvnc.py ──► QMP ──► virtio-tablet ──► Darwin's touch driver
       ▲                                                        │
       │                                                        ▼
    JPEG frames ◄── screendump ◄── ramfb ◄── IOMobileFramebuffer ◄── CoreAnimation
                                                       ▲
                                        Mesa softpipe ─┘  (a CPU rasteriser, hence the frame rate)
```

## What works today

| | State |
|---|---|
| Boot to the home screen | Yes, about 8 minutes, roughly 40 % of attempts |
| Launch apps, navigate inside them, swipe | Yes |
| Operate from a host shell or a browser | Yes (`tools/qemu/tap.py`, `tools/qemu/webvnc.py`) |
| Type text | Yes, as taps on the software keyboard |
| Network to the host (LAN) | Yes |
| DNS and names | No |
| Animation | About 4–7 fps on the CPU rasteriser; **13.9 fps when the host draws the frame** |
| Metal calls translated to Vulkan | Experimental, partly working (see below) |

Full state table: [`docs/state-of-the-port.md`](docs/state-of-the-port.md).

## Milestones

| Date | Milestone |
|---|---|
| 2026-10-31 | **M0**: the kernel is built on Linux from source and boots |
| 2026-10-31 | **Home screen**: SpringBoard's UI on the panel |
| 2026-11-01 | **Operated from a browser**, including typing without a keyboard service |
| 2026-11-07 | **First real glyphs** on the screen through host replay |
| 2026-11-17 | **Complete frame drawn on the host: 13.9 fps** (the delivered setting, one vCPU) |
| 2026-11-22 | Metal calls translated to the host's Vulkan (experiment): 2,000 / 2,000 frames byte-exact |
| 2026-11-23 | Desktop composites upright on the host; the two display buffers are equivalent |
| 2026-11-25 | Metal stream merged into `main`. D1/D2 (wallpaper, widgets) still open |

The complete, dated log is in [`docs/milestones.md`](docs/milestones.md).

## Performance

![Frame rate history](docs/charts/fps-history.png)

![Development dashboard](docs/charts/dashboard.png)

- `python3 docs/charts/make_chart.py` redraws `docs/charts/fps-history.png` from the measured runs.
- `python3 docs/charts/dashboard.py` redraws `docs/charts/dashboard.png`.

## Drawing the frame on the host

The CPU rasteriser is the ceiling, so the guest records its CoreAnimation GL calls, ships them over a
socket, and the host replays them on a real GL device. Measured on 2026-11-17 with the delivered
settings: 75 ms a frame, byte-identical to the baseline picture. Wall-clock figures move about ±30 %
with host load, so compare paired runs. Details: [stage 24](docs/stage24-blitfast.md).

Two things look like they should help and do not: the guest never waits for the host, and the
records are tiny (about 12 KB a frame). `virtio-gpu` is implemented end to end and gave zero gain,
so the transport was never the bottleneck.

## Open problem: multi-core

Two pinned vCPUs reach about 15.9 fps in short runs, but they still panic on scheduler locks
(`_pset0`) after minutes. Single-threaded TCG runs stable, which points at parallel vCPUs. Until a
configuration passes, the delivered setting stays at one vCPU. Full table and hypotheses:
[`docs/multicore.md`](docs/multicore.md) and [stage 27](docs/stage27-multicore.md).

## Metal translation (experiment)

An experimental path replaces the guest's Metal device and translates at the API level, recording
commands in the guest and executing them on the host's Vulkan device. A synthetic Metal client runs
at 58.3 fps median with byte-exact output, and CoreAnimation's own desktop composites execute on
the host. It is not the delivered path, and its numbers must not be compared with the 13.9 fps
CoreAnimation workload. Details: [stage 29](docs/stage29-metal-translation.md),
[ADR-013](docs/adr/ADR-013-metal-translation.md).

![A translated frame, served by webview.py](docs/demo/metal-translation-webview.png)

## Quick start

Nothing in this repository is Apple's. You supply an IPSW you obtained yourself.

```sh
git clone --recursive https://github.com/lshan99q/iosvm.git
cd iosvm

# 1. Bring your own IPSW
tools/unpack-ipsw.sh ~/iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw

# 2. Build the kernel, the images and the loader (see docs/ for the pieces)
make

# 3. Boot, and wait until something is actually drawn (it retries: not every boot lands)
tools/qemu/wait-for-ui.sh /tmp/home.png

# 4. Operate it: from a browser...
tools/qemu/qmpmux.py --qmp 4445 --port 4465
tools/qemu/webvnc.py --port 5980 --qmp 4465      # then open http://127.0.0.1:5980/
#    ...or from a shell
tools/qemu/tap.py 683 1689                      # the Settings icon

# 5. Or let the host draw the frame (the guest's own panel stays half-empty)
GLWIRE_NO_PANEL=1 GLWIRE_STATIC_PATCH=1 \
  GLWIRE_STATIC_PATCH_FILE=/tmp/patch-full.bgra GLWIRE_SHM=/dev/shm/glwire-frame \
  tools/glwire/host_glwire &
python3 tools/glwire/webview.py --port 6083 --crop 1624   # then open http://127.0.0.1:6083/
```

| Tool | Does |
|---|---|
| `wait-for-ui.sh` | Boots and retries until a screen is drawn; `KEEP=1` leaves the machine running |
| `tap.py` | A tap or swipe at panel coordinates, over QMP |
| `qmpmux.py` | QEMU serves one QMP client; this serves many |
| `webvnc.py` | Browser viewer: frames out, clicks and keys in |
| `vncbridge.py` | The same for a VNC viewer |
| `demo.sh` | The whole sequence in one command |

## How it came to boot

Three things had to be true:

1. **The display must have a show service.** On a phone the GPU driver starts it; in QEMU nothing did (`patches/0001`).
2. **`fb_beat` must be 0.** The driver's on-the-beat pacing dropped every frame after the first, which looked like "boots to a logo and stops".
3. **Something must send the touch.** A launchd job of ours is not reliably run here, so synthetic touches come from `/etc/rc`.

The long version, with dead ends, is in [`docs/research/linux-kernel-build.md`](docs/research/linux-kernel-build.md).

## Repository layout

| Path | Contents |
|---|---|
| `patches/` | Changes made to the port, one patch per finding, with the reason |
| `tools/qemu/` | Boot-and-operate tooling |
| `tools/glwire/` | The GL wire protocol: `host_glwire.c` (replay), `webview.py` (browser view) |
| `host/metalwire/`, `guest/metal-plugin/` | The Metal to Vulkan experiment |
| `tools/metalwire/` | Run tree, root-image preparation and measurement harness for that experiment |
| `tools/apfs/` | Reading and writing images without Apple's tools |
| `guest/` | Programs that run inside the machine |
| `proto/`, `host/vkbridge/` | GPU transport and its host-side Vulkan backend (submodules) |
| `docs/` | ADRs, research notes, the state of the port, demo screenshots |

## What this is not

- **Not Apple's software.** No kernel, system image, dyld cache, firmware or font lives here.
  Three rules are vetoes: no Apple binaries in the tree, no impersonating a device to Apple's
  servers, no credentials. See `PROVENANCE.md`.
- **Not a jailbreak.** The port's kernel is lenient about code signing by construction; nothing here
  attacks a real device.
- **Not fast.** The renderer is a CPU rasteriser. 24 fps is a target, not a claim: it needs a real 3D
  path or same-architecture virtualisation.

## Documentation

| | |
|---|---|
| [`docs/state-of-the-port.md`](docs/state-of-the-port.md) | One page: what works, what does not |
| [`docs/milestones.md`](docs/milestones.md) | Full dated milestone log |
| [`docs/multicore.md`](docs/multicore.md) | Multi-core measurements and status |
| [`docs/architecture.md`](docs/architecture.md) | How the pieces fit |
| [`docs/phases.md`](docs/phases.md) | Milestones, one acceptance command each |
| [`docs/zh/ios27-xlt-vgpu-fusion-architecture.md`](docs/zh/ios27-xlt-vgpu-fusion-architecture.md) | The iOS 27 × xlt × reims-vgpu fusion architecture (Chinese) |
| [`docs/adr/`](docs/adr) | Decisions, with their evidence |
| [`docs/research/linux-kernel-build.md`](docs/research/linux-kernel-build.md) | The long note: every measurement, and the mistakes |
| [`docs/zh/`](docs/zh) | Chinese translations |

## License

MIT for this project's code (`LICENSE`). Apple's open-source XNU keeps its APSL (`LICENSE.APSL`), and
the GPL-2.0 parts (`LICENSE.GPL2`) stay GPL-2.0. See `NOTICE`.
