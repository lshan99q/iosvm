# xlt P2.6: 12 GiB Ignition 之后的 guest 内核 panic —— 定位报告

Status: **表现 A（Ignition 后 SP1 panic）根因已定位并修复**（§12，tier0 单步 pc 覆盖）；
表现 B（page-in 后执行 0 字 udf#0）已确认是**独立**的页内容问题，不再由 A 的机制产生。
Scope: `xlt/src/p2.cpp`、`xlt/src/libxlt.cpp`、`xlt/src/p2.h`、`xlt/tests/p2_pcfault_test.cpp`、本报告。

## 0. 结论摘要

| 现象 | 结论 | 证据强度 |
| --- | --- | --- |
| 表现 A：Ignition 后 `Synchronous exception taken while SP1 selected at pc 0x100fe3658, esr 0x8600000f` | **根因已定位并修复（§12）**：tier0 单步路径 `step_one()` 在指令内部已投递同步异常（`take_exception` 已把 `regs->pc` 设到 VBAR+0x200/0x400、PSTATE=EL1h）之后，仍执行 `regs->pc = cur_pc + 4`，把向量 PC 覆盖成用户 PC+4；派发器以 EL1h 执行用户指令 → EC=0x25 → PXN → EC=0x21 → `sleh_synchronous_sp1`。触发指令是 `kVecSt`（SIMD/FP store）解释器分支**未检查 `write_data()` 返回值**。修复后 3×12G 无 SP1 panic（§12.5）。 | 强（行号 + 现场 + 负控单测） |
| 表现 B：instruction-abort page-in 之后同一 PC 执行 0 字 → `udf#0`，launchd SIGILL `subcode 0x4` | **不是翻译缓存 stale**。执行点的 VA 在 TLB 命中项与强制重走页表得到的 PA 一致（`tlb_pa == fresh_pa`），该 PA 在 guest RAM 里**确实是全零**。即"页表合法、映射成功、内容为零"。 | 强（3/3 复现） |
| 与 TCG 对照 | TCG 无 `cs_blob ... 85` / `ubc_subr.c:337` / `dyld cache '(null)'`；这三者都是**guest 读到错误文件数据**的产物，与"零页"同族。 | 强（lead 基线） |

两条现象的**共同上游假设**：guest 的文件读取拿到了零/错数据（`cs_blob_init_validated`
返回 `EBADEXEC(85)`），它在不同运行里落在不同 VA，所以看起来"概率性"。

## 1. 复现与环境

xlt 侧（`xlt/qemu/p2/dyld-window.sh --run --ram 12 --smp 1 --timeout 800`，
`XLT_CACHE=off`，`-M xlt -accel xlt -cpu cortex-a76`）：

| run | 结果 |
| --- | --- |
| t420/acc4、acc5 | 越过 Ignition，随后 `cs_blob 85` → panic（表现 A） |
| t420/tr1、tr2、tr3 | exec `/sbin/launchd` 后 ~10 s：page-in 循环 → 执行零页 → `udf#0`（表现 B），3/3 |
| t420/tr4 | exec launchd 后卡在 APFS page-in，5 分钟无进展（第三种失败模式：hung） |

TCG 基线：`/data3/xlt-logs/t416-ref/serial.log`（lead 提供），同配方到 `srmap kr=0`。

## 2. 表现 B：被执行的那一页是真零，不是取到旧块

`tr3` 的引擎日志（`/data3/xlt-logs/t420/tr3/qemu.err`）：

```
TLBCHK pc=0000000100928670 tlb_ok=1 tlb_pa=00000001918a4670 fsc_t=0
       fresh_ok=1 fresh_pa=00000001918a4670 fsc_f=0
       fresh word=00000000
UDEF pc=0x100928670 word=00000000 el=0 pstate=0
```

`TLBCHK` 用的是 `translate(va, write=false, execute=true, …)` 两次调用：一次走 TLB，
一次强制重走页表（`allow_tlb=false`）。两者给出同一 PA，且 `read_phys` 读出的 8 字节
为 0；udef 前后各 4 个 16-bit 邻域同样全零。因此：

