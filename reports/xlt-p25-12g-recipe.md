# xlt 12G `-smp 4` home-screen 配方与 TCG 基线（t306）

日期：2026-12-09 ｜ 脚本草稿：`/data2/xlt-work/t306/boot12g.sh`（不进 repo） ｜ 日志：`/data3/xlt-logs/t306/`
参考：`xlt/qemu/p2/BOOT-BASELINE.md`（2026-11-28 冻结基线：486.96 s home screen，1,125×2,436，322,078 B，lit 0.4339，sha256 `08fd041d…`）

## 0. 结论 / 最重要的发现

1. **共享的 `boot/ram.img` 的 APFS 区域已被写脏，不能再用来做基线**：它 0xBC000000 起的容器区域 sha256 = `949bf8c9…`，而 `BOOT-BASELINE.md` 冻结的 pristine `system.apfs` sha256 = `3c5c5300…`（文件：`/home/lshan/DSH-desktop/iosvm-work/hakios-xnu-kernel/userland/system.apfs`，2,476,752,896 B）。用脏镜像跑 TCG 12G（以及 t304 的 TCG 7G）会得到 `initproc failed to start … Library not loaded: /usr/lib/libSystem.dylib`（14 s 就 panic），**不是嵌套 panic，也不是引擎问题**。
2. 正确配方 = **从 sha256 固定的 pristine `system.apfs` 重建 12 GiB 全零稀疏 RAM 镜像**（`truncate -s 12G` + 在 PA `0xBC000000` 写入 system.apfs），**不要** `cp boot/ram.img`。新镜像 region 校验必须 = `3c5c5300…`。
3. **TCG 12G `-smp 4` 基线（pristine 镜像）已 PASS：+776 s 到 home screen**（1,125×2,436，299,200 B，lit 0.4325，sha256 `31f4b6e0…`），markers 全套 PASS（loader +8 s / darwin +10 s / pages +10 s / mac +12 s / lsd +90 s / frames +642 s / home +776 s）。host load ≈11（基线 run6 为 2.88），wall clock 从 486.96 s 拉长到 776 s，像素内容与基线一致（lit 0.4325 vs 0.4339，home sha 不同是因时钟/小组件动画）。配方可用，xlt 首跑命令见 §5。

## 1. 12G 配方（与 BOOT-BASELINE §2-3 一致）

| 输入 | 值 | 校验 |
|---|---|---|
| payload | `/home/lshan/xlt/p2-fixtures/boot/images/payload.bin` | 19,969,368 B，sha256 `74a987b8e6f9f3ae…`（`loader_return_after=1440 epoch=… virtio_input=1 cpus=4 fb_beat=0`） |
| EDK2 code | `images/efi64.fd`（release） | 64 MiB，sha256 `d37119b2c1173ecd…` |
| vars seed | `images/vars-base.fd` | 64 MiB，`--vars-fresh` 每次复制 |
| ESP | `esp/`（`EFI/BOOT/BOOTAA64.EFI`，25 MB） | fat:rw + virtio-blk |
| RAM 镜像 | `ram12g-fresh.img`：12 GiB 稀疏，全零 + 在 `0xBC000000` 写入 pristine system.apfs | APFS 区 sha256 `3c5c530070…`；整镜像 sha256 `4a1257e66a…` |
| cmdline | 内嵌在 payload | `loader_return_after=1440 cpus=4 fb_beat=0`（`fb_beat=0` 是 ramfb 出帧必需） |

```sh
# 1) fresh 12 GiB 稀疏 RAM 镜像（pristine system.apfs sha256 固定）
truncate -s 12G ram12g-fresh.img
dd if=/home/lshan/DSH-desktop/iosvm-work/hakios-xnu-kernel/userland/system.apfs \
   of=ram12g-fresh.img bs=1M seek=$((0xBC000000/1048576)) conv=notrunc,sparse
truncate -s 12G ram12g-fresh.img
python3 - <<'PY'   # region 必须 = 3c5c5300…
import hashlib
h=hashlib.sha256(); f=open('ram12g-fresh.img','rb'); f.seek(0xBC000000)
left=0x93a04000
while left:
    b=f.read(min(1<<24,left)); h.update(b); left-=len(b)
print(h.hexdigest())
PY

# 2) TCG 12G -smp 4（BOOT-BASELINE §3，boot.sh 已内置同样参数）
bash /data2/xlt-work/t306/boot12g.sh /data3/xlt-logs/t306/tcg-12g 1200 --machine=virt
```
`boot12g.sh` 内部：`xlt/qemu/p2/boot.sh --machine virt --smp 4 --mem 12G --qemu /home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 --assets …/p2-fixtures/boot --payload … --efi …/efi64.fd --vars …/vars-base.fd --esp …/esp --ram-img <fresh> --vars-fresh --timeout 1200 --out …`；生成的命令与 BOOT-BASELINE §3 逐项一致（`-M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 -smp 4 -m 12G`、pflash×2、`-device loader,file=payload.bin,addr=0xF0000000,force-raw=on`、`memory-backend-file,size=12884901888,share=on`、virtio-tablet/keyboard、ramfb、QMP/monitor unix socket、`-no-reboot`）。

