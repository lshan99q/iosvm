# xlt per-vCPU exclusive monitor / WFE-SEV / TTBR0+SoftTLB 原型（t292）

状态：完成（F3 原型，供 code5 合 SMP 时直接接入）。
基线：`e2dc314` + t277（cooperative multi-vCPU 脚手架）；改动只在隔离 worktree 中，未提交到共享树/远端。
补丁：`/data2/xlt-work/t292/t292-f3-pervcpu.patch`（F3-only，8 文件，+703/−40，`git apply --check` 干净）、
`/data2/xlt-work/t292/t292-f3-on-e2dc314.patch`（t277+F3，可直接打到 e2dc314）。
工作树：`/data2/xlt-work/t292/tree`（引擎/测试）、`/home/lshan/xlt/t292-base2`（t277 基线，用于生成补丁）、
隔离 QEMU：`/home/lshan/xlt/t292-qemu-src`（hardlink 副本 + `0004-hw-arm-xlt-cooperative-smp.patch`，共享源码树未改）。

## 1. 结论

1. **per-vCPU exclusive monitor（按 PA）** 落地：每个 vCPU 一个 `ExclusiveMonitor`，128 B granule、保留位与重叠语义不变；
   原来的 `thread_local` 单实例降级为“宿主侧兜底”，vCPU 内的 `LDXR/STXR` 经 `xlt_excl_*` 走当前 vCPU 的实例
   （`xlt/src/p2.cpp:123`、`xlt/src/p2.cpp:2621`、`xlt/src/p2.cpp:2912` 附近的 resolver）。
2. **跨 vCPU 监视器失效**是 SMP 正确性的第二个必要条件，原实现缺失：A 的 `LDXR` 之后 B 向同一 PA 存数，A 的 `STXR`
   仍会成功（丢更新）。现在每个 store 在失效本地监视器后，通过新钩子 `xlt_excl_set_peer_invalidator()`
   （`xlt/src/exclusive.cpp:140`）遍历已注册 vCPU（`g_engines`，`xlt/src/p2.cpp:51`）逐 CPU 失效同一 PA 的 monitor
   （`xlt/src/p2.cpp:2621`）。JIT flat store 与解释器 store 都经 `xlt_excl_invalidate`，两条路径同时受益。
3. **WFE/SEV 按 vCPU**：`event_flag` 不再全局；`SEV` 通过 `P2Engine::broadcast_event()` 置位所有 vCPU 的 event
   （`xlt/src/p2.cpp:2627`），`WFE` 只消费本 vCPU 的 event，无 event 时在 slice 模式置 `wait_yield` 让出切片。
4. **TTBR0 / SoftTLB per-vCPU**：`set_cpu(i,n)`（`xlt/src/p2.cpp:2633`）与 `make_current()`（`xlt/src/p2.cpp:2585`，每个切片开头调用）
   发布本 vCPU 的 TLB epoch（高位带 cpu id），块缓存 key（`BlockKey`）加入 vCPU 维度（`xlt/src/libxlt.cpp:341`），
   避免一个 vCPU 用另一个 vCPU 的 `TTBR0` 命中块缓存；`step_one()` 也会绑定当前引擎（`xlt/src/p2.cpp:2362`），
   让没有调度器直接驱动的引擎（单元测试/调试）用对 per-vCPU 状态。
5. 验证：新增 `smp_engine_test`（39 checks）+ `pervcpu_state_test`（34 checks），全套 `tests/run_tests.sh` **30 个测试二进制全过**；
   `xlt/qemu/p2/run.sh`（P2 MMU/异常/GIC 与 TCG 字节级一致）**PASS**；`-M xlt -smp 4` EDK2 启动到 UEFI Shell。
   已知问题：`-M xlt -smp 1` EDK2 停在 UEFI banner（与 t277-only 引擎同样复现，非 F3 引入）；
   `smp4-smoke.py` 的 screendump 在本机不可用（机器没有 ramfb 显示设备，QMP 报 `There is no console to take a screendump from`）。

## 2. 设计要点

| 状态 | 归属 | 实现 |
| --- | --- | --- |
| exclusive monitor（PA granule 128 B） | 每 vCPU | `P2Engine::excl()`；`Impl` 内嵌实例；`LDXR/STXR/LDXP/STXP` 用 `excl_key()`（MMU=1 时 VA→PA）|
| 跨 vCPU 失效 | 全局钩子 + 每 vCPU monitor | `xlt_excl_invalidate()` → peer hook → `g_engines` 全量失效 |
| event register（WFE/SEV/SEVL） | 每 vCPU | `Impl::event_flag`；`SEV` = `broadcast_event()`；`SEVL` 本 vCPU |
| TTBR0 / SoftTLB epoch | 每 vCPU | `tlb_epoch_local` + `publish_tlb_epoch()`（cpu id 编进 epoch 高位）|
| 代码缓存 key | 全局缓存 + vCPU 维度 | `BlockKey::cpu`（`libxlt.cpp:341`），hash/相等比较包含 cpu |
| 引擎注册表 | 全局 | `g_engines`（`p2.cpp:51`），ctor 注册、dtor 注销 |