- 排除 **I-cache/翻译失效**（`xlt/src/code_cache.cpp` 的 stale 块，或写代码页后未失效）；
- 排除 **TLB 未失效**（软 TLB `invalidate_tlb*`，`xlt/src/p2.cpp:1325-1465`）；
- 排除 **4 GiB 截断**（`read_phys`/`write_phys` 全程 64 位，`xlt/src/p2.cpp:1042/1064`）。

失败前该页刚经过一轮 `EC=0x20`（instruction abort from lower EL，FSC=0x7）
→ XNU `sleh_synchronous_sp0` → page-in → `eret` 回同一 PC。XNU 返回后该页可执行、
内容为零，于是执行 0 字（`udf #0`）。这正是 `EXC-DUMP` 里 `ec=0x20` 反复、PC 不前进
（`elr` 恒等于同一 PC）之后突然出现 `UDEF` 的原因。

调用链上的关键事实：

- `tr3/serial.log`：`apfs: pagein asks for 32768 bytes at a time (page size 16384)` 之后
  `pid 1 exited -- exit reason namespace 2 subcode 0x4`；
- `tr1` 的 ring（`XLT_EL_TRACE`）显示 page-in 期间是 `irq 0x1b` → `msr-elr` → `msr-spsr`
  → `eret` 的合法重试环，**不是**嵌套异常失控：`take_exception` 的 DAIF/`in_exception`
  门控（`xlt/src/p2.cpp:2735` 等）都生效。

## 3. 表现 A：EL1/SP1 向量 + EC=0x21

XNU 侧（`xnu-src/xnu-8796.121.2/osfmk/arm64/sleh.c:521`）：

```c
void sleh_synchronous_sp1(arm_context_t *context, uint32_t esr, vm_offset_t far) {
    switch (ESR_EC(esr)) {
    case ESR_EC_UNCATEGORIZED: if (IS_ARM_GDB_TRAP(instr)) DebuggerCall(...);
    default: panic_with_thread_kernel_state("Synchronous exception taken while SP1 selected", state);
```

即：只要不是 EC=0 的 GDB trap，`sleh_synchronous_sp1` 一律 panic。`sleh_synchronous_sp1`
只由 **EL1/SP1 同步向量**（本内核的 `fleh_synchronous_sp1`，地址 `0xfffffff00745a700`）
进入。acc5 的 backtrace 符号化（`llvm-nm`，内核基址 `0xfffffff007004000`）：

```
0xfffffff007af7274  _sleh_synchronous_sp1+0x50   <- panic 调用点
0xfffffff00745a700  fleh_synchronous_sp1+0x1c    <- 向量入口
0xfffffff007af7224  _sleh_synchronous_sp1+0x0
（更外层是 _panic_trap_to_debugger / _DebuggerTrapWithState / _handle_debugger_trap 的嵌套 panic 链）
```

ESR `0x8600000f`：EC=`0x21`（Instruction Abort from **same** EL），IL=1，ISS=`0x0f`
（permission fault, level 3）。引擎侧对应路径：

- `P2Engine::Impl::deliver_fault`（`xlt/src/p2.cpp:1871`）：
  `ec = instruction ? (from_el0 ? 0x20 : 0x21) : (from_el0 ? 0x24 : 0x25)`；
- `take_exception`（`xlt/src/p2.cpp:1840-1865`）：`from_el = current_el()`，
  `offset = from_el == 0 ? 0x400 : (from_spx ? 0x200 : 0x000)`，
  `pstate = 0x3c0 | 0x5`（EL1h、DAIF 屏蔽）；
- `current_el()`（`xlt/src/p2.cpp:1219`）= `(pstate >> 2) & 3`，
  `uses_sp_elx()`（`xlt/src/p2.cpp:1224`）= `pstate & 1`；
- `eret()`（`xlt/src/p2.cpp:2235-2273`）：`pstate = saved & kPstateMask`
  （`kPstateMask = 0x00f003cf`，含 M[3:0]、DAIF、IL、PAN/UAO/SS）。

