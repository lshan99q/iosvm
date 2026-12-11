# xlt smp4 唤醒丢失与 AP 取指中止（t361，半成品）

状态：**任务在 Stage 0/1/2A 优先级调整下暂停（cancelled）**。本文记录已完成的取证、已排除项与下一步建议，不含最终根因结论。

日志：`/data3/xlt-logs/t361/`（rep11 12G smp4 有 `XLT_GIC_DIAG`/`XLT_SMP_DIAG` 全量诊断；rep12/rep13 镜像准备失败，未作为证据）。

## 1. 结论摘要（当前证据能支持的）

| 问题 | 当前状态 |
|---|---|
| 12G smp4 全核 idle 停 400 s（丢唤醒） | **未复现出“IRQ 已到却没人取”**：stall 期间没有任何 `XLTWFI rawpend!=0`；AP 在 stall 前能正常收到 timer PPI 27 和 SGI 0。倾向 guest 侧（XNU idle/线程等待）无 deadline 的死等，但未定死 |
| 7G smp4 fetch abort（pc 落 GEN1 zone 数据） | 仅复现 1 次（rep8）；IC IVAU 的跨核失效在 LibXlt 层实际是全局的（见 §4），因此“AP 看不到新代码”的假设弱化；未能取到 `XLTPTE` 未命中证据 |
| CPU_ON/CPU_OFF、`-5` | **已排除引擎问题**（t352/t358：CPU_ON 正常、CPU_OFF 正常、-5 是 Coresight 缺失的 dump 盲区） |

## 2. 12G smp4 丢唤醒的现场证据（rep11）

运行：`/data3/xlt-logs/t361/rep11`，`-smp 4 -m 12G`，`XLT_SMP_DIAG=1 XLT_GIC_DIAG=1`，360 s 超时。

- IRQ 投递：`XLTGIC take` 共 2285 条（上限 4000 未触顶）：
  - intid=27（虚拟 timer PPI）：1664 次；intid=0（SGI）：93 次；
  - 按 CPU：cpu0=1595、cpu1=54、cpu2=56，cpu3 更少 —— **AP 确实收到了 PPI 27 和 SGI 0**，不是 GICR 未使能/PPI 未投递。
  - 采样行：`pmr=ff igrp=1 ctlr=00000052 ien0=08000003 rawpend=08000000`（GICD_CTLR.ARE=1、GICR_ISENABLER0 位 27 置位）。
- stall 点：serial 32,004 B 停在 `BSD root: md0`（比 rep7 的 “painting a 1125x240 band” 更早，说明 stall 点不稳定，可能是同一 guest 死锁的不同表象）。
- stall 期间：`XLTSMP beat` 仍持续（cpu0 720000 slices、cpu1/2 660000），slice reason 在 `halt`/`wfi` 间循环；PC 采样 `_ml_set_interrupts_enabled+0x0`、`_processor_start_reason+0x2b4`、`_cchmac+0xbc`、`_bsd_setthreadname+0x58`。
- **无 `XLTWFI` 行**：本次诊断只记录 `rawpend!=0`（有使能中断 pending）或前 20 次/每 5 万次 park；一条都没有 → stall 时没有任何 vCPU 在“有中断可投递”的情况下 park，**排除“引擎把 pending IRQ 丢在 WFI 外”**这类直接 bug。
- 但 stall 后是否还有新 IRQ 到达未定：需要把 `XLTWFI` 的 timer 状态（vctl/vcval/pctl/pcval/now）在**每 N 次 park** 打印并跑满 400 s 才能区分“guest 无 deadline”与“deadline 已过但 line 未置位”。该增强已编码（p2.cpp WFI stall 分支），尚未取得有效运行。

## 3. 7G smp4 fetch abort（未定死）