## 2. 踩坑记录：脏 ram.img 的失败

- 第一次跑（错）：用 `boot/ram.img` 的 APFS 区域直接复制出的 `ram12g-fresh.img` → TCG 12G `-smp 4` 仅 14 s 就结束：`panic(cpu 1 caller 0xfffffff837a24): initproc failed to start … Library not loaded: /usr/lib/libSystem.dylib`（serial 43,125 B sha `c4c43d6c…`）。同样现象在 t304 的 TCG 7G 出现，当时误归因为“镜像内容问题”。
- 根因：共享 `boot/ram.img` 已被历次 guest 写脏，APFS 区 sha `949bf8c9…` ≠ pristine `3c5c5300…`。**任何基线/parity 跑都必须用 pristine system.apfs 重建镜像**（本仓库的 `ram.img` 目前只有“脏”这一份，直接 `cp` 不可用；若仅需“非全零但 APFS 正确”可用本配方重建）。
- 注意：`boot.sh` 在 `--ram-img` 缺失时会尝试用 `system.apfs` 重建，但 assets 里没有 `system.apfs`，所以必须显式给 `--ram-img`。

## 3. TCG 12G `-smp 4` 基线（pristine 镜像）

（见下方实时/最终数值；markers 由 `boot.sh` 打印：loader/darwin/pages/mac/lsd/frames/home）

- 运行：`/data3/xlt-logs/t306/tcg-12g-run3/`（pristine，`--timeout 1200`，attempt 3 的 PASS 数据；attempt 2 的 600 s 只到 logo，见 §3.1），host load 起始 ≈10.8（BOOT-BASELINE 参考 run6 仅 2.88，load 会显著影响 wall clock）。
- serial：`serial.log`，字节数/sha 见 §3 表格。
- 截图：`shot-t*.png`（QMP screendump，1,125×2,436 crop），home 判定 = `bytes≥30,000 && lit≥0.005`。

| 项目 | t24/BOOT-BASELINE run6（2026-11-28） | 本次（2026-12-09） |
|---|---|---|
| 主机 load | 2.88 → 7.43 | 10.8 → 12.0（libvirt win2022 VM + 其它负载） |
| loader | +8 s | +8 s |
| Darwin Kernel Version | +10 s | +10 s |
| vm_page_bootstrap | +10 s | +10 s |
| frames in（display） | +346.15 s | **+642 s** |
| home screen | **+486.96 s**，322,078 B，lit 0.4339，sha256 `08fd041d…` | **+776 s**，299,200 B，lit 0.4325，sha256 `31f4b6e0…` |
| serial bytes/sha | —（参考 3,036,066 B 的 run3 串口；run6 未记录） | 543,575 B sha `c8e65eca51…` |

### 3.1 本次结果（逐次记录，不静默重试）

| # | 镜像 | timeout | 结果 | serial | 截图 | duration / load |
|---|---|---|---|---|---|---|
| 1 | 脏 ram.img 的 APFS 区副本（错） | 600 | 14 s panic `initproc failed … libSystem` | 43,125 B sha `c4c43d6c88…` | — | 14 s |
| 2 | pristine（`3c5c5300…`） | 600 | timeout，停在 Apple logo，无 frames/home | 316,244 B sha `39beb2ac…` | `shot-final.png` 12,653 B lit=0.0107 sha `87b03361…` | 604 s，load 11.4→12.2 |
| 3 | pristine | 1200 | **PASS home screen +776 s** | 543,575 B sha `c8e65eca51…` | `shot-t776.png` 299,200 B lit=0.4325 sha `31f4b6e0…` | 781 s，load 10.8→12.0 |

- attempt 2 的 604 s 上限不够（当时只到 Apple logo）；attempt 3 的 `frames` 出现在 +642 s，`home` +776 s，所以 TCG 12G 在当前主机负载下应给 **≥900 s（建议 1200 s）** 上限。
- 日志/命令/截图：`/data3/xlt-logs/t306/tcg-12g-run3/`（PASS）、`…/tcg-12g-pristine/`（timeout）、`…/tcg-12g/`（脏镜像 panic）。