因此 acc5 的现场等价于：**`pstate` 的 EL 位在 pc 仍是用户地址时是 1**。可能来源只有
`take_exception`、IRQ 投递（`xlt/src/p2.cpp:1963-1985`）、`eret`、以及 PSCI 复位
（`xlt/src/p2.cpp:3452`，`pstate = 0x3c5`）。要区分"`eret` 没恢复 EL0"与
"`from_el0` 判错"，必须有失败瞬间的 `pstate/spsr/elr` 与 EL 环。

现有 `EXC-DUMP` 的 gate 是 `current_el() == 0 && exc_dump_count < 40`
（`xlt/src/p2.cpp:1737`），**恰好把 EL1 现场全部滤掉**：acc5 的 `qemu.err` 只有 40 条
`el=0` 记录，panic 那次 `ec=0x21` 完全没留下。

## 4. 与 guest 数据完整性的关联

acc5 在 panic 前一行是：

```
unable to create a validated cs_blob object: 85
dyld cache '(null)' not loaded
```

- `85` = `EBADEXEC`；打印点在 `bsd/kern/ubc_subr.c:4610`；
- 放松给 `cs_blob_init_validated`（`bsd/kern/ubc_subr.c:3923`）的
  `cs_validate_codedirectory`（同文件 355-403）只做**纯结构校验**：magic、pageSize、
  hashType/hashSize、`hashOffset/nSpecialSlots/nCodeSlots` 越界。也就是说，**读进来的
  代码签名 blob 字节本身不合法**，而不是权限问题；
- TCG 同配方 0 条此类报文。因此 guest 读到的**文件数据**在 xlt 下就已经不同。

这与表现 B（页内容为零）同族：root 是 RAM 常驻镜像（`acc5/serial.log:38`：
`resident image at pa fc000000 size 93a04000: it is the root (md0)`），md0 的读是纯内存拷贝，
所以"读出错数据"要么是镜像本身在 RAM 里就有零洞，要么是写入路径丢了数据。

已知：12 GiB 模板 `/data3/xlt-work/t339/ram12g.img` **不是全零模板**（2354 个 1 MiB
非零块，首个 0xbc000000），常驻镜像区 `0xfc000000..0x193a04000` 只有 **56.6%**
被模板覆盖（模板非零区间止于 0x14fa00000）。这一点尚未与 TCG 的镜像做同口径对比，
**不能据此断言是资产问题**，但必须先排除。

## 5. 本轮提交内容

`xlt/src/p2.cpp` 增加默认关闭的诊断（全部 `getenv` 门控，不改变默认行为）：

- `XLT_EXC_DUMP`：同步异常现场（EL/EC/ISS/PC/ELR/SPSR/FAR/SP 及 x0-x30）；
- `XLT_EL_TRACE`：EL 记账环（`eret` / `eret-to-el1` / `eret-illegal` / `msr-elr` /
  `msr-spsr` / `msr-spsel` / `irq` / `exc`），并在 `current_el() != 0 && trap_pc <
  0x8000000000` 时打印 `EL1-USER-PC` + 环形断面 —— 这正是 acc5 panic 的指纹；
- `XLT_TLBCHK` / 零字邻域 dump（每 boot 前 8 次），用来区分"翻译 stale"与"内容为零"。

## 6. 下一步（按优先级）

1. **先修掉表现 B 才能稳定看 A**（3/4 当前被 B 挡住）。首选实验：把 `md0` 常驻镜像区
   与源镜像做同口径零洞对比（xlt 镜像 vs TCG 镜像，相同 PA 区间）；若 xlt 侧多出零洞，
   直接定位到 loader/virtio DMA 写路径，而不是 MMU。
2. 表现 A 的现场采集：把 `EXC-DUMP` 的 gate 改成"EL1 同步异常也记（独立计数、
   前 80 条）"，用 `XLT_EL_TRACE=1 XLT_EXC_DUMP=1` 复跑直到进 Ignition；拿到
   `EL1-USER-PC` 与环断面即可判定是 `eret` 恢复错还是 `from_el0` 判错。
3. 若确认是 `eret`：核对 `kPstateMask` 是否漏掉某个位、以及 `illegal` 分支
   （`xlt/src/p2.cpp:2243-2252`）保留当前 EL 的语义是否与 A76 一致。

