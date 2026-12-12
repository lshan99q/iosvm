# xlt ⇄ TCG 同点对照方法学（12G `-smp 1`）

目的：当 xlt 在某个 guest PC/阶段出现"坏值/异常"时，用同镜像、同配方的 TCG 运行在同一 guest
PC 处取寄存器/内存快照，把"引擎翻译错误"与"guest 本来就走到这条分支"区分开。本文只定方法
（代码/工具已具备，尚未固化成脚本）。

## 1. 对照点（anchor）的选取

优先用确定性高、可达性好的点：

| 编号 | anchor | 如何定位 | xlt 侧取法 | TCG 侧取法 |
|---|---|---|---|---|
| A1 | `shared_region_check_np` 入口 | guest PC（内核符号，自 kernelcache 偏移） | gdbstub breakpoint 或 `XLT_SAMPLE_PC` | gdbstub breakpoint |
| A2 | 上述函数返回 | 函数返回 PC | 同上 | 同上 |
| A3 | `_cerror_nocancel` 命中 | 崩溃 PC（本次 dyld+0x7eac） | 异常日志直接给出 | breakpoint |
| A4 | `copy_validate`/`copyio` 出错点 | 符号+偏移 | gdbstub | breakpoint |
| A5 | 主屏 marker 出现时（`hakios: srmap`、`Ignition`） | serial marker 同步点 | serial 达到 marker 后 `-S` 挂起不可行；改用 gdbstub `monitor stop` | 同 |

约束：KASLR。两次运行用同一镜像、同一 boot 参数；若 slide 不同，先按 guest 读取的
`vm_kernel_slide` 归一化后再比对 PC。

## 2. 每一侧的统一产物（JSON，字段固定）

```json
{
  "anchor": "A2",
  "pc": "0xfffffff012345678",
  "regs": {"x0": "...", "sp": "...", "elr": "...", "spsr": "...", "tpidrro_el0": "..."},
  "mem": [{"pa": "0x...", "len": 16384, "sha256": "..."}],
  "page_table_walk": {"ttbr0": "...", "par_el1": "...", "sctlr": "..."},
  "serial_markers": ["..."]
}
```

取法：
- 寄存器：QEMU gdbstub `info registers` / `monitor info registers`。TCG 侧用
  `-accel tcg -s -S` + `gdb-multiarch` 脚本；xlt 侧 `-accel xlt -s` 是否能在 guest 断点可靠
  停机**尚未验证**（xlt 的停机依赖 debug exception 注入，需 code6 先确认），若不可用则改用
  引擎侧一次性日志/`XLT_WSTORE` 旁证。
- 内存：对目标 16K 页，用 gdbstub `dump memory`（guest 虚拟地址）或 QMP `pmemsave`
  （物理地址；两镜像 RAM 布局相同，PA 直接可比）。xlt 侧额外可用 `XLT_WSTORE_PA` 的
  `block[i] nz_words/last_writer` 作为"该页由谁写"的旁证。
- 页表/PAR：gdbstub 读 `TTBR0_EL1/SCTLR_EL1/PAR_EL1`；xlt 侧若 gdbstub 不便，可在
  `p2_sysreg_read` 加一次性日志（新增 env 门控，实现前先与 lead 对齐命名）。

## 3. 流程

1. 固定变量：同一 `ram12g` 模板 sha、同一 payload/ESP、同一 `-smp 1`、同一 `XLT_CACHE=off`、
   同一 `XLT_WSTORE` 设置（对照时环不影响执行，但保持相同以减少变量）。
2. TCG 先跑：`-accel tcg -s -S`，脚本在 anchor 处断下，dump 产物→`tcg/<anchor>.json`，继续
   运行到下一个 anchor 或 marker（TCG 该阶段已知能到 home，序列可作为"正确轨迹"）。
   （anchor A1/A2/A3 先用 `gdb-multiarch` 手工脚本验证可达，再自动化。）
3. xlt 后跑：用 code6 的确定性复现模式拿到同一 anchor 的 guest PC；`-s` 起 gdbstub，
   在 anchor 处断下 dump→`xlt/<anchor>.json`。
4. 对比脚本（待写）逐字段 diff：寄存器全等/差异、内存 sha256 相等/差异、页表项差异；
   输出"首个偏离字段 + 地址 + 两侧值"。
5. 若 anchor 处 xlt 已经崩（无法停），退化为：TCG 在 anchor 前后各 1 条指令、崩溃 PC 处的
   快照 + xlt 异常日志（寄存器/页表）逐项对照；xlt 的 `pc/far/esr` 已由 `XLT_PANIC_LOG` 类
   日志给出。

## 4. 输出清单（给 lead/code6）

- `contrast/<run_id>/<anchor>/tcg.json`、`xlt.json`、`diff.txt`（首偏离字段）。
- `contrast/<run_id>/summary.md`：逐 anchor 一行结论（一致/不一致+字段），加 serial marker
  序列（不用字节数，用 marker 文本）与镜像 sha。
- 结论模板：`anchor A2: xlt x1=..., TCG x1=... → 引擎在 {指令/系统寄存器} 处偏离`。

## 5. 已知限制

- gdbstub 在 xlt accel 下的停机点由 debug exception 注入实现，单步粒度是 block 边界，不能保证
  在任意指令停；对"指令级偏离"需把 anchor 选在 block 边界或在 `lift` 里插 `brk` 桩。
- TCG 与 xlt 的 IPI/中断时序不同，A5 类（时间相关）对照只能比较"是否到达 marker"，不能比较
  到达时刻。
- xlt 的 `XLT_WSTORE` 只记录 store 语义（设备 DMA 由 patch 0005 补）；TCG 侧无此记录，内存
  sha 仍是最终裁决。