- rep8 一次性证据：`pc 0xfffffff51bce8800`、esr `0x8600000f`（EC=0x20 instruction abort from EL1，DFSC=0xF permission fault L3）、pc==lr、SP 在 `0xfffffff9d902xxxx`（cpu1 栈）→ EL1 执行流跳到“ZONE_GEN1 数据区”。
- 该地址与 `ipc_hash.c:286`（cpu1）同批出现；TCG 同配方（7G/12G smp4）均无此现象。
- 需要的最小实验（未做）：JIT 侧对 `blr/br/ret` 目标加“必须落在 kernel text（0xfffffff007xxxxxx/0xfffffff008xxxxxx）”断言并带 `cpu/pc/lr/target` 日志（与 code5 t362 的分工），一次 smp4 即可抓到“谁把数据当代码”。

## 4. 跨核 icache/页表一致性分析（读码结论）

- `xlt/src/p2.cpp` GIC/WFI：每 vCPU 独立 GICR 副本；`gic_irq_pending` 需 GICD_CTLR.ARE 且 ICC_IGRPEN1；WFI 慢路径先 `timer_update()`，有 pending 就 `take_irq`，否则 park 并 end slice。
- `xlt/src/libxlt.cpp:1136-1157`：某个 engine 的 `pending_invalid_pages` 被消费时，按 VA/PA **无差别删除 L1/L2 中所有 cpu 的块**（BlockKey 含 cpu，但删除不按 cpu 过滤）→ 只要有一个 vCPU 执行 `IC IVAU`/`IC IALLU`，其它 vCPU 的对应块也会失效。**跨核 icache 失效在模型上成立**。
- `xlt/src/p2.cpp:455 ic_ivau` 只在本 engine 的 compiled_va/pa_pages 里找页；若目标页只在**其它 vCPU** 编译过，本 engine 返回 false、JIT 不退出，但最终全局块缓存仍会因其它路径失效；这一细节需要 fixture 才能确认没有漏网（建议：两 vCPU 共享 JIT 缓存，cpu0 编译页、cpu1 改码后 `ic ivau`，验证 cpu0 旧块被逐出）。

## 5. 已排除项

1. CPU_ON 未调用：否，`xltm_psci_cpu_on` 正常、3 次/启动，AP 到 `_cpu_idle`。
2. CPU_OFF/-5：CPU_OFF 正常；`-5` 为 `coresight_base[UTT]==0` 的 dump 盲区，非停机失败。
3. GICR 未使能/PPI 未投递到 AP：否（§2 计数）。
4. WFI 在“有 pending”时仍 park：本次证据中未出现。
5. 镜像/固件问题：TCG 同配方可到 launchd，排除。

## 6. 复现

```bash
# 12G smp4，带诊断（引擎二进制需含 XLT_GIC_DIAG/XLT_SMP_DIAG 补丁）
L=/data3/xlt-logs/t361/rep11
Q=/data2/xlt-work/t356/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64
XLT_SMP_DIAG=1 XLT_GIC_DIAG=1 $Q -M xlt -accel xlt -smp 4 -m 12G \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=$L/vars.fd \
  -object memory-backend-file,id=ram,size=12884901888,mem-path=$L/ram12g.img,share=on \
  -machine memory-backend=ram -display none -serial file:$L/serial.log -monitor none -no-reboot
```

诊断代码位置（未提交，均在工作树 `/data3/xlt-work/t358/wt/xlt`）：`src/p2.cpp` 的 `gic_diag()`/`gic_diag_pending_raw()`/`diag_irq()`、WFI stall 分支的 `XLTWFI ... vctl/vcval/now`；`src/libxlt.cpp` 的 `XLTSMP cpu_on/cpu_off/slice/beat`。

## 7. 给后续的建议（Stage 0/1/2A 期间不做）

1. 先做 §2 的 timer 状态增强运行（一次 12G smp4，400 s），即可判定 guest 无 deadline vs 引擎漏唤醒。
2. JIT 目标断言（code5）优先于继续猜 fetch abort。
3. 若恢复多核：把 `ic_ivau` 改为广播（与 `p2_ic_invalidate` 一致），并补两 vCPU fixture。
