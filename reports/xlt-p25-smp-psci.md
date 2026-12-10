# P2.5 SMP：PSCI CPU_ON 与机器侧启动模型补齐（t352）

结论先行：**`-M xlt` 的 PSCI CPU_ON 并没有缺失**。在 `5f60c1b` 上做机器侧 HVC trace，`-smp 2/4` 下
`CPU_ON(mpidr=1)` 由 BSP 调进机器，返回 0，vCPU1 随即运行并在自身 slice 里继续 `CPU_ON(2)`、`CPU_ON(3)`。
真正的断点在上游一步：**引擎把 `MPIDR_EL1` 固定成 `0x80000000`（Aff0=0），AP 在 XNU reset vector
里按 `MPIDR & 0xffff` 匹配 `cpu_data`，于所有 secondary 都命中 cpu0 的 `cpu_data`**，跳进 cpu0 的
reset handler（`start_cpu`/`resume_idle_cpu`）后数据异常/嵌套 panic——表现为“secondaries 起不来”。
把 MPIDR 的 Aff0 改成 vCPU 编号后：`-smp 2` 出现 `GenericARMPE: 2 of 2 processors are running`，
`-smp 4` 出现 `4 of 4 processors are running`，且 3 个 AP 的 CPU_ON 全部由机器接受。

## 1. 调用链证据（trace 而非推断）

在隔离 QEMU（`/data3/xlt-work/t352/qemu`，补丁来自 `5f60c1b`）的 `xltm_hvc`/`xltm_psci_cpu_on`
加了两条 stderr trace（`XLT_HVC_TRACE=1`，补丁 `patches/0002-diag-hvc-trace.patch`，仅诊断）：

`/data3/xlt-logs/t352/smp2-base`（未修 MPIDR，`-smp 2`）：

```
XLTHVC   cpu=0 fn=00000000c4000004 a1=1     # AFFINITY_INFO(1)
...
XLTHVC   cpu=0 fn=00000000c4000003 a1=1     # CPU_ON(mpidr=1)
XLTPSCI  cpu_on caller=0 mpidr=0000000000000001 entry=00000000f745d000 ctx=0
XLTPSCI  cpu_on ret=0 target=1 on=1         # 机器接受
XLTHVC   cpu=1 fn=00000000c4000004 a1=1     # vCPU1 已在跑
```

`/data3/xlt-logs/t352/smp4-fix`（修 MPIDR，`-smp 4`）：

```
XLTPSCI cpu_on caller=0 mpidr=1 entry=0xf745d000 ret=0
XLTHVC  cpu=1 fn=0xC4000003 a1=2
XLTPSCI cpu_on caller=1 mpidr=2 entry=0xf745d000 ret=0
XLTHVC  cpu=1 fn=0xC4000003 a1=3
XLTPSCI cpu_on caller=1 mpidr=3 entry=0xf745d000 ret=0
```

调用链：guest `psci_smp_start_cpu()` → `psci_call(CPU_ON)`（XNU `osfmk/arm64/psci_smp.c`）→
引擎 HVC 拦截（`p2.cpp` 的 `HVC #0`）→ 机器 `xltm_hvc` → `xltm_psci_cpu_on()` → 
`xlt_engine_reset_vcpu()`。DT `/psci` 节点、`method="hvc"`、`cpu_on=0xC4000003` 均已在机器侧
（`xltm.c:542`），不是断点。

> 与 t342/t345 “`xltm_psci_cpu_on` 一次未进”的差异：本 trace 证明在 5f60c1b 上是会进的。
> 那条结论应来自更早/不同的二进制（或未链接本 worktree 的 libxlt）；建议以本报告 trace 为准。

## 2. 根因：MPIDR_EL1 的 Aff0 恒为 0

`xlt/src/p2.cpp:2102`（5f60c1b）：

```cpp
case 0xc005: /* MPIDR_EL1 */
    *value = 0x80000000ull;      // Aff0 永远是 0
```

XNU `osfmk/arm64/start.s` 的 `reset_vector`：AP 读 `MPIDR_EL1`，取 `& 0xffff`，在
`ResetHandlerData` 的 16×MAX_CPUS 条 `cpu_data` 里按 `cpu_data->phys_id` 匹配：

```asm
mrs  x15, MPIDR_EL1
and  x0, x15, #0xFFFF
...  ldr w2, [x21, CPU_PHYS_ID]
     cmp x0, x2
     b.eq Lfound_cpu_data_entry
```

`phys_id` 来自 guest 自己的 DTB（`GenericARMCPU: cpu 1 (phys id 0x1)`）。MPIDR 恒 0 时，vCPU1/2/3
全部匹配到 cpu0 的 `cpu_data`，取到的是 cpu0 的 `RESET_HANDLER`（`start_cpu`/`resume_idle_cpu`），
于是 AP 拿着 cpu0 的上下文在 MMU-on 分支里跑，出现 t337 记录的 “AP 从 0x745d000 走 MMU-on resume
分支后 instruction abort、pc 跨 run 不稳定”，以及本次基线串口里的

