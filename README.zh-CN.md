<div align="center">

# IOSVM

**在 Linux 上的 QEMU 中启动 iOS，并可通过网页浏览器操作。**

[![status](https://img.shields.io/badge/status-boots%20to%20the%20home%20screen-brightgreen)]()
[![platform](https://img.shields.io/badge/host-Linux%20x86__64-blue)]()
[![guest](https://img.shields.io/badge/guest-Darwin%2016.5%20%C2%B7%20arm64-blue)]()
[![renderer](https://img.shields.io/badge/renderer-Mesa%20softpipe%20or%20host%20GL%20replay-orange)]()
[![license](https://img.shields.io/badge/license-MIT-lightgrey)](LICENSE)

[![English](https://img.shields.io/badge/English-README-1E88E5?style=for-the-badge)](README.md)

<img src="docs/demo/control-center.png" width="230" alt="控制中心">
<img src="docs/demo/settings-app.png" width="230" alt="设置">
<img src="docs/demo/screen-time-from-host.png" width="230" alt="屏幕使用时间">

<sub>以上画面均来自本项目启动的虚拟机。"设置"和"屏幕使用时间"是在浏览器中点击进入的。</sub>

</div>

---

## 项目简介

这是一个 Darwin/XNU 移植。它在普通 Linux 上的 QEMU 中启动 Apple 的 **iOS 16.5 用户空间**，绘制系统界面，并允许从宿主机或浏览器操作：点击、滑动和软键盘输入。
本仓库中不包含任何 Apple 的软件，你需要自行提供 IPSW。

```
    浏览器 ──► webvnc.py ──► QMP ──► virtio-tablet ──► Darwin 触摸驱动
      ▲                                                        │
      │                                                        ▼
    JPEG 帧 ◄── screendump ◄── ramfb ◄── IOMobileFramebuffer ◄── CoreAnimation
                                                       ▲
                                        Mesa softpipe ─┘  （CPU 软光栅，因此帧率较低）
```

## 当前能力

| | 状态 |
|---|---|
| 启动到主屏幕 | 是，约 8 分钟，约 40% 的尝试成功 |
| 启动应用、在应用内导航、滑动 | 是 |
| 从宿主机命令行或浏览器操作 | 是（`tools/qemu/tap.py`、`tools/qemu/webvnc.py`） |
| 输入文字 | 是，通过软键盘点击实现 |
| 与宿主机联网（局域网） | 是 |
| 域名与 DNS | 否 |
| 动画 | CPU 软光栅约 4–7 fps；**宿主绘制画面时 13.9 fps** |
| 把 Metal 调用翻译到 Vulkan | 实验性，部分可用（见下文） |

完整状态表：[`docs/state-of-the-port.md`](docs/state-of-the-port.md)。

## 里程碑

| 日期 | 里程碑 |
|---|---|
| 2026-10-31 | **M0**：内核在 Linux 上从源码构建并启动 |
| 2026-10-31 | **主屏幕**：SpringBoard 的界面出现在屏幕上 |
| 2026-11-01 | **从浏览器操作**，包括无需键盘服务的文字输入 |
| 2026-11-07 | 通过宿主回放，屏幕上出现**第一批真实字形** |
| 2026-11-17 | **宿主绘制完整画面：13.9 fps**（交付配置，单 vCPU） |
| 2026-11-22 | Metal 调用翻译到宿主 Vulkan（实验）：2,000 / 2,000 帧逐字节一致 |
| 2026-11-23 | 桌面在宿主上正向合成；两个显示 buffer 等价 |
| 2026-11-25 | Metal 转译流合入 `main`。D1/D2（壁纸、部件）仍未解决 |

完整的、带日期的记录：[`docs/zh/milestones.md`](docs/zh/milestones.md)。

## 性能

![帧率历史](docs/charts/fps-history.png)

![开发看板](docs/charts/dashboard.png)

- `python3 docs/charts/make_chart.py` 根据实测数据重绘 `docs/charts/fps-history.png`。
- `python3 docs/charts/dashboard.py` 重绘 `docs/charts/dashboard.png`。

## 宿主绘制画面

CPU 软光栅是性能上限，因此客人机记录 CoreAnimation 的 GL 调用，通过 socket 发送，由宿主机在真实的 GL 设备上回放。2026-11-17 在交付配置下实测：每帧 75 ms，画面与基线逐字节一致。挂钟时间受宿主负载影响约 ±30%，因此应比较成对运行。详见 [第 24 阶段](docs/stage24-blitfast.md)。

有两件事看起来应该有效，实际并无效果：客人机从不等待宿主；每帧记录很小（约 12 KB）。`virtio-gpu` 已端到端实现，但帧率零提升，传输层从来不是瓶颈。

## 未解决的问题：多核

两个绑核的 vCPU 在短跑中可达约 15.9 fps，但运行数分钟后仍会在调度器锁（`_pset0`）上 panic。单线程 TCG 下运行稳定，这指向并行 vCPU。在找到可靠的配置之前，交付配置保持单 vCPU。完整表格与假设见 [`docs/zh/multicore.md`](docs/zh/multicore.md) 和 [第 27 阶段](docs/stage27-multicore.md)。

## Metal 转译（实验）

一条实验路径替换客人机的 Metal 设备，在 API 层进行翻译：命令在客人机中记录，在宿主的 Vulkan 设备上执行。合成的 Metal 客户端中位帧率 58.3 fps，输出逐字节一致；CoreAnimation 自己的桌面合成帧也能在宿主上执行。这不是交付路径，其数字不能与 13.9 fps 的 CoreAnimation 负载直接比较。详见 [第 29 阶段](docs/stage29-metal-translation.md)、[ADR-013](docs/adr/ADR-013-metal-translation.md)。

![转译画面，由 webview.py 提供](docs/demo/metal-translation-webview.png)

## 快速开始

本仓库中不包含任何 Apple 的软件，你需要自行获取 IPSW。

```sh
git clone --recursive https://github.com/lshan99q/iosvm.git
cd iosvm

# 1. 自备 IPSW
tools/unpack-ipsw.sh ~/iPhone10,3,iPhone10,6_16.5_20F66_Restore.ipsw

# 2. 构建内核、镜像和加载器（各部分说明见 docs/）
make

# 3. 启动，并等待屏幕确实绘制出内容（会自动重试：并非每次启动都成功）
tools/qemu/wait-for-ui.sh /tmp/home.png

# 4. 操作：通过浏览器……
tools/qemu/qmpmux.py --qmp 4445 --port 4465
tools/qemu/webvnc.py --port 5980 --qmp 4465      # 然后访问 http://127.0.0.1:5980/
#    ……或在命令行中
tools/qemu/tap.py 683 1689                      # 点击设置图标

# 5. 或者由宿主机绘制画面（客人机自己的面板会保持半空）
GLWIRE_NO_PANEL=1 GLWIRE_STATIC_PATCH=1 \
  GLWIRE_STATIC_PATCH_FILE=/tmp/patch-full.bgra GLWIRE_SHM=/dev/shm/glwire-frame \
  tools/glwire/host_glwire &
python3 tools/glwire/webview.py --port 6083 --crop 1624   # 然后访问 http://127.0.0.1:6083/
```

| 工具 | 作用 |
|---|---|
| `wait-for-ui.sh` | 启动并重试，直到屏幕绘制出内容；`KEEP=1` 保持虚拟机运行 |
| `tap.py` | 在面板坐标处点击或滑动，经 QMP 发送 |
| `qmpmux.py` | QEMU 只允许一个 QMP 客户端；它允许多个 |
| `webvnc.py` | 浏览器查看器：输出画面，输入点击和按键 |
| `vncbridge.py` | 相同功能，面向 VNC 查看器 |
| `demo.sh` | 一条命令完成整个流程 |

## 启动是怎么实现的

有三件事必须同时成立：

1. **显示必须有 show 服务。** 在手机上由 GPU 驱动启动它；在 QEMU 中没有任何东西启动它（`patches/0001`）。
2. **`fb_beat` 必须为 0。** 驱动按节拍的刷新会丢掉第一帧之后的所有帧，这就是"启动到图标后停住"的症状。
3. **必须有东西发送触摸事件。** 我们自己的 launchd 任务在这里无法可靠执行，因此合成触摸来自 `/etc/rc`。

包括死胡同在内的完整版本见 [`docs/research/linux-kernel-build.md`](docs/research/linux-kernel-build.md)。

## 仓库结构

| 路径 | 内容 |
|---|---|
| `patches/` | 对移植所做的改动：每个发现对应一个补丁，并附原因 |
| `tools/qemu/` | 启动与操作工具 |
| `tools/glwire/` | GL 线协议：`host_glwire.c`（回放）、`webview.py`（浏览器查看） |
| `host/metalwire/`、`guest/metal-plugin/` | Metal 到 Vulkan 的实验 |
| `tools/metalwire/` | 该实验的运行树、root 镜像准备与测量工具 |
| `tools/apfs/` | 无需 Apple 工具即可读写镜像 |
| `guest/` | 运行在虚拟机内的程序 |
| `proto/`、`host/vkbridge/` | GPU 传输层及其宿主侧 Vulkan 后端（子模块） |
| `docs/` | ADR、研究笔记、移植状态、演示截图 |

## 本项目不是什么

- **不是 Apple 的软件。** 这里没有内核、系统镜像、dyld 缓存、固件或字体。三条底线是否决项：仓库中不得包含 Apple 二进制文件；不得冒充真实设备访问 Apple 服务器；不得包含凭据。见 `PROVENANCE.md`。
- **不是越狱工具。** 移植的内核在设计上对代码签名宽松；这里没有任何东西攻击真实设备。
- **并不快。** 渲染器是 CPU 软光栅。24 fps 是目标而非结论：它需要真正的 3D 路径或同架构虚拟化。

## 文档

| | |
|---|---|
| [`docs/state-of-the-port.md`](docs/state-of-the-port.md) | 一页纸：哪些能用，哪些不能 |
| [`docs/zh/milestones.md`](docs/zh/milestones.md) | 完整的带日期里程碑记录 |
| [`docs/zh/multicore.md`](docs/zh/multicore.md) | 多核测量与现状 |
| [`docs/architecture.md`](docs/architecture.md) | 各部件如何配合 |
| [`docs/phases.md`](docs/phases.md) | 里程碑，每个都有一条验收命令 |
| [`docs/zh/ios27-xlt-vgpu-fusion-architecture.md`](docs/zh/ios27-xlt-vgpu-fusion-architecture.md) | iOS 27 × xlt × reims-vgpu 融合工程架构：挂载点、16 KiB 页、GXF/PAC、里程碑门禁 |
| [`docs/adr/`](docs/adr) | 决策及其依据 |
| [`docs/research/linux-kernel-build.md`](docs/research/linux-kernel-build.md) | 长篇笔记：每一次测量与所犯的错误 |
| [`docs/zh/`](docs/zh) | 中文译文 |

## 许可证

本项目代码采用 MIT（`LICENSE`）。Apple 开源的 XNU 保留其 APSL（`LICENSE.APSL`），GPL-2.0 部分（`LICENSE.GPL2`）仍为 GPL-2.0。详见 `NOTICE`。
