# iosvm-ctl —— IOSVM 一键镜像制作器（v1.5.1 / Phase 1.5）

一条命令完成：**下载 iOS IPSW → 编译 vphone-Linux 四件套（按需）→ 制作启动 iOS 虚拟机所需的系统文件 → 起停 / 快照 / 克隆 / 装 App / 越狱引导**。

> 只做编排，不附带、不分发任何 Apple 二进制；IPSW/cloudOS 由 Apple 官方 CDN 下载，只落在本机磁盘。

## 安装

```bash
git clone https://github.com/lshan99q/iosvm.git
sudo ln -sf "$PWD/iosvm/tools/iosvm-ctl/iosvm-ctl.sh" /usr/local/bin/iosvm-ctl
iosvm-ctl doctor
```

仓库内路径：`tools/iosvm-ctl/`（本机开发树 `/data3/ios27/scripts` 同结构，symlink 指过去即可）。
Ubuntu 24.04 / 更老发行版缺 tatsu 与 1.4 版 libimobiledevice，`iosvm-ctl build` 会提示，
可 `iosvm-ctl deps-build` 或 `IOSVM_AUTO_DEPS=1 iosvm-ctl build` 自动源码编译到 `/usr/local`；

依赖：Linux x86_64、python3、7z(>=23)、qemu-img、curl、qemu-system-aarch64（vphone-linux 自带构建）、
vphone-linux 源码树（默认 `/data3/ios27/vphone-linux`）。

## 配置

`~/.config/iosvm/config.env`（可被同名环境变量覆盖）：

```ini
#IOSVM_HOME=/data3/ios27
#IOSVM_SRC=/data3/ios27/vphone-linux
#IOSVM_DNS=223.5.5.5
#IOSVM_PROXY=
#IOSVM_DEFAULT_ACCEL=tcg
#IOSVM_VSOCK_SOCK=/tmp/vphone.sock
#IOSVM_CACHE_MAX_GB=20
```

## 常用命令

| 命令 | 作用 |
| --- | --- |
| `iosvm-ctl image` | 交互式一键：选机型/版本 → 下载 → 编译 → 造机 → 问是否开机 |
| `iosvm-ctl image --device iPhone17,3 --ios 26.6.2 --name myphone --yes --start` | 非交互全流程 |
| `iosvm-ctl fetch --device … --ios …` | 只下载 IPSW + cloudOS（断点续传/校验） |
| `iosvm-ctl build [--force]` | 编译 host / guest / xlt / QEMU（缺什么编什么） |
| `iosvm-ctl create <名字> --device … --ios …` | 只造 VM 系统文件（Disk.img / ROM / config.plist …） |
| `iosvm-ctl start\|stop\|status\|list` | 起停 / 查看 |
| `iosvm-ctl snapshot init\|save TAG\|restore TAG\|list` | qcow2 快照（保护原始磁盘） |
| `iosvm-ctl clone <源> <新名>` | 共享只读磁盘零拷贝克隆（几十 MB） |

## Phase 1.5：越狱 / 装包 / 网络

```bash
iosvm-ctl bootstrap-jb  <VM> [--layout rootless|roothide] [--auto-snap [TAG]]
iosvm-ctl install       <VM> <app.ipa>… [--launch]     # 宿主机校验 cryptid，FairPlay 包直接拦
iosvm-ctl install-deb   <VM> <x.deb>…  [--respring]    # 需已 bootstrap
iosvm-ctl apps          <VM>
iosvm-ctl uninstall     <VM> <bundle-id> [--yes]
iosvm-ctl net-check     <VM>                            # L1-L5 分层体检
iosvm-ctl net-proxy     <VM> <http://10.0.2.2:8080|off>
iosvm-ctl net-fix       <VM> [--dns IP]
```

- 客机 RPC 走 VSOCK `CID:1339`（CID 取 `VM/cid`，缺省 3），socket 回退 `/tmp/vphone.sock`。
- 网络：`vresearch101` 机器自动创建 `virtio-net-pci`，隐式 slirp，客机 `en0 = 10.0.2.15`，网关 `10.0.2.2`。
- `net-proxy` 直接改客机 `/var/preferences/SystemConfiguration/preferences.plist` 的 en0 `Proxies`，并 `killall -HUP configd`；原文件备份在 `VM/backup/`。

## 目录

```
iosvm-ctl.sh                薄入口 / 参数派发
lib/common.sh               配置、工具、VM 定位、RPC 封装
lib/env.sh                  doctor / build / deps-build / artifacts
lib/firmware.sh             IPSW 目录、下载、image 一键
lib/vm.sh                   create / start / stop / snapshot / clone
lib/network.sh              net-check / net-fix / net-proxy
lib/jb.sh                   bootstrap-jb（Irisin / Sileo）
lib/pkg.sh                  install / install-deb / apps / uninstall
lib/audio.sh camera.sh appleid.sh bench.sh   Phase 2–5 预留
lib/guest.py                主机侧 vphoned HTTP 客户端
lib/ipa.py                  宿主机 IPA cryptid 检查
```

## Phase 路线图

| Phase | 能力 | 状态 |
| --- | --- | --- |
| 1 | 一键造机 / 编译 | ✅ v0.1.0 |
| 1.5 | snapshot/clone、bootstrap-jb、IPA/DEB 安装、网络体检/代理 | ✅ v1.5.0 |
| 2 | 音频 / 麦克风（AVPBooter codec 命令） | 预留（退出码 3） |
| 3 | 摄像头透传 / 回灌 | 预留 |
| 4 | AppleID 备份导入 / FairPlay 补全 | 预留 |
| 5 | xlt 加速（AArch64→x86-64） | 预留 |

退出码：`0` 成功 / `1` 运行错误 / `2` 参数错误 / `3` 环境缺失。
