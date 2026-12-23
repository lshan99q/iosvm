# t381 — 12G 零页取指：最后分支环（XLT_LASTBR）取证

日期：2026-12-10 · 作者：code4 · 关联：`reports/xlt-p25-stale-addend-audit.md`（同任务，TLB 侧结论）、t372（294-ENOMEM）、t375（SPSR 掩码）
状态：**TLB 侧已定死**（stale addend 排除）；分支环已实现并多次重跑，零页形态在本轮重跑中未再复现（详情见 §4）。
诊断开关：`XLT_EXC_DUMP=1 XLT_MMU_AUDIT=1 XLT_LASTBR=1`，全部默认关、**不提交**。

## 1. 结论（当前证据）

1. **零页不是 SoftTLB stale addend/ASID 复用**：在每一个零页致命点上，TLB 命中的 PA 与强制 4 级 walk
   的 PA 完全一致（run1 `0x1918a9000`、run3 `0x1918a173c`、run4 `0x1918b4f94`），fsc=0。
2. **页表本身 present、可执行**：run4 的 L3 raw = `0x200001918b4ec3`
   （valid table、AF=1、AP=1、UXN=0），PA=0x1918b4000。不是“单页未映射”。
   （**更正 2026-12-11（t385）**：当时“用 RAM 基址 0x180000000 回读 20 KB 全 0”的偏移算错了。
   此机器的 RAM 基址是 `0x40000000`（`XLT_RAM_BASE`，见 `hw/arm/xltm.c` 与 `p2.cpp kRamBase`），
   正确偏移是 `0x1518b4000`，不是 `0x118b4000`。因此 t381 的“指向全零物理页 / 页入丢失”结论
   不成立；t385 追写后已证该 PA 的页在 RAM 镜像里是**非零 launchd 代码**，真正的问题是引擎读到 0，
   见 `reports/xlt-p26-zero-page-trace.md`。）
3. **进程身份确定**：run4 串口 `hakios: exec pid=1 path=/sbin/launchd` → `coredump (launchd, pid 1)`
   → `Panicked task ... pid 1: launchd`；致命 VA 0x100c7cf94 落在 launchd 的 `__TEXT`
   （PIE slide 后，各 run 不同：run1 0x10091d000、run3 0x10173973c、run4 0x100c7cf94）。
4. **两次致命形态**：A 形态=取到零字（run1/3/4），B 形态=dyld check_np 返回 0xc(ENOMEM) 后被当指针
   （run6/run7：`ec=0x24 far=0x8 x0=0xc`）。B 形态与 t372 一致，属同一 12G 适配问题的另一分支。
5. **分支环代码已就位**（run() 与 step_one() 双路径），但 A 形态在环就位后的 5 次重跑
   （run4 环未生效、run5 早死、run6/7/8 均为 B 形态）没有再次出现。A 形态的 run1/3/4 都早于
   step_one 记录点（run4 只有 run() 记录点，因此环为空）。**零页分支本身尚未抓到**，但 TLB 侧结论不受影响。

## 2. 取证实现（诊断，不提交）

`xlt/src/p2.cpp`：

- `LastBr {from, to, x0, x1, x8, x9, x30, word, type}`，`lastbr[64]` 环形；`type`：`E`=eret、`S`=svc/trap、
  `B`=b/bl/br/ret、`X`=其它非顺序转移。
- 记录点两处：`run()` 循环（p2.cpp:2857 的 pc 更新之后）与 `step_one()`（p2.cpp:3154 之后）——
  12G 启动实际走 `step_one`，第一版只挂 `run()` 时环是空的（本轮踩过的坑，已修）。
- 触发：`fetch()` 读到 `word==0`（任意页内偏移）且 `XLT_LASTBR` 置位时，打印
  `ZEROPAGE pc/el/pstate/sp/ttbr0/x0/x1/x8/x9/x30` + 最近 64 条 `LASTBR`（限 3 次）。
- 配合 `XLT_MMU_AUDIT`：异常时打印 `AUDIT pc/insn/tlbhit/pa/fresh/pa_fresh/fsc/ttbr*/tcr/asid/gen/epoch`、
  16 字节物理回读、32 条取指环；`audit_walk_raw` 打印逐级 raw 表项（索引公式已修正为
  `shift=12+9*(3-level)`、start level 宽度 `va_bits-shift`）。

