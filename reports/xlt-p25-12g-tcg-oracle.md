# t341 — 12G TCG 参考：smp4 主屏与 smp1 上限

scope: 纯 TCG 参考（不改仓库代码）。QEMU: `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`（8.2.2 + xlt patches）。日志/脚本：`/data3/xlt-logs/t341/`。跑测时主机 load 7.5→16，全部为实测值。

## 1. 配方（可复现的最终参数）

由 `boot12g`（t306 草稿，`/data3/xlt-logs/t341/boot12g-smp4.sh|smp1.sh`）调用 `xlt/qemu/p2/boot.sh`：

- 机器/CPU：`-M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 -smp 4|1 -m 12G`
- pflash：`-drive if=pflash,format=raw,readonly=on,file=images/efi64.fd` + `vars-base.fd` 每跑复制（`--vars-fresh`）
- ESP：`esp/`（`EFI/BOOT/BOOTAA64.EFI`），`-drive file=fat:rw:.../esp,format=raw,if=virtio,readonly=off`
- payload：`-device loader,file=images/payload.bin,addr=0xF0000000,force-raw=on`（payload sha256 `74a987b8…`，内含 `loader_return_after=1440 cpus=4 fb_beat=0`）
- 显示/输入：`-device ramfb -device virtio-tablet-device -device virtio-keyboard-device -device virtio-gpu-pci`
- RAM 后端：`-object memory-backend-file,id=ram,size=12884901888,mem-path=<img>,share=on -machine memory-backend=ram`
- 其它：`-global virtio-mmio.force-legacy=false -display none -no-reboot`，`-serial file:serial.log`，QMP/monitor unix socket
- RAM 镜像（sparse 12 GiB）：`truncate -s 12G` + 在 PA `0xBC000000` 写入 pristine `system.apfs`（`/home/lshan/DSH-desktop/iosvm-work/hakios-xnu-kernel/userland/system.apfs`，2,476,752,896 B，sha256 `3c5c530070562f0acae6b33486ea64e7e1a5e099443566f393bb18e1ca755779`）。两跑重建后 APFS 区校验均为 `3c5c5300…`（boot12g 内置 assert）。**不要**复制共享 `boot/ram.img`（已被写脏）。

## 2. smp4 参考（PASS home）

| item | value |
|---|---|
| markers (wall) | loader +9 s, darwin +11 s, pages +11 s, mac +11 s, lsd +97 s, frames +682 s, **home +817 s** |
| serial | 541,531 B, sha256 `aeae48de0fe842890fc91a602978e827f5111404a7b6622695777de72825e306` |
| duration / load | 821 s（load 7.54→15.95） |
| home shot | `shot-t817.png` **301,855 B**, lit **0.4320**, sha256 `3c66619e35cf8a32…`, 1125×2436 |

screendump 时间点（frames 后每 30 s，crop 1125×2436）：

| t | bytes | lit | sha256(16) |
|---|---|---|---|
| +712 s | 8,061 | 0.0000 | `dc47d55483b7816c` |
| +733 s | 8,061 | 0.0000 | `dc47d55483b7816c` |
| +754 s | 8,061 | 0.0000 | `dc47d55483b7816c` |
| +775 s | 8,061 | 0.0000 | `dc47d55483b7816c` |
| +796 s | 12,653 | 0.0107 | `87b0336127cade4a`（Apple logo） |
| **+817 s** | **301,855** | **0.4320** | **`3c66619e35cf8a32`（home）** |

## 3. smp1 参考（也能到 home）

| item | value |
|---|---|
| markers (wall) | loader +12 s, darwin +14 s, pages +14 s, mac +14 s, lsd +211 s, frames +1147 s, **home +1260 s** |
| serial | 449,293 B, sha256 `ed91a5b27239da9a2571d1c96b013e72f79226d1801324bac30367fc9bfca7d0` |
| duration / load | 1263 s（load 13.13→11.95/16.00） |
| home shot | `shot-t1260.png` **308,329 B**, lit **0.4275**, sha256 `ffe609ff50dafdaf…` |

screendump：+1177/+1198/+1219 s 8,061 B lit 0（sha `dc47d554…`），+1239 s 12,653 B lit 0.0107（logo `87b03361…`），+1260 s home 308,329 B lit 0.4275。

结论：**smp1 12G 在 1800 s 内可以到主屏**（本机 load 13 下 +1260 s），因此 smp1 冒烟的上限是 `home`，不是 launchd；smp4 更快（+817 s）。

## 4. HOME 判定规则的精确 lit 阈值

来自 `xlt/qemu/p2/boot.sh` 的 `take_shot`：

1. QMP `screendump` 写 P6 PPM；截取左上 `min(1125,w)×min(2436,h)`（本机 1125×2436）并转 PNG。
2. `lit` = 该 crop 内满足 **`max(r,g,b) > 32`** 的像素所占比例（0–1，打印保留 4 位小数）。
3. **HOME = PNG 字节数 ≥ 30,000 且 lit ≥ 0.005（0.5 %）**；两个条件必须同时满足。
4. 截图节奏：首次 `frames` marker 后每 30 s 一张，拍到 home 即停；未到 home 时超时/退出前补一张 `shot-final.png`。

参考：黑屏/Apple logo 的 8,061 B / lit 0.0000 与 12,653 B / lit 0.0107 都不满足；301,855 B / 0.4320 满足。

## 5. 备注与偏差

- 本机 load 高于 t306（10.8–12.0）：smp4 home +817 s（t306 +776 s），smp1 home +1260 s；两者均 PASS，未见 `initproc/libSystem` 脏镜像 panic。
- smp4 串口里出现一行 `panic(cpu 1 …): Ticket spinlock timeout after 61412389 ticks`（cpu1），但系统继续启动并最终到达 home；smp1 串口无该行。据此该行不作为 gate 失败信号，仍需 t339 的 xlt SMP 修复后对照。
- 两次 serial 均无 `END OF LOG`（未因 panic 停机），home 判定使用截图条件。
- 镜像跑完已清理（sparse 12 GiB ×2，实际 6.0G/5.5G）；保留 serial、截图、脚本、command.txt。

## 6. 交接给 xlt gate

xlt 12G 复跑时应使用同一配方与 HOME 规则（bytes≥30,000 && lit≥0.005），并至少覆盖：smp4 home 时间（参考 817 s，load 高时放宽到 1800 s）、smp1 home（参考 1260 s）、frames/home 截图 lit 与 sha。若 xlt 12G smp4 在 1800 s 内未到 home，按 boot.sh 的 `shot-final.png` lit 记录停点。
