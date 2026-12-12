# xlt P2.5 — F3（per-vCPU 状态）在 t284（F1+SMP+GICR）上的集成验证

**结论：F3 在 `ef8bc73` 上落地零文本冲突，合并补丁 `f3-on-t284.patch` 可干净 apply；
`make -C xlt test` 36/36 通过，P2 fixture 在 `-smp 1` 与 `-smp 4` 下 TCG/xlt 逐字节一致，
`-M xlt -smp 4` EDK2 到 Shell，`smp4-smoke --cpus 1/2/4` 全部 PASS（判据见 §4 的注意事项）。
剩余唯一问题是 `-smp 1` EDK2 停在 banner——**在本组合上仍复现，且与 F3 无关**（t277 脚手架既有问题）。
合入次序建议：先提交 t284（`ef8bc73`），再把本补丁作为 F3 一次独立提交。**

- 基线：`/data3/xlt-work/t284/integ` 分支 `t285`，HEAD `ef8bc73`（t277 协作式 SMP + F1 MMIO abort 修复 + GICR 窗口）
- 隔离树：`/data2/xlt-work/t294/tree`（clone 自上述树，checkout `t285`；不碰共享树、未推远端）
- 补丁：`/data2/xlt-work/t294/f3-on-t284.patch`（1087 行，9 文件，707+/41−），
  `git apply --check` 在全新 `ef8bc73` checkout 上通过（`APPLY_CHECK_OK`）