## 3. 12G 复现配方

```bash
L=/data3/xlt-logs/t381/runN
truncate -s 12G $L/ram12gN.img
dd if=/home/lshan/DSH-desktop/iosvm-work/hakios-xnu-kernel/userland/system.apfs \
   of=$L/ram12gN.img bs=1M seek=3008 conv=notrunc status=none
env XLT_EXC_DUMP=1 XLT_MMU_AUDIT=1 XLT_LASTBR=1 \
  bash xlt/qemu/p2/xlt12g-capture.sh --smp 1 --timeout 900 --label lastbr \
  --out $L --ram $L/ram12gN.img --qemu /home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64
```

（镜像偏移 = guest PA − 0x40000000（`XLT_RAM_BASE`）；QEMU 12G 后端 `/data3/xlt-work/...` 与本轮各 run 独立镜像。早期版本误写为 0x180000000，已更正。）

## 4. 逐 run 结果

| run | serial | 形态 | 关键点 |
|---|---|---|---|
| 1 | 13,232 B | A 零页 | pc=0x10091d000（页对齐），tlb=fresh=0x1918a9000，物理 16B 全 0，前 32 条取指严格连续 |
| 3 | — | A 零页 | pc=0x10173973c（**非页对齐**），tlb=fresh=0x1918a173c |
| 4 | 13,232 B | A 零页 | 8 次 EL0 demand fault（0x100c83c00…0x100cbf554）后 pc=0x100c7cf94；L3 raw 有效；PA 0x1918b4000（早期按错误基址判“20KB 全 0”，已作废，见更正） |
| 5 | 12,610 B | 早死 | `unexpected SIGKILL of init`，未到零页 |
| 6 | 13,342 B | B ENOMEM | `ec=0x24 pc=0x100127eac far=0x8 x0=0xc` |
| 7 | 13,342 B | B ENOMEM | `ec=0x24 pc=0x10055beac far=0x8 x0=0xc` |
| 8 | 13,342 B | B ENOMEM | `x0=0xc` 形态，仍未复现 A；环未触发 |

## 4.1 关于“为什么 A 形态不再出现”

run1/3/4 的 A 形态（13,232 B）与 run5–run8 的 B 形态（12,610/13,342 B）在时间上相关于诊断代码的
变化（尤其 step_one 里每指令 `getenv("XLT_LASTBR")` 的调用会改变时序），但更像 12G 启动本身的
随机性（t356 记录过 distro boot 约 50%）。无论哪种，A 形态的**页表/TLB 证据**在 run1/3/4 已齐全；
缺的只是“进入零页的最后一条分支”这一项，环已挂好，下一次 A 形态出现即可自动打印。

## 5. 对根因的判断与给 code5 的修点

- **不是 TLB/页表遍历缓存错**（已定死）。零页 = “页已经按 PTE 映射好，但内容从未被写入”。
- launchd 的 `__TEXT` 是 file-backed：内核 page-in 应把文件页读进 UPL 再 `pmap_enter`。页为全零说明
  该路径的**数据写入没落到这个 PA**（读路径/别名）或内核选择了零填充回退（读失败但被忽略）。
- 因此下一步是页入内容取证，而不是 TLB：
  1. 在 `pmap_enter`/`ubc` 复制完成后，对目标 PA 打点（记录 `pa`、写入长度、源 buffer），看是否真的写过；
  2. 若写过但回读为 0 → 写路径/别名（physmap 映射、cache 属性）；若从未写 → 页入代码走了零填充分支
     （在 TCG 上同点对照该分支为何不同）；
  3. 与 t382 的 TCG 同点 gdb 断点（launchd __TEXT 页入 handler）配合，比较 `ubc_msync`/`pmap_enter` 的入参。
- 建议保留 `XLT_LASTBR`/`XLT_MMU_AUDIT` 作为后续定位工具（默认关），**分支环本身不构成修复**。

## 6. 复现与回退

- 复现：§3 命令；A/B 形态随机，重跑多次；串口 sha 与 `result:` 行见各 run 的 `runN.log`。
- 诊断代码只在 `/data3/xlt-work/t377/root/xlt/src` 的私有副本与重链的 QEMU 二进制里；主仓库
  `reports/` 只落文档。回退：重建共享 `libxlt.a`（或 `git checkout` 主树 xlt/src）即可，无提交。