设计取舍：
- 监视器以 **PA** 为键（硬件语义），所以跨 vCPU 失效也用 PA；解释器在 MMU=1 时先翻译再入 monitor。
- peer 失效是 O(nCPU)/store，nCPU=4，代价可忽略；单 vCPU 构建钩子为 null，零开销。
- 事件寄存器保持“电平 + 消费”语义，不排队；SEV 广播不做粘滞。

## 3. 测试与结果

新增/更新的测试（F3-only 补丁内）：

1. `xlt/tests/smp_engine_test.cpp`（新，39 checks）——两个 `P2Engine` 共享一块 RAM，按“每切片一条指令”交错执行：
   - `mmio_guard` 无关；本测聚焦 SMP：
   - 两 vCPU 各 4 次 `LDXR/ADD/STXR` 重试循环打同一计数器 → 终值恰为 8，且两侧 monitor 均清空；
   - CPU0 持锁时 CPU1 无 `LDXR` 的 `STXR` **必须失败**（旧共享 monitor 会成功）；
   - CPU1 普通 store 同一 PA → CPU0 的 `STXR` 失败（跨 vCPU 失效生效）；
   - `WFE` 无 event → `take_wfi_yield()`；`broadcast_event()` 后可继续；
   - monitor/event 不跨 vCPU 泄漏。
2. `xlt/tests/pervcpu_state_test.cpp`（新，34 checks）——`LibXlt` 双 vCPU 状态隔离（TTBR0/epoch/monitor/event）。
3. `xlt/tests/exclusive_test.cpp`（更新）——保持旧语义，新增 peer 失效与 armed 计数覆盖。

结果：
- `bash xlt/tests/run_tests.sh` → `xlt tests: pass (30 test binary(ies))`。
- `XLT_XLT_QEMU=<t292 构建>/qemu-system-aarch64 ./xlt/qemu/p2/run.sh` → `run.sh: PASS`（4 个 fixture TCG/xlt 字节一致）。
- EDK2：`-M xlt -accel xlt -m 1G -smp 4` 到 `Shell>`（serial 1354 B）；`-smp 1` 停 banner（t277 既有）。

## 4. QEMU/打包脚本

- `build-qemu.sh`：在隔离源码树应用 `0004-hw-arm-xlt-cooperative-smp.patch`，把引擎 12 个目标文件编进
  `/home/lshan/xlt/t292-lib/libxlt.a`，链接 `/home/lshan/xlt/t292-qemu-build/qemu-system-aarch64`
  （二进制 ~117.9 MB，`ninja` 增量重链即可）。
- `boot-check.sh N SEC`：`-display none`、新 vars.fd、serial 落盘 `boot-smpN/serial.log`、`XLT_SMP_TRACE=1`。

## 5. 已知限制 / 给 code5 的接入点

1. **接入点**：`P2Engine::set_cpu(i,n)` + 每个切片开头 `make_current()`；引擎 ctor/dtor 已自动注册/注销到 `g_engines`
   （peer 失效与 SEV 广播依赖它）；`xlt_excl_set_peer_invalidator` 在首个引擎构造时安装一次。
2. **仍需 code5 合入的部分**：vCPU 调度器（`LibXlt::run_vcpu` 的切片循环）调用 `set_cpu/make_current`；
   PSCI `CPU_ON` 走 `reset_for_cpu_on()` 后由调度器接管；SGI 路由（`p2_set_sgi_router`）已在 t277 就位。
3. **风险**：`g_engines` 是无锁 vector，仅适用于“单宿主线程协作调度”前提；真正多线程 TCG 化需改成 per-thread 事件或
   原子 epoch 广播。JIT 块缓存 key 的 cpu 维度只防跨 vCPU 命中，GPU/IC 一致性仍按 t277 的 epoch 方案。
4. **未覆盖**：7G 启动（本任务不做）；`-smp 1` EDK2 卡死（t277 脚手架既有，需单独定位，可能是 PSCI/DTB 单核路径）；
   `smp4-smoke` screendump 需要机器侧 ramfb 显示设备（本环境无）。
5. **F1**（high-half/设备窗口无 abort 兜底）不在本任务范围，审计见 `reports/xlt-p25-mmio-audit.md`，fixture 见
   `reports/xlt-p25-mmio-guard-fixture.md`；code5 的 F1 修复落地后，本 F3 补丁的 peer 失效路径也会覆盖那些转发点。

## 6. 复现

```sh
# 引擎单测
cd /data2/xlt-work/t292/tree/xlt && bash tests/run_tests.sh

# P2 parity（TCG 对照）
XLT_XLT_QEMU=/home/lshan/xlt/t292-qemu-build/qemu-system-aarch64 ./qemu/p2/run.sh

# EDK2 启动
cd /data2/xlt-work/t292 && bash boot-check.sh 4 90   # boot-smp4/serial.log 到 Shell
bash boot-check.sh 1 90                              # t277 既有：停 banner

# 应用补丁（对 e2dc314）
git apply /data2/xlt-work/t292/t292-f3-on-e2dc314.patch
```