## 7. 验证记录

- `make -C xlt test`：见提交说明（40 个测试二进制）。
- 12 GiB 复跑：本轮 4 次（tr1-tr4），无 `qemu-system-aarch64:` fatal/assert；
  引擎侧无 trap。
- boot assets（实际使用，`/data3/xlt-logs/t420/assets-dirty`）：
  `efi64.fd` sha256 前缀 `d37119b2`、`vars.fd` 前缀 `4e51be77`、
  `payload.bin` 25,601,640 B（前缀 `74a987b8`）——**与仓库 BOOT-BASELINE 的
  19,969,368 B payload 不一致，需在下一轮统一**。

## 8. 剩余风险

- 表现 A 的根因尚未落到具体代码行，本报告给出的是"唯一可能的写入点集合"，不是结论。
- `payload.bin` 与 BOOT-BASELINE 不一致，所有 12 GiB 数字都带这个前提。
- 表现 B 的"零页"来源未定：可能是 RAM 镜像本身有零洞（资产），也可能是引擎/loader
  写路径丢数据（引擎）。二者必须用同口径镜像对比来分离。

## 9. 补记：写落地探针与 12 GiB 复跑环境问题（2026-12-12 09:50–10:03）

新增 `XLT_WSTORE=1`（`290fad2`，默认关闭）：在 `write_phys` 记录最近 256 次 guest 写以及
每个 16 KiB 页的最后一次写（直接映射槽位），在 undefined-instruction 处理点按故障页 PA
dump。口径说明：设备 DMA 直接写 host RAM、不经过 `write_phys`，所以

- 该页**无记录** ⇒ 页内容不是 CPU 写进去的（DMA，或根本没写）；
- 记录 `val=0` ⇒ guest 写的就是零；
- 记录 `val!=0` 但 RAM 内容为零 ⇒ 我们的 store 路径错。

三轮复跑（canonical 三件：`/data3/xlt-logs/t420/assets-dirty`，efi64 d37119b2 /
payload 74a987b8 / vars-base 4e51be77）没有一次到达 userland：

| run | 配置 | 结果 |
| --- | --- | --- |
| tr6 | fixtures 资产 + `XLT_EL_TRACE/XLT_EXC_DUMP/XLT_TLBCHK` | `jumping to f745d4a8` 后立即 `nested exception ec=21 iss=5 pc=vbar=0xfffffff007459000 far=同pc`，8 次嵌套后引擎 halt；TTBR1 `0xf71b3000` L1 index 3 desc=0 |
| tr7 | canonical 资产 + 同上 | **逐字相同**的失败现场（同 pc/elr/ttbr），说明与资产无关 |
| tr8 | canonical 资产 + 仅 `XLT_WSTORE` | 更早：EDK2 自己打印 `Synchronous Exception at 0x000000033F845F80` |

tr6/tr7 的失败现场是 **loader/早期内核在 `elr=0x33fa909f0` 处被 IRQ 27 打断**，
投递到 `VBAR+0x280`，而当时 TTBR1 的 L1 表没有映射该向量；tr8 连固件都没过。
同期宿主 load average 10.66（多组 12G 实验并发），宿主变慢会直接改变计时器 IRQ 的
到达相位。结论：**当前 12 GiB 复跑在该负载下不可用作对照**，必须等机器安静后单实例重跑，
否则会把时序抖动当成引擎缺陷。

下一步（机器安静后）：
1. 单实例、`XLT_WSTORE=1` 跑到 udf，读 `WTRACE` 回答"写没写、写的是不是零"。
2. 再开 `XLT_EL_TRACE=1` 抓 `EL1-USER-PC`（ELF/EL 记账链判定）。
3. 若 tr6/tr7 的 `vbar 未映射 + IRQ 提前投递` 在安静机器上可复现，那是**独立于
   Ignition 的早期 IRQ 投递时序缺陷**，应单独立项（很可能也是"概率性"的来源之一）。

## 10. 2026-12-12 10:20–10:45：早死现场全部作废（跑错二进制），表现 B 重新定性