- 构建：`/data3/xlt-work/t294/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
  （117,977,584 B；`build-xlt.sh` 的 0004 SMP + 0003 ramfb 显示补丁 + F1 + F3 引擎）

## 1. 冲突点（文本无冲突，语义两处需确认）

`t292-f3-pervcpu.patch` apply 到 `ef8bc73`：**0 冲突、0 fuzz**。变动 9 个文件：

| 文件 | 内容 |
|---|---|
| `xlt/src/exclusive.{h,cpp}` | 按 PA/128B 的 per-vCPU monitor、按 vCPU 的 WFE/SEV 事件、`xlt_excl_set_peer_invalidator()` |
| `xlt/src/p2.{h,cpp}` | `Impl` 的 `excl/event_flag/tlb_epoch_local`、`g_engines` 注册表、`make_current()` 发布/节流失效、`set_cpu()`、WFE 等待与 SEV 广播、`xlt_engine_exclusive_monitor()` 解析器 |
| `xlt/src/libxlt.cpp` | `BlockKey::cpu`（翻译块按 vCPU 分键）、`exclusive_monitor()` 访问器 |
| `xlt/tests/*` | exclusive/smp_engine/pervcpu_state 测试 |
| `xlt/qemu/p2/run.sh` | 新增 `XLT_P2_SMP` 旋钮（见 §5） |

语义确认：

1. **F1 与 F3 正交**：F1 改的是 `read_phys/write_phys` 的宿主窗口白名单与 `lift.cpp` 的
   宿主兜底退出（`xlt_host_write` 4 参数 + `xlt_flat_faulted`），F3 不碰 `lift.cpp/jit.cpp`。
2. **失效钩子共用漏斗**：JIT flat store 与解释器 store 都经 `xlt_excl_invalidate`
   （`xlt/src/lift.cpp:1143`、`xlt/src/p2.cpp:1602/1622/2457/2483`），F3 把 peer 失效挂在
   这个函数里（`xlt/src/exclusive.cpp:140`），因此 lift/jit 不需要按 cpu 维度改动。
3. **翻译块 cpu 维度**落在 `BlockKey::cpu`（`xlt/src/libxlt.cpp:341`），与 p2 的 SoftTLB
   epoch 一起解决跨 vCPU 复用问题；F1 的 `BlockKey` 字段未变动，无冲突。

## 2. 单元测试

```
cd /data2/xlt-work/t294/tree/xlt
XLT_XLT_QEMU=/data3/xlt-work/t294/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 make test
→ xlt tests: pass (36 test binary(ies))
```

首次用默认 `XLT_XLT_QEMU`（旧二进制，无 F1）跑时 `mmio_guard_test` FAIL（rc=70
`guest MMIO ... failed`）——这正是 XFAIL 设计要抓的“未修复即失败”；换成本次构建后
`mmio_guard_test: pass — xlt matches the TCG oracle (11 cases)`。

## 3. P2 fixture（`-smp 1` / `-smp 4`）

```
XLT_P2_SMP=1 ./xlt/qemu/p2/run.sh   → PASS（mmu 259 / semihost 19 / exc 419 / irq 316 / exc-off 26 字节）
XLT_P2_SMP=4 ./xlt/qemu/p2/run.sh   → PASS（同一组字节数，TCG/xlt identical）
```

两次都是 `run.sh: PASS (P2.1 MMU/fault/ERET + semihosting, P2.2 exceptions and P2.3 GICv3/timer IRQ parity + pre-MMU SVC funnel)`。

## 4. EDK2 与 smp4-smoke

| 场景 | 命令 | 结果 |
|---|---|---|
| EDK2 `-smp 4` | `boot-edk2.sh 4 100` | serial 1354 B，`Shell>` 出现 ✓ |
| EDK2 `-smp 1` | `boot-edk2.sh 1 60/80/220` | serial 136 B，停 banner（220 s 仍停）✗ |
| smp4-smoke | `smp4-smoke.py --qemu <build> --cpus 1/2/4` | 三个全部 `PASS ... 800x600 with 41 distinct rows at ~21-22s` |

**注意事项（给 code5 / t284 负责人）**：

1. `smp4-smoke` 的 PASS 判据只要求“800×600 且不同行数 > 1”，TianoCore splash 就能满足。
   本次三份 `serial.log` 都只有 136 B、没有 `Shell>`；smp4 的 Shell 证据来自 `boot-edk2.sh`
   的 serial（1354 B）。若要把 smoke 当“开机到 Shell”的门禁，应加 serial 里
   `Shell>`/`startup.nsh` 的断言。
2. `-smp 1` EDK2 停 banner 在本组合（t284+F1+F3）仍复现；t292 已用 **t277-only 引擎**
   复现同样停顿，说明是 SMP 脚手架遗留问题（不是 F3 引入）。需要 code5 在 t284 分支上单独定位。
3. t292 的 smoke 失败（QMP `There is no console to take a screendump from`）在本构建上消失，
   证明 0003 ramfb 显示补丁是 smoke 可用的前提。

## 5. 对 run.sh 的小改动

`xlt/qemu/p2/run.sh` 增加

```
smp="${XLT_P2_SMP:-1}"     # 11-12 行
-cpu cortex-a76 -smp "$smp" -m 256M ...
```

fixture 本身只跑 boot CPU，这个旋钮让同一套 parity 能在 `-smp 2/4` 上跑，默认行为不变
（`-smp 1`）。已包含在 `f3-on-t284.patch` 中；若维护者想保持测试脚本零改动，可单独拆出。

## 6. 剩余量与合入次序

1. **先合 t284**：`ef8bc73`（t277 + F1 + GICR）作为一次提交（其报告见
   `reports/xlt-p25-smp4-fix.md`）。
2. **再合 F3**：`f3-on-t284.patch` 作为独立提交；不需要 rebase。
3. code5 接手项：`-smp 1` EDK2 banner 停顿（SMP 脚手架）、smoke 判据加严、
   F1 的 `xlt_host_probe_read` 探针路径（lifter 取指）不属于 F3 范围但值得在 SMP 联调时复查。
4. 7G 未在本任务跑（exp 在 t286 单实例），F3 的 4 核 7G 验证留给后续集成任务。

## 7. 复现

```bash
# 隔离树
git clone /data3/xlt-work/t284/integ /data2/xlt-work/t294/tree
cd /data2/xlt-work/t294/tree && git checkout t285          # ef8bc73
git apply /data2/xlt-work/t292/t292-f3-pervcpu.patch

# 构建 QEMU（/data3，避免 /data2 空间不足）
QEMU_WORK_DIR=/data3/xlt-work/t294/qemu bash xlt/qemu/build-xlt.sh
Q=/data3/xlt-work/t294/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64

# 测试
cd xlt && XLT_XLT_QEMU=$Q make test
XLT_P2_SMP=1 XLT_XLT_QEMU=$Q ./qemu/p2/run.sh
XLT_P2_SMP=4 XLT_XLT_QEMU=$Q ./qemu/p2/run.sh

# EDK2
bash /data2/xlt-work/t294/boot-edk2.sh 4 100     # → /data3/xlt-logs/t294/boot-smp4/serial.log
python3 xlt/qemu/p2/smp4-smoke.py --qemu $Q --cpus 4 --timeout 300
```

产物：补丁 `/data2/xlt-work/t294/f3-on-t284.patch`；日志 `/data3/xlt-logs/t294-*.log`、
`/data3/xlt-logs/t294/`。

## 8. t298：rebase 到新 HEAD 并提交（2026-12-09）

`823aad7 feat(xlt): make SMP translator state per-vCPU`（author lshan99q）已 push 到
`origin/feat/xlt-translator`（fast-forward `60697a3..823aad7`）。rebase 零冲突；
`870d680..60697a3` 只改 `xlt/qemu/p2/ACCEPTANCE.md`、`P2.4-STATUS.md` 与 reports，
`xlt/src`/`xlt/tests`/`xlt/qemu/patches` 零差异，验证沿用 §2–§4。

在新 HEAD（`823aad7`，引擎源码与 `870d680` 相同）上补跑 7G `-smp 1/4`（debug 固件，
`XLT_CACHE=off`，`boot.sh --mem 7G`）：

| 场景 | serial | sha256 | 停止点 |
|---|---|---|---|
| 7G `-smp 1` fresh | 32,778 B | `f7dbd5e5319bf8bc…` | `xlt: unsupported P2 instruction 6e20292c at fffffff00759aeac` = `uaddlp v12.8h, v9.16b`（引擎缺 UADDLP 解码，t303 修）；与无 F3 基线逐状态一致 |
| 7G `-smp 4` | 47,204 B | `273085b283711d92…` | 越过 uaddlp，进入内核 nested panic（`Nested panic detected - entry count: 2..125`），属 4 核 SMP 既有状态，不是 uaddlp 提前打断 |

结论：F3 不引入 7G 回归；`-smp 1` 到 errno8 的里程碑被引擎 UADDLP 缺口挡住，等 t303。
