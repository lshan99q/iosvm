# xlt P2.5 — IOKit 匹配/通知与 `IOSecureBSDRoot` panic 归因（t225）

任务：t225（deps t222）——用 call-hook 判定 `IOKitBSDInit.cpp:1042 assert(pe)` 是 **matching 线程/唤醒丢失** 还是 **personality 表没启动**。
结论：**两者都不是**。匹配线程与通知机制在 xlt 上工作正常；失败是 **`IOSecureBSDRoot` 的 30 s 实时期限到期** —— PE `GenericARMPE::start` 的尾部 `registerService()` 直到等待窗口内才执行，随后的子节点匹配/通知在 30 s 内没走完，`waitForMatchingService` 超时返回 NULL，assert 触发。

## 1. 结论与证据（run5，hook 全序列）

- 归因坐标（kernel VA）：`waitForMatchingService` `0xfffffff007a0c628`、`waitForMatchingServiceWithToken` `0xfffffff007a0c2e4`、`copyExistingServices` `0xfffffff007a024dc`、`setNotification` `0xfffffff007a0bc78`、`_IOConfigThread::main` `0xfffffff007a0a3c4`、`doServiceMatch` `0xfffffff007a01e40`、`GenericARMPE::start` `0xfffffff007a49ba4`、`registerService` `0xfffffff007a018ac`、`startMatching` `0xfffffff007a01aa4`、`pingConfig` `0xfffffff007a027a8`、`semaphore_wait/signal` `0xfffffff00731379c/0xfffffff0073135e4`。
- run5 hook 统计（`qemu.err`，146 hits）：`_IOConfigThread::main` 16、`doServiceMatch` 12、`semaphore_wait` 14、`semaphore_signal` 15、`copyExistingServices` 3、`setNotification` 2、PE `GenericARMPE::start` 1。匹配线程**确实被创建并执行**，`_IOConfigThread::main → semaphore_wait → doServiceMatch` 链路完整（NVRAM 三服务也按异步匹配路径走通）。
- 关键事件序（`XLTHOOK` 按时间）：
  - `#37 GenericARMPE::start`（PE 启动入口，x0=PE `0xfffffff8ea5c2100`），随后 `platform "D22AP"` 打印（kprintf `[276891.347]`）。
  - `#128/129 wait`（100 ms 尝试，另一个调用者）→ `#130 copyExisting` → 返回 NULL。
  - `#134/135 wait`（**`IOSecureBSDRoot`，x1=`0x6fc23ac00` = 30 s**）→ `#136 copyExisting` → **x0=NULL** → `#138 setNotification` → `#139` 返回 notifier `0xfffffff71dd50d80` → 睡眠。
  - 睡眠期间：`#140 configThread::main`、`#141 doServiceMatch(nub=0x71dd693a0)`、**`#142 registerService(x0=PE，lr=GenericARMPE::start+0x370)`**、`#143 startMatching(PE)`、`#144 pingConfig`、`#145 configThread 创建`、`#146 main`。
  - 之后即 panic：`assert(pe)`。`copyExistingServices` 两次都 NULL；`setNotification` 装上了 notifier，但 30 s 内没有任何匹配通知把 `result` 置上（若 `syncNotificationHandler` 跑到，会把 `*ref=newService` 并 `WAKEUPNOTIFY`，assert 就不会失败）。
- PE 子节点匹配的开始点被卡在等待窗口内：PE 自己的 `registerService()`（`#142`）发生在 wait 的 `setNotification`（`#139`）之后；`startMatching→pingConfig→新 config 线程`（`#143–146`）刚铺开 30 s 期限就到了。也就是说 **PE 的 personality 表条目确实启动了**（`GenericARMPE::start` 执行、`IOService::start` 调用、`registerService/startMatching` 都发生），只是相对 `IOSecureBSDRoot` 太晚。
- 时间基准解释（与 t222 一致）：引擎 `CNTVCT/CNTPCT` 直接取 host `CLOCK_MONOTONIC`（`xlt/src/p2.cpp:294`），xlt 上 guest 时间戳从 ~276,000 s 起（TCG 从 ~14 s 起）。30 s deadline 是**真实墙钟 30 s**；单 vCPU + P2 解释器在 30 s 内推进的 kernel 指令数远小于 TCG（xlt kernel 启动 ~8–20 min，TCG < 1 min），所以这条 BDS→BSD-root 路径在 xlt 上“走不完”。TCG 同镜像（`tcg7g1`，serial 263,612 B）无此 panic。
- 排除项：payload/varstore/ESP/DT/内核与 TCG 相同（`/data2/xlt-work/t133/esp`、`t145` vars `b5d61568…`、`QEMU_EFI_64M.fd`）；不是固件抖动（run5 正常到 BSD root）；不是通用 matching 线程丢失（main/doServiceMatch 都在跑）；不是 personality 未启动（PE start 与注册都发生）。

## 2. 复现配方（不改 guest）

```
XLT_CALLHOOK=$(cat /data2/xlt-work/t225/hookenv) XLT_CALLHOOK_LIMIT=200000 \
  xlt/qemu/p2/boot.sh --machine xlt --smp 1 --mem 7G \
  --efi /home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  --vars /data2/xlt-work/t145/vars-t145-7g.fd \
  --esp /data2/xlt-work/t133/esp --timeout 3600 --out /data3/xlt-logs/t225/hookN
```
- hook 打印格式 `XLTHOOK pc=… insn=… x0..x7 sp lr el`（env `XLT_CALLHOOK` 逗号分隔 PC；实现见 `/data2/xlt-work/t225/p2-callhook.patch`）。
- 诊断补丁已从共享树回退（`git status` 干净）；QEMU 诊断二进制 sha `0a3f06ff…`，最终提交不需要它。
- run5 产物：serial 55,830 B sha `17767e71…`，qemu.err 146 行 sha `91ea9240…`；run1–run4 见 `/data3/xlt-logs/t225/`。

## 3. 排除/未决

- 未决 1（时间线量化）：需要给 `XLTHOOK` 加 `t=`（host ms），并 hook `instanceMatch`/`invokeNotifier`，才能把“PE 子节点匹配完成”与 30 s deadline 画在同一轴上；当前证据已足以定位到“PE 注册太晚 + 30 s 实时窗口不够”，但无法证明子节点匹配是否在 30 s 内完成。
- 未决 2：同一 `-M xlt` 7G 在 `_skmem_sysctl_init` 的 abort（FAR `0xfffffff7e32d0000`，P2WALK lvl3=0）在 TCG 对照中未复现；t210 的“指针 vs 权限”判别仍未闭环，留给后续（与 t226 的 `xlt_boot` 复现一起）。
- 修复方向：优先提高 kernel 吞吐（P3 JIT/code cache，code3 的 p33），而不是改 IOKit 通知代码；P3 落地后重跑同配方，若仍 assert 再按未决 1 的 hook 集合做逐点对照。

## 4. 结论一句话

xlt 的 IOKit config 线程、matching job、semaphore 唤醒都正常工作；`IOSecureBSDRoot` panic 是 **PE `registerService` 在 30 s 实时等待窗口内才发生、后续匹配没赶上 deadline**（xlt 单 vCPU 引擎吞吐 ~2 个数量级慢于 TCG），不是 matching 唤醒丢失，也不是 personality 未启动。