### 10.1 根因：`dyld-window.sh` 默认跑的不是我们编的二进制

- `xlt/qemu/p2/dyld-window.sh` 默认 `XLT_XLT_QEMU=/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64`；
  `build-xlt.sh` 的输出在 `$QEMU_WORK_DIR/qemu-8.2.2-xlt-build/`。两者 **md5 不同、大小不同**
  （d25d2508… / 10:06 vs a834c260… / 10:37）。10:06 那份是共享树 HEAD `752f466` + 未提交
  decode/p2 改动的混编，**不是 9d2a136**。
- 后果：tr9–tr13、trA（以及更早的 tr6/tr7）全部跑的是这个外来二进制，因此
  「`jumping to f745d4a8` 后确定性 vbar 嵌套早死」**全部作废**，与资产/模板/负载/探针均无关；
  `trA` 里 `TIMER-WR=0` 也不是"没有 timer 写"，而是探针根本不在那份二进制里。
- 修复：脚本默认值改为「`--qemu` > `XLT_XLT_QEMU` > `$QEMU_WORK_DIR/qemu-8.2.2-{xlt-,}build/…`」，
  都没有时 `die` 并提示，不再静默使用共享路径。**全队必须显式传 `--qemu` 或设 `QEMU_WORK_DIR`。**

### 10.2 正确二进制下的复跑（trB/trC，单实例，assets-dirty，t339 模板）

| run | 开关 | 结果 |
| --- | --- | --- |
| trB | `XLT_TIMER_LOG=1` | 跑到 launchd，`panic: initproc failed to start -- exit reason namespace 2 subcode 0x4`；`TIMER-WR=64`（封顶）、`TIMER-EDGE=2964` |
| trC | `XLT_EL_TRACE=1 XLT_WSTORE=1 XLT_EXC_DUMP=1` | 同上 panic；抓到 `UDEF` 与 `WTRACE` |

### 10.3 表现 B 重新定性：`udf#0` 是 XNU 自己的 `Debugger()` trap

trC 的 udef 现场：

```
xlt: UDEF pc=fffffff0072cf140 word=e7ffdeff el=1 pstate=00000000004003c4
           elr=fffffff0074381a0 spsr=0000000060400204
xlt: TLBCHK pc=fffffff0072cf140 tlb_ok=1 tlb_pa=00000000f72cf140 fresh_ok=1 fresh_pa=... fsc_f=0
xlt:   fresh word=e7ffdeff
xlt:   udef[-1..+4] 均为合法内核指令（f9000113 / e7ffdeff / 94060614 / 8b1b0008 …）
xlt: WTRACE udef page=00000000f72cc000 slot_base=00000001912cc000 slot_cnt=9 \
           slot_val=fffffffb811f3000 slot_pc=fffffff007899114
```

符号化（llvm-nm，基址 0xfffffff007004000）：

- `pc 0xfffffff0072cf140` = **`_DebuggerWithContext+0x0`** ⇒ `e7ffdeff` 就是该函数开头的 `udf #0`
  （XNU "进调试器/panic" 的主动 trap），**不是引擎取到零字/陈旧翻译**；
- `elr 0xfffffff0074381a0` = `_pmap_reference+0x0`；
- `slot_pc 0xfffffff007899114` = `_mbuf_cslab_alloc+0x0`（该页历史上被当作数据写过 9 次，
  `slot_val` 非零 ⇒ 不是零填充）。

**结论**：历史 t413 的「page-in 后同一 PC 执行 0 字 → udf#0」应重新解读为
**内核已经进入 panic 路径并执行 `Debugger()`**，`udf#0` 是结果而不是原因。
真正要解释的是 panic 之前的 `initproc failed to start … subcode 0x4`（launchd 侧 SIGILL）。

### 10.4 PPI 的 GICR_ISPENDR0 置位：只加观测，不改行为

- 架构规定 `GICR_ISPENDR0[31:16]`（PPI）只读，pending 应由中断线（EL1 timer 驱动 27/30）决定；
  直接把 guest 写整体 `gicr_ispendr0 |= v` 会允许"幻影 PPI27"永久挂起。