```
Kernel data abort. at pc 0xfffffff0072f581c, esr 0x96000005  (DFSC=5)
Nested panic count exceeds limit 5
```

修复（`patches/0001-xlt-mpidr-aff0.patch`）：

```cpp
case 0xc005: /* MPIDR_EL1: RES1 in bit 31, Aff0 = this vCPU (PSCI affinity) */
    *value = 0x80000000ull | (uint64_t)(cpu_index & 0xffffu);
```

## 3. 机器侧本身无需改（验证而非假设）

- `xltm_psci_cpu_on()`（`hw/arm/xltm.c:286`）：`mpidr & ~0xff == 0 && target < ncpus &&
  target != cur_cpu`，`xlt_engine_reset_vcpu(target)`，返回 0，`cpu->on=true`；trace 中
  `ret=0 target=1 on=1`。
- `xlt_engine_reset_vcpu → reset_for_cpu_on()`：`pstate=0x3c5`（EL1h，DAIF 全屏蔽），PC=CPU_ON 的
  `entry`，x0=context，VBAR 继承 BSP（安全网）——与 t338 TCG oracle 的 AP reset 状态一致。
- AFFINITY_INFO 对未启动 vCPU 返回 1（off），启动后 0；`cpus[0].on=true` 在 realize 设置，
  `cpus[i>0].on=false`，因此 xnuloader 的 DT 会列出全部 core（`-smp 2` 时 2 个）。

## 4. 修复后验证

| 配置 | 串口长度 | 结果 | 日志 |
|---|---|---|---|
| `-smp 2` 7G，未修 MPIDR | 37,051 B | CPU_ON 进机器并返回 0；AP 命中 cpu0 `cpu_data`；`Kernel data abort … esr 0x96000005` + nested panic×5 | `/data3/xlt-logs/t352/smp2-base` |
| `-smp 2` 7G，修 MPIDR | 36,572 B | **`GenericARMPE: 2 of 2 processors are running`**；`hakios: exec pid=1`（launchd）；随后 `panic(cpu 1): ipc_hash.c:286 Assertion failed: entry == &table[index]` | `/data3/xlt-logs/t352/smp2-fix` |
| `-smp 4` 7G，修 MPIDR（第 1 次） | 32,479 B | **`GenericARMPE: 4 of 4 processors are running`**；CPU_ON 递归链 1→2→3 全部 ret=0；停在 `painting a 1125x240 band`（420 s 超时，无 panic） | `/data3/xlt-logs/t352/smp4-fix` |
| `-smp 4` 7G，修 MPIDR（第 2 次） | 37,053 B | **`4 of 4 processors are running`**；`exec pid=1`×2；`panic(cpu 3): ipc_hash.c:286` | `/data3/xlt-logs/t352/smp4-fix2` |
| `-smp 2` 7G，修 MPIDR（第 2 次） | 24,910 B | 固件阶段 flake：`ASSERT [BdsDxe] … !(RETURN_STATUS<0)`，未进 XNU（7G 已知 flaky） | `/data3/xlt-logs/t352/smp2-fix2` |
| `-smp 2` 7G，修 MPIDR（第 3 次） | 31,871 B | **`2 of 2 processors are running`**；到 `painting a 1125x240 band` 后超时，无 panic | `/data3/xlt-logs/t352/smp2-fix3` |
| `-smp 1` 7G，修 MPIDR（r1） | 59,642 B | 回归对照：`hakios: exec pid=1`×2（launchd.development、launchd），随后 `panic(cpu 0): ipc_hash.c:286`——与 SMP 无关（cpu0 单核同样命中） | `/data3/xlt-logs/t352/smp1-fix-r1` |

引擎单测：`make -C xlt test` → `xlt tests: pass (38 test binary(ies))`（`/data3/xlt-logs/t352/engine-tests.log`）。

EDK2 链：`-smp 2/4` 下 EDK2 的 AP 已被真正拉起（`ArmCpuDxe` 进入 AP 路径后
`Synchronous Exception at 0x7BBD51A8`）；默认 ESP 无 `startup.nsh`，该链不用于本任务验收，
仅作旁证。XNU 7G 链已满足“secondaries 启动标记可见”。

## 5. 新暴露的下一层问题（给 code5）

