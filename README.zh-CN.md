<div align="center">

# IOSVM

**在 x86_64 Linux 上启动 iOS 27 —— 原厂固件、半虚拟 GPU、一条命令。**

<img src="docs/demo/ios27-home.png" width="250" alt="iOS 主屏">
<img src="docs/demo/ios27-settings.png" width="250" alt="设置">

<sub>真实 iOS 26.6.2 系统：由 Apple 公开 IPSW 恢复，跑在 Linux 宿主的 QEMU 中；
界面经 reims-vgpu 把 Metal 翻译为 Vulkan，由宿主 GPU 渲染。</sub>

[**English**](README.md#english) · [**中文**](#中文)

</div>

## 这是什么

IOSVM 在普通 Linux x86_64 机器上，用 QEMU 启动**未修改的 Apple 固件**，并用宿主 GPU 绘制
iOS 界面。不需要 macOS、不需要越狱、不需要改内核。

三块拼起来：

- **vphone-Linux** —— QEMU 10.2 的 `vresearch101` 机型，带 OpenAVB/OpenSEP 引导 ROM、SEP，
  以及把 `iPhone17,3_*.ipsw` 变成可启动虚拟机的 DFU/cloudOS 恢复流水线。
- **reims-vgpu** —— 宿主库，实现 Apple 半虚拟 GPU（`apple-gfx-mmio`），把 Metal 翻译成
  Vulkan；SpringBoard/CoreAnimation 的画面由宿主 GPU 渲染。
- **xlt** —— AArch64 → x86-64 二进制翻译器，做成 QEMU 加速器（M1.5 bring-up 中）。

## 状态

| 模块 | 状态 |
|---|---|
| 启动链（iBoot → APFS → SEP → SpringBoard） | ✅ 到主屏 |
| 半虚拟 GPU（Metal → Vulkan） | ✅ 窗口、动画、设置界面 |
| 网络（slirp / DNS / 代理） | ✅ `net-check` L1–L5 |
| 一键生命周期（`iosvm-ctl`） | ✅ fetch / create / build / start / stop / snapshot |
| 越狱 + Sileo（`bootstrap-jb`） | 🚧 Phase 1.5，未端到端验证 |
| xlt 加速器 | 🚧 M1.5 bring-up（iBoot/LLB 可执行，尚未到 `launchd`） |

已端到端验证：**iOS 26.6.2 (23G90)** + cloudOS 26.4 (`23E5207q`)。iOS 27.x 同流水线。

## 快速开始

```bash
git clone https://github.com/lshan99q/IOSVM.git && cd IOSVM
tools/iosvm-ctl/iosvm-ctl.sh doctor
tools/iosvm-ctl/iosvm-ctl.sh image --device iPhone17,3 --ios 26.6.2
tools/iosvm-ctl/iosvm-ctl.sh start vphone-iPhone17-3-2662
```

分步：`fetch` → `create` → `build` → `start`；`iosvm-ctl --help` 查看全部子命令。
默认 `IOSVM_HOME=/data3/ios27`、`VSETUP_DEVICES=/data/vphone-devices`、加速器 `tcg`。

## 架构

```
  Apple IPSW + cloudOS            宿主 Linux x86_64
  iBoot / SEP / DeviceTree   ──►  vphone-Linux (QEMU vresearch101，TCG 或 xlt)
        │  AppleParavirtGPU              │ 客机内存（共享 memfd）
        ▼                                ▼
  Metal 命令      ──────────────►  reims-vgpu ──► Vulkan ──► 宿主 GPU
                                         │
                                         ▼
                                   QEMU 窗口（手机屏）
```

## 仓库结构

| 路径 | 内容 |
|---|---|
| `xlt/` | AArch64 → x86-64 翻译器、QEMU 加速器胶水、测试 |
| `tools/iosvm-ctl/` | 一键 VM 工具链 |
| `patches/` | QEMU/vphone 补丁 |
| `docs/` | 架构、阶段计划、GPU 阶段、xlt 文档 |
| `reports/` | 任务报告与证据 |

## 文档

- [架构](docs/architecture.md)
- [xlt 翻译器](docs/xlt-translator.md)
- [阶段计划](docs/zh/phases.md)
- [iOS 27 × xlt × VGPU 融合架构](docs/zh/ios27-xlt-vgpu-fusion-architecture.md)

## 不是什么

- 不是模拟器：客机跑真实 iOS 二进制与原厂固件。
- 不是越狱：启动链是 Apple 的；越狱只是可选上层。
- 与 Apple 无关，请使用自己合法获得的固件。

## 许可

MIT —— 见 [LICENSE](LICENSE)。