- 但先做了只读化（只接受低 16 位 SGI）后 `make -C xlt test` 失败：
  `tests/irq_bank_test.cpp:181/183/196` —— **测试夹具本身就是通过 GICR_ISPENDR0 注入 PPI 的**，
  说明现有夹具依赖该写路径。故**回退行为改动**，只在 `XLT_TIMER_LOG=1` 下把 PPI 位写
  打印为 `TIMER-WR … gir_ispendr0_ppi`（默认不打印），留待后续用真实日志判定是否需要只读化。

### 10.5 新增探针（默认关闭）

- `XLT_TIMER_LOG=1`：27/30 线的 0→1 上升沿打印 `ctl/cval/now/diff/pc/elr`；
  并对 guest 的 `CNTV_CTL/TVAL/CVAL` 写打印前 64 条（`TIMER-WR`）。
- `XLT_NO_VTIMER=1`：`gic_irq_pending()` 里屏蔽 intid 27（只影响 IRQ 判定，不动 CNTV 模型）。
- 单位自洽性：`CNTFRQ_EL0=62500000` 与 `CNTVCT=monotonic_ns/16` 同源（62.5 MHz），
  trB 的 `TIMER-WR diff` 与 kernel `[8.6]` 量级一致。

### 10.6 剩余风险

1. `initproc failed to start -- namespace 2 subcode 0x4` 的根因未定（launchd SIGILL？），
   需要在 udf 之外的第一个用户态异常处抓 EXC-DUMP。
2. 表现 A（Ignition 后 `Synchronous exception … SP1 … pc=0x100fe3658`）在正确二进制上尚未复跑成功，
   `EL1-USER-PC` 探针仍未触发过。
3. `WTRACE` 的 `slot_cnt/slot_val` 只能说明"该 PA 历史上被写过"，需要带时间戳才能与 udf 时刻对齐。

## 11. 2026-12-12 10:55–11:05：EL0 异常探针与 launchd 的 SIGILL

新增 `XLT_EL0_EXC=1`（默认关）：每次向 **EL0** 投递同步异常时打印
`ec/iss/pc/spsr/xlate_ok/pa/fsc/got/word`（用 guest 页表把故障 PC 翻译成 PA 再读 4 字节），封顶 32 条。

trD（正确二进制 + assets-dirty + t339 + 仅 `XLT_EL0_EXC=1`，单实例）：

```
xlt: EL0-EXC n=1 ec=0x20 iss=0x7 pc=0000000100a8bc00 spsr=0 xlate_ok=0 pa=0 fsc=7 got=0 word=00000000
xlt: EL0-EXC n=3 ec=0x24 iss=0x7 pc=0000000100a7bc04 xlate_ok=1 pa=000000019188fc04 fsc=0 got=4 word=fd465920
xlt: EL0-EXC n=6 ec=0x24 iss=0x7 pc=0000000100a7a19c spsr=0000000080000000 xlate_ok=1 pa=000000019188e19c fsc=0 got=4 word=38401425
（共 15 条，之后 stall）
```

判读：

- EC 全部是 `0x20`（instruction abort from lower EL）或 `0x24`（data abort from lower EL），
  `iss=0x7` = **translation fault, level 3**，且引擎自己的 `translate()` 也返回 `fsc=7`。
  即这些是 launchd 正常的**按需 page-in 缺页**，guest 自己处理，不是 SIGILL。
- 命中 `xlate_ok=1` 的那两条读到的 word 是**合法 AArch64 指令**
  （`fd465920` = `ldr d0,[x9,#…]`，`38401425` = `strb w5,[x1,#…]` 类），页内容正确。
- 本次运行**没有出现 EC=0x00（未定义指令）的 EL0 异常**，也没有 Ignition；
  跑到 launchd exec 后 stall（`INCONCLUSIVE: launchd exec seen, no srmap and no crash line`）。
  ⇒ "launchd SIGILL" 不是每次必现，trD 这一轮是 stall 而非 SIGILL。