1. **`ipc_hash.c:286` 断言（`entry == &table[index]`）**：`-smp 1`（cpu0）与 `-smp 2`（cpu1）
   都会命中，位置在 launchd exec 时，因此**不是 MPIDR 或核间竞争专属**，而是 exec/ipc 路径的
   既有问题（此前 t348 同配方停在更早的 `kern_exec.c:7161 errno 8`，本 HEAD 走得更远才发现）。
   下一步：在 `ipc_entry_table_insert` 前后打印 `array/index/entry`、`ie_object`，与 TCG 单核
   同配方对比；若单核即可复现，则是 guest 路径/引擎语义问题，与 t349 的 LL/SC 统计分开看。
2. **`-smp 4` 停在 `painting a 1125x240 band`**：4 核均在跑（4/4），但主线程推进被卡。
   优先查 SGI/IPI 投递与 WFE/SEV：`t324` 已做 GIC SGI 广播与 per-vCPU VBAR，需要确认
   `gic_sgi_router` 在 4 核下的目标解析、以及 cooperative slice 是否让持锁 vCPU 长期饿死。
3. **EDK2 AP 入口异常 0x7BBD51A8**：若后续要用 EDK2 链验证 SMP，需对齐 EDK2 的 AP 入口契约
   （入口参数、PSTATE、MMU off、mailbox 地址），非当前 XNU 验收项。
4. `cpu 0 failed to halt with error -5: halt not supported for this configuration`：停机路径
   （`cpu 0` halt）在 SMP 下返回 `KERN_FAILURE`，只影响 panic 后的 `halt`，不阻断启动；可随后修。

## 6. 复现

```bash
# 构建（隔离，5f60c1b）
git -C '/home/lshan/iosvm&o' worktree add /data3/xlt-work/t352/wt 5f60c1b
cd /data3/xlt-work/t352/wt
QEMU_WORK_DIR=/data3/xlt-work/t352/qemu QEMU_JOBS=16 bash xlt/qemu/build-xlt.sh

# 打上 MPIDR 修复（或直接用 worktree 分支 t352-mpidr-aff0）
git apply /data3/xlt-work/t352/patches/0001-xlt-mpidr-aff0.patch

# 跑到 2/2 或 4/4
Q=/data3/xlt-work/t352/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64
./xlt/qemu/p2/boot.sh --machine xlt --smp 2 --mem 7G \
  --efi /home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  --vars /home/lshan/xlt/edk2-debug/QEMU_VARS_64M.fd \
  --timeout 300 --out /data3/xlt-logs/t352/smp2-fix --qemu $Q
grep "processors are running" /data3/xlt-logs/t352/smp2-fix/serial.log
```

trace（可选）：`XLT_HVC_TRACE=1` 加在 boot.sh 前，stderr 在 `<out>/qemu.err`。

## 7. 交付物

- 修复补丁：`/data3/xlt-work/t352/patches/0001-xlt-mpidr-aff0.patch`（唯一功能改动，2 行）
- 诊断补丁：`/data3/xlt-work/t352/patches/0002-diag-hvc-trace.patch`（仅 trace，默认关闭）
- 已提交分支（供 cherry-pick）：
  - `t352-mpidr-aff0` @ `71aa620`：基于任务快照 `5f60c1b`，端到端验证用这一版；
  - `t352-mpidr-aff0-7b28244` @ `8c805ac`：rebase 到当前 `feat/xlt-translator` HEAD `7b28244`
    （该 HEAD 仍含同一 bug；补丁上下文完全一致，`git apply --check` 通过）。
  - 端到端（2/2、4/4、38 单测）在 `5f60c1b` 上完成；`7b28244` 上的改动仅验证可应用/可编译前检查，
    合入后建议按第 6 节命令复跑一次。
- worktree：`/data3/xlt-work/t352/wt`（`5f60c1b`）与 `/data3/xlt-work/t352/wt-7b`（`7b28244`）
- 日志：`/data3/xlt-logs/t352/`（smp2-base、smp2-fix、smp4-fix、smp2-fix2、edk2-smp*、smp1-fix）

## 8. 复现注意（t356，2026-12-10）

默认的共享 RAM 镜像 `xlt/qemu/p2/boot.sh`（`$assets/ram.img`，即
`/home/lshan/xlt/p2-fixtures/boot/ram.img`）**不能与其他 QEMU 并发使用**：`memory-backend-file,share=on`
会让两个 VM 映射同一份 guest RAM。另一个 12G 运行在写这份文件时，`-M xlt` 的 EDK2 会稳定死在
`Synchronous Exception at 0x7BBD51A8`（ArmCpuDxe ASSERT），与 MPIDR 修复无关。

本次 t356 冒烟改用每次运行独立的 12 GiB 稀疏镜像（`--ram-img /data3/xlt-work/t356/ram-<tag>.img`，
`truncate -s 12884901888`）后，同一二进制 2/2、4/4 一次通过。复跑 SMP 冒烟请沿用独立镜像。
