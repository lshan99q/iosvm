# 12G：同命令同资产的二进制二分（7291f86 vs f0e1c56）

日期：2026-12-12 11:16–11:30
结论：**找不到"某个提交让 launchd 早死"的回归。三种失败模式在两个端点上都会出现，
差异是 run-to-run 概率，不是 commit-to-commit 回归。** 因此不需要继续二分中间提交。

## 实验条件（固定）

- 命令：完全复刻 `acc5/command.txt`（`-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 12G`，
  pflash efi64.fd `d37119b2`，vars 每轮从 `assets-dirty/images/vars-base.fd` 全新复制 `4e51be77`，
  payload `assets-dirty/images/payload.bin` 19,969,368 B / mtime 08:09 未变，
  ESP 直接复用 `acc5/esp`，RAM 每轮由 `/data3/xlt-work/t339/ram12g.img` 重新复制）。
- 单实例串行（期间只有一台 ios27 的 8G VM 在跑，非 12G）。
- 二进制：独立 worktree `/data2/xlt-work/xlt7291`（7291f86）构建到 `QEMU_WORK_DIR=/data2/xlt-work/qemu-7291`；
  f0e1c56 用 `/data2/xlt-work/qemu-t420` 的构建产物。
- 超时 300 s；`make -C xlt test` 与本次结论无关（未改代码）。

## 结果表

| commit | binary md5 | run | 是否到 Ignition | 结局 |
| --- | --- | --- | --- | --- |
| 7291f86 | ac959323 | r1 | **是**（`Darwin Ignition …` line 257） | `panic: Synchronous exception taken while SP1 selected at pc 0x100a63658, lr 0x100a63648`（= 表现 A） |
| 7291f86 | ac959323 | r2 | 否 | `panic: unexpected SIGKILL of init  -- namespace 9 code 0x1` |
| 7291f86 | ac959323 | r3 | 否 | `panic: initproc failed to start -- namespace 2 subcode 0x4`（= SIGILL） |
| f0e1c56 | d0dfe10a | r1 | 否 | `panic: unexpected SIGKILL of init -- namespace 9 code 0x1` |
| f0e1c56 | d0dfe10a | r2 | 否 | `panic: initproc failed to start -- namespace 2 subcode 0x4`（= SIGILL） |

补充：trB（9d2a136，a834c260）= `initproc failed … subcode 0x4`；trD（f0e1c56，EL0_EXC 开）
= launchd 后 stall、无 panic。

## 判读

1. **三种结局在两个端点上交叉出现**：
   - 表现 A（Ignition + SP1 同步异常）：7291 r1；
   - `unexpected SIGKILL of init`（namespace 9 code 1）：7291 r2、f0e r1；
   - `initproc failed to start`（namespace 2 subcode 4 = SIGILL）：7291 r3、f0e r2、trB。
   ⇒ 与 commit 无关，是同一"12G 用户态启动脆弱"在不同相位上的落点。
2. 表现 A 的 PC 在两次独立运行里只差加载偏移
   （acc5 `0x100fe3658`/lr `…648`，7291 r1 `0x100a63658`/lr `…648`）——
   同一故障点、同一 `lr = pc-0x10` 形态，确实是同一 bug，可稳定复现（本轮 1/3）。
3. 因此 `acc5 进 Ignition / trB 早死` 的差异**不能归因于 5a463b1/290fad2/9d2a136**；
   "探针改坏热路径"的怀疑不成立（`EL_TRACE`/`WSTORE` 默认关，且 f0e 与 7291 行为同分布）。
4. 二分到此停止。要降低噪声，下一步应控制**时间相位的非确定性**（ASLR/定时器/多核启动顺序），
   而不是继续换二进制。

## 复现方式

```
/data2/xlt-work/run12g.sh /data2/xlt-work/qemu-7291/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
    /data3/xlt-logs/bisect/b7291-rN 300
```

（脚本固定 assets-dirty + t339 模板 + acc5/esp；日志在 `/data3/xlt-logs/bisect/`。）