**WTRACE 的 `slot_base` 与 fault PA 的关系（回答 lead 的疑问）**：
`page=0xf72cc000` 是 guest PA；`slot_base=0x1912cc000` 是该 16 KiB 页在 **host 侧的映射地址**
（`slot_base - page = 0x9a000000`，即 RAM 槽的 host 基址 + PA 偏移，两者指向同一页）。
所以不存在"地址对不上"的问题，但 `slot_cnt=9` 只说明该 PA 在 ring 覆盖期内被写过 9 次，**没有时间戳，
不能断言写在 udf 之前**，故 §10 结论里不引用它作为"内核代码页被改"的证据。
但 `slot_cnt=9` 只说明该 PA 在 ring 覆盖期内被写过 9 次，**没有时间戳，不能断言写在 udf 之前**，
故 §10 结论里不引用它作为"内核代码页被改"的证据。


## 12. 2026-12-12 15:30–16:30：根因定位与修复（表现 A 收敛）

### 12.1 现场

`ge-1`（`XLT_VTIME=1 XLT_EXC_TRACE=1`，`/data3/xlt-logs/t420/ge-1/qemu.err:2782-2787`）：

```
xlt: EXC n=435 ec=24 iss=00047 from_el=0 elr=00000001014fb654 spsr=60000000 in_exc=0 site=slow sp=000000016ec1f9f0 vbar=fffffff007459000 ctx=jit
xlt: EXC-TARGET n=435 regs_pc=fffffff007459400 offset=400 el_after=1 pstate=004003c5
xlt: STEP-DELIV pc_before=00000001014fb648 regs_pc=00000001014fb658 target=fffffff007459400
xlt: EXC n=436 ec=25 iss=00047 from_el=1 elr=00000001014fb654 spsr=604003c5 in_exc=1
xlt: EXC n=437 ec=21 iss=0000f from_el=1 elr=00000001014fb658 spsr=604003c5 in_exc=1
xlt: EXC n=438 ec=00 iss=00000 from_el=1 elr=fffffff0072cf140 spsr=604003c5 in_exc=1
```

`take_exception` 已把 `regs->pc` 正确设成向量（EXC-TARGET），但 `step_block` 返回派发器时
`regs->pc` 变成了 `0x1014fb658 = 故障 PC + 4`，而 EL 仍是 EL1h。于是同一条用户指令在 EL1h 下重跑：
EC=0x25（权限错）→ 取指 PXN → EC=0x21 → XNU `sleh_synchronous_sp1` → panic。

### 12.2 机制链（行号）

1. `xlt/src/libxlt.cpp:1262` tier0 分支调 `step_block(step_cap, &stepped, error)`；
2. `xlt/src/p2.cpp:3487` `step_block()` → `p2.cpp:3460` `step_one()` → `execute()`；
3. 故障指令是 `str qN,[xM]`：`execute()` 的 **`Opcode::kVecSt` 解释器分支 `p2.cpp:5714-5726`** 调 `write_data()`；
4. `p2.cpp:2301 write_data()` 翻译/phys 检查失败 → `p2.cpp:2310 deliver_fault()` → `p2.cpp:2143` → `p2.cpp:1958 take_exception()`：
   `p2.cpp:2113 regs->pc = (vbar&~0x7ff)+offset`（EL0 → +0x400），`p2.cpp:2104` 置 EL1h/PAN；返回 false；
5. **`kVecSt` 的 store 分支忽略返回值**，`*pc_written` 保持 false；
6. `p2.cpp:3473 step_one()`：`if (!pc_written && regs->halted == 0) regs->pc = cur_pc + 4;` → 覆盖向量 PC；
7. 派发器 `pc = regs->pc` → `libxlt.cpp:1472` 分支以 EL1h 执行用户 PC → 上表 n=436/437。

同类未检查点：`kStzero`（`p2.cpp:5750`）、exclusive store pair 第二次写（`p2.cpp:5850`）、
以及 `Impl::run()` 解释器循环里的同名 pc 推进（`p2.cpp:3113`）。

### 12.3 修复

- `step_one()`（`p2.cpp:3460`）/`Impl::run()`（`p2.cpp:3100`）：执行前记录 `exc_before = has_exception`，
  仅当 `has_exception == exc_before`（本次指令没有投递异常）才 `regs->pc = cur_pc + 4`。