- 两次 TCG 尝试都用了 sha 校验过的 pristine 镜像；attempt 2 已证明 **pristine 镜像不再 panic**（对比 attempt 1），但 host load ≈11（基线 run6 为 2.88）时，604 s 仍停在 logo、serial 仅 316 KB（基线 run3 在 load 5-9 下 20 min 到 spinner、serial 3 MB），说明当前负载下 TCG 12G 到 frames 的 wall clock 明显拉长。
- home 判定沿用 `boot.sh`：截图 `bytes≥30,000 && lit≥0.005`；最终截图 12,653 B / lit 1.07% 是 logo，不是 home。

### 3.2 attempt 3（pristine，1200 s）— PASS

```
marker loader  +8s      marker darwin +10s    marker pages +10s
marker mac    +12s      marker lsd    +90s    marker frames +642s
marker home   +776s (299,200 bytes, lit=0.4325)
serial: 543,575 B sha256 c8e65eca5f1e921c50d127ee293925a84a7aca6b1b6da058a66717bf86b2af39
screen: shot-t776.png 299,200 B, 1125x2436, lit=0.4325, sha256 31f4b6e07e15e79560fc59997e8805ec65d1a9490e80184540a20f7b1de6d40b
duration: 781s (load 10.78 11.16 10.82 -> 12.00 11.34 11.13)
```
- 截图序列（QMP，frames 后每 20 s）：8061 B lit=0（×3，黑）→ 12,653 B lit=0.0107（Apple logo ×2）→ 299,200 B lit=0.4325（home，1,125×2,436）。
- 与基线差异只有 wall clock：baseline 486.96 s @ load 2.88 vs 776 s @ load 10.8；四个 guest marker 顺序/内容一致，home 亮屏比例一致（0.4325 vs 0.4339）。

## 4. 与 7G 的差异

- 12G 是唯一能完整到 home screen 的配方：`system.apfs` 容器在 PA `0xBC000000`（3.14 GiB）起、长 `0x93A04000`（≈2.31 GiB），末地址 ≈5.45 GiB < 7G；但 `-m 7G` 时 payload/ramdisk 与 guest 堆栈布局不同，7G 只能到 `apfs: volume 0 "System" …` 之后（xlt 侧）或 initproc；home-screen parity 必须 12G（BOOT-BASELINE 也是 12G）。7G 的用途是更快到达 FP/diag 窗口（`--mem 7G`）。
- `memory-backend-file,size` 必须等于 `-m` 的字节数（12G=12884901888），否则 RAM 镜像 12 GiB 与 backend 不一致（boot.sh 已按 `--mem` 生成）。
- 7G 下的 `initproc failed to start/libSystem` 是脏镜像伪影，不是 7G 特有。

## 5. 给 xlt 的首跑命令（12G，`-smp 4`）

```sh
bash /data2/xlt-work/t306/boot12g.sh /data3/xlt-logs/t306/xlt-12g 900 --machine=xlt
# 展开 = boot.sh --machine xlt --smp 4 --mem 12G \
#   --qemu /data3/xlt-work/t298/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
#   --assets /home/lshan/xlt/p2-fixtures/boot --payload …/images/payload.bin \
#   --efi …/images/efi64.fd --vars …/images/vars-base.fd --esp …/esp \
#   --ram-img <OUT>/ram12g-fresh.img --vars-fresh --timeout 900 \
#   --out /data3/xlt-logs/t306/xlt-12g
```
- `boot12g.sh` 会自动在 `<OUT>/ram12g-fresh.img` 用 pristine `system.apfs` 重建镜像并校验（不要手工 `cp boot/ram.img`）。
- 单实例规则：host load 高（≥8）时不要与 7G/F3 复验并发；跑前 `pgrep -af qemu-system-aarch64` 确认。TCG 12G 在 load≈11 时要 776 s，xlt 首跑建议 `--timeout 1200`。
- 首跑预期：xlt 在 12G 下应至少复现 markers 1-3；若停在 `apfs: volume 0 "System"` 之后（与 t298 7G 一致），优先看 F3/P0 修点（IPI/PSCI/时间基）。
- 截图/亮屏比例由 `boot.sh` 自动记录（`shot-t*.png`，home 判定 `bytes≥30000 && lit≥0.005`）。
- 若 xlt 12G 复现 home screen 竞态（spinner），按 BOOT-BASELINE 规则用三次取中位数，不要静默重试。
