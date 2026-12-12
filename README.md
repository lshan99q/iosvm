<div align="center">

# IOSVM

**iOS 27 on x86_64 Linux — unmodified Apple firmware, paravirtual GPU, one-command VM.**
**在 x86_64 Linux 上启动 iOS 27：原厂固件、半虚拟 GPU、一条命令。**

[![status](https://img.shields.io/badge/status-boots%20to%20SpringBoard-brightgreen)]()
[![host](https://img.shields.io/badge/host-Linux%20x86__64-blue)]()
[![guest](https://img.shields.io/badge/guest-iOS%2026.6.2%20%C2%B7%20iOS%2027%20pipeline-blue)]()
[![gpu](https://img.shields.io/badge/gpu-Metal%20%E2%86%92%20Vulkan-orange)]()
[![accel](https://img.shields.io/badge/accel-TCG%20%C2%B7%20xlt%20(WIP)-yellow)]()
[![license](https://img.shields.io/badge/license-MIT-lightgrey)](LICENSE)

<img src="docs/demo/ios27-home.png" width="250" alt="iOS home screen">
<img src="docs/demo/ios27-settings.png" width="250" alt="Settings">

<sub>A real iOS 26.6.2 system restored from Apple's public IPSW, running in QEMU on a Linux host —
the UI is rendered by the host GPU through reims-vgpu (Metal → Vulkan).<br/>
以上均为真实虚拟机画面：系统由 Apple 公开 IPSW 恢复，跑在 Linux 宿主的 QEMU 里，
界面经 reims-vgpu 把 Metal 翻译成 Vulkan，由宿主 GPU 渲染。</sub>

<br/>

[**English**](#english) · [**中文**](#中文)

</div>

---

<a id="english"></a>

# English

## What this is

IOSVM boots **unmodified Apple firmware** in QEMU on an ordinary Linux x86_64 host and draws the
iOS UI with the host GPU. No macOS, no jailbreak, no patched kernel: the guest is a stock iOS
system restored from Apple's public IPSW, the way vphone does it.

Three pieces make the loop:

- **vphone-Linux** — a QEMU 10.2 machine (`vresearch101`) with OpenAVB/OpenSEP boot ROMs and a
  SEP, plus the DFU/cloudOS restore pipeline that turns `iPhone17,3_*.ipsw` into a bootable VM.
- **reims-vgpu** — a host library that implements Apple's paravirtual GPU (`apple-gfx-mmio`) by
  translating Metal to Vulkan. The guest's SpringBoard/CoreAnimation frames are rendered on the
  host GPU; the QEMU window mirrors the phone display.
- **xlt** — an AArch64 → x86-64 binary translator implemented as a QEMU accelerator. It is the
  speed path for the future; today TCG is the default and xlt is at M1.5 bring-up.

## Status

| Area | State |
|---|---|
| Boot chain (iBoot → APFS → SEP → SpringBoard) | ✅ boots to the home screen |
| Paravirtual GPU (Metal → Vulkan, host rendering) | ✅ window, animations, settings UI |
| Display sizes | 430×932 @1x / 860×1864 @2x / 1290×2796 @3x |
| Networking (user-mode slirp, DNS, proxies) | ✅ `net-check` L1–L5 |
| One-command lifecycle (`iosvm-ctl`) | ✅ fetch / create / build / start / stop / snapshot |
| Jailbreak + Sileo (`bootstrap-jb`) | 🚧 Phase 1.5, not yet validated end-to-end |
| xlt accelerator | 🚧 M1.5 bring-up (iBoot/LLB executes; not yet to `launchd`) |

Verified end-to-end on **iOS 26.6.2 (23G90)** with cloudOS 26.4 (`23E5207q`). iOS 27.x uses the
same restore pipeline; the target of the architecture work is a fully accelerated iOS 27 desktop.

## Quick start

```bash
git clone https://github.com/lshan99q/IOSVM.git && cd IOSVM

# 1. host check (deps, disk, artifacts)
tools/iosvm-ctl/iosvm-ctl.sh doctor

# 2. fetch Apple's IPSW + cloudOS, build the host tools and the VM
tools/iosvm-ctl/iosvm-ctl.sh image --device iPhone17,3 --ios 26.6.2

# or step by step
tools/iosvm-ctl/iosvm-ctl.sh fetch  --device iPhone17,3 --ios 26.6.2
tools/iosvm-ctl/iosvm-ctl.sh create vphone-iPhone17-3-2662 --device iPhone17,3 --ios 26.6.2
tools/iosvm-ctl/iosvm-ctl.sh build
tools/iosvm-ctl/iosvm-ctl.sh start  vphone-iPhone17-3-2662
```

`iosvm-ctl --help` lists the full surface, including snapshots, clones, `bootstrap-jb`,
`install <ipa>`, and network checks. Defaults: `IOSVM_HOME=/data3/ios27`,
`VSETUP_DEVICES=/data/vphone-devices`, accelerator `tcg`.

## How it fits together

```
  Apple IPSW + cloudOS            host Linux x86_64
  ────────────────────            ─────────────────────────────────────────────
  iBoot / SEP / DeviceTree   ──►  vphone-Linux (QEMU vresearch101, TCG or xlt)
        │                                │
        │  AppleParavirtGPU              │  guest RAM (shared memfd)
        ▼                                ▼
  Metal commands  ──────────────►  reims-vgpu  ──►  Vulkan  ──►  host GPU
                                         │
                                         ▼
                                   QEMU window (phone display)
```

## Repository layout

| Path | What |
|---|---|
| `xlt/` | AArch64 → x86-64 translator, QEMU accelerator glue, tests |
| `tools/iosvm-ctl/` | one-command VM toolchain (fetch/create/build/start/jailbreak/network) |
| `patches/` | QEMU/vphone patches pinned by the xlt accelerator work |
| `docs/` | architecture, phase plans, GPU stages, xlt translator docs |
| `reports/` | per-task engineering reports and evidence |

## Documentation

- [Architecture](docs/architecture.md)
- [xlt translator](docs/xlt-translator.md)
- [Phases](docs/zh/phases.md)
- [iOS 27 × xlt × VGPU fusion architecture](docs/zh/ios27-xlt-vgpu-fusion-architecture.md)
- [Git rules](docs/zh/git-rules.md)

## What this is not

- Not a simulator: the guest runs real iOS binaries on real firmware.
- Not a jailbreak: the boot chain is Apple's; jailbreak support is an optional userspace layer.
- Not affiliated with Apple. Use your own legally obtained firmware.

## License

MIT — see [LICENSE](LICENSE).

---

<a id="中文"></a>

# 中文

## 这是什么

IOSVM 在一台普通的 Linux x86_64 机器上，用 QEMU 启动**未修改的 Apple 固件**，并用宿主 GPU
绘制 iOS 界面。不需要 macOS、不需要越狱、不需要改内核——客机是从 Apple 公开 IPSW 恢复出来的
原版系统，与 vphone 的做法一致。

三块拼起来：

- **vphone-Linux** —— QEMU 10.2 的 `vresearch101` 机型，带 OpenAVB/OpenSEP 引导 ROM 和 SEP，
  以及把 `iPhone17,3_*.ipsw` 变成可启动虚拟机的 DFU/cloudOS 恢复流水线。
- **reims-vgpu** —— 宿主库，实现 Apple 半虚拟 GPU（`apple-gfx-mmio`），把 Metal 翻译成
  Vulkan；SpringBoard/CoreAnimation 的画面由宿主 GPU 渲染，QEMU 窗口同步显示。
- **xlt** —— AArch64 → x86-64 二进制翻译器，做成 QEMU 加速器；它是未来的提速路线，
  当前默认仍是 TCG，xlt 处于 M1.5 bring-up。

## 状态

| 模块 | 状态 |
|---|---|
| 启动链（iBoot → APFS → SEP → SpringBoard） | ✅ 能到主屏 |
| 半虚拟 GPU（Metal → Vulkan，宿主渲染） | ✅ 窗口、动画、设置界面 |
| 分辨率 | 430×932 @1x / 860×1864 @2x / 1290×2796 @3x |
| 网络（用户态 slirp、DNS、代理） | ✅ `net-check` L1–L5 |
| 一键生命周期（`iosvm-ctl`） | ✅ fetch / create / build / start / stop / snapshot |
| 越狱 + Sileo（`bootstrap-jb`） | 🚧 Phase 1.5，尚未端到端验证 |
| xlt 加速器 | 🚧 M1.5 bring-up（已能间歇跑到 `launchd`） |

已端到端验证：**iOS 26.6.2 (23G90)** + cloudOS 26.4 (`23E5207q`)。iOS 27.x 走同一条恢复流水线，
架构工作的目标就是「全加速的 iOS 27 桌面」。

## 快速开始

```bash
git clone https://github.com/lshan99q/IOSVM.git && cd IOSVM

tools/iosvm-ctl/iosvm-ctl.sh doctor            # 主机体检
tools/iosvm-ctl/iosvm-ctl.sh image --device iPhone17,3 --ios 26.6.2   # 一键造机
tools/iosvm-ctl/iosvm-ctl.sh start vphone-iPhone17-3-2662
```

分步：`fetch` → `create` → `build` → `start`。`iosvm-ctl --help` 里有快照、克隆、
`bootstrap-jb`、`install <ipa>`、`net-check` 等全部子命令。默认
`IOSVM_HOME=/data3/ios27`，`VSETUP_DEVICES=/data/vphone-devices`，默认加速 `tcg`。

## 架构

```
  Apple IPSW + cloudOS            宿主 Linux x86_64
  ────────────────────            ─────────────────────────────────────────────
  iBoot / SEP / DeviceTree   ──►  vphone-Linux (QEMU vresearch101，TCG 或 xlt)
        │                                │
        │  AppleParavirtGPU              │  客机内存（共享 memfd）
        ▼                                ▼
  Metal 命令      ──────────────►  reims-vgpu  ──►  Vulkan  ──►  宿主 GPU
                                         │
                                         ▼
                                   QEMU 窗口（手机屏）
```

## 仓库结构

| 路径 | 内容 |
|---|---|
| `xlt/` | AArch64 → x86-64 翻译器、QEMU 加速器胶水、测试 |
| `tools/iosvm-ctl/` | 一键 VM 工具链（造机/编译/启动/越狱/网络） |
| `patches/` | xlt 加速器工作锁定的 QEMU/vphone 补丁 |
| `docs/` | 架构、阶段计划、GPU 各阶段、xlt 翻译器文档 |
| `reports/` | 各任务的工程报告与证据 |

## 文档

- [架构](docs/architecture.md)
- [xlt 翻译器](docs/xlt-translator.md)
- [阶段计划](docs/zh/phases.md)
- [iOS 27 × xlt × VGPU 融合架构](docs/zh/ios27-xlt-vgpu-fusion-architecture.md)
- [Git 规则](docs/zh/git-rules.md)

## 不是什么

- 不是模拟器：客机跑的是真实 iOS 二进制和原厂固件。
- 不是越狱：启动链是 Apple 的；越狱只是可选的上层。
- 与 Apple 无关。请使用自己合法获得的固件。

## 许可

MIT —— 见 [LICENSE](LICENSE)。