- `kVecSt` store 分支、`kStzero`、exclusive store pair 第二次写：检查 `write_data()` 返回值，
  失败即 `*pc_written = true; return true;`（pc 已由 `take_exception` 写好）。
- 新增 `xlt/tests/p2_pcfault_test.cpp`：`str q0,[x1]` / `str x0,[x1]` / `dc zva,x1` 到未映射地址，
  断言 `regs->pc == VBAR_EL1 + 0x200`、`!= 故障 PC+4`、`guest_el()==1`。
  **负控**：把两处修复临时回退后该测试失败（`FAIL m.regs.pc != store_pc + 4` / `== kVector + 0x200`），
  修复后 `make -C xlt test` **41/41 pass**。

### 12.4 H1（block 内投递后 resume 到向量）结论

上一轮的 `exc_delivered/consume_exc_delivered` 钩子实测 **0 命中**：panic 路径根本不在
JIT block 内直接投递，而是上面第 6 步的 tier0 pc 覆盖。该钩子已**移除**（未进入提交），
`P2Engine::set_exec_ctx()` 保留（`XLT_EXC_TRACE` 的 `ctx=jit|run` 需要）。

### 12.5 验证（修复后，`XLT_VTIME=1 XLT_EXC_TRACE=1 XLT_ERET_LOG=1`，单实例，300 s）

| run | serial | Ignition | SP1 panic | 结果 |
| --- | --- | --- | --- | --- |
| gf-1 | 40,978 B | 2 | 0 | `initproc failed to start ns2 subcode 0x4`（udf 族） |
| gf-2 | 35,818 B | 0 | 0 | `unexpected SIGKILL of init ns9 code 0x1`（早崩） |
| gf-3 | 35,828 B | 0 | 0 | 同上 |
| gf2-1 | 35,841 B | 0 | 0 | `SIGKILL of init ns9 code 0x1` |
| gf2-2 | 35,846 B | 0 | 0 | `SIGKILL of init ns9 code 0x1`（非 UEFI Shell 兜底，serial 35.8 KB） |
| gf2-3 | 42,014 B | 2 | 0 | `minisandbox request 2 allowed` → `check_np ... vm_shared_region_start_address() failed` → `initproc failed to start ns6 subcode 0x1: Library not loaded: /usr/lib/libSystem.dylib` |
| pf-1 | 35,818 B | 0 | 0 | `SIGKILL of init ns9 code 0x1` |
| pf-2 | 36,674 B | 0 | 0 | `initproc failed to start ns2 subcode 0x4` |
| pf-3 | 36,658 B | 0 | 0 | `initproc failed to start ns2 subcode 0x4` |

修复前同一探针配置下 SP1 panic 出现率约 1/2–1/3（gc/gd/ge/fy 各跑）；修复后 **9/9 无 SP1 panic**
（gf/gf2/pf 共 9 次，最终二进制 md5 `8359503e54c9b3d8eaa38f84079fe38e`），其中 3 次越过 Ignition / minisandbox。剩余失败族已前移到「init 被 SIGKILL / libSystem 未加载」，
即 §2 的页内容族，与 A 不同源。

### 12.6 剩余风险

1. 表现 B 仍在（本修复不覆盖）：`initproc failed to start ns2 subcode 0x4` / `ns6 libSystem not loaded`
   / `ns9 SIGKILL` 三种症状都发生在 `load_init_program` 之后，指向 launchd 及共享缓存的页内容。
2. `XLT_VTIME` 只影响测试复现节奏，不是修复的一部分；关掉 vtime 时 12G 在 Ignition 前约 22 s 就会
   进入早崩族，采样窗口更窄。
3. `p2_pcfault_test` 覆盖 `kVecSt`/`kStr`/`kStzero` 三条路径；`Impl::run()` 的守卫靠代码审查 +
   同一 `step_one` 逻辑，未单独走解释器循环用例。
4. 事件/异常探针（`XLT_EXC_TRACE` 的 `ctx=`、`XLT_ERET_LOG`、`XLT_VTIME`）保留在仓库里，
   默认关闭，不影响正常启动路径。
