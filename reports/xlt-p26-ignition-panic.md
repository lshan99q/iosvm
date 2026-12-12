# xlt P2.6: 12 GiB Ignition 之后的 guest 内核 panic —— 定位报告

Status: 定位完成一半（机制已锁定到 EL 记账链与"零页被执行"两条独立路径），
**根因未最终收敛**；本轮提交的是默认关闭的诊断探针 + 本报告，不含行为改动。
Scope: `xlt/src/p2.cpp`（探针），`reports/xlt-p26-ignition-panic.md`。

## 0. 结论摘要

| 现象 | 结论 | 证据强度 |
| --- | --- | --- |
| 表现 A：Ignition 后 `Synchronous exception taken while SP1 selected at pc 0x100fe3658, esr 0x8600000f` | XNU 走了 **EL1/SP1 同步向量**（`fleh_synchronous_sp1` → `sleh_synchronous_sp1` → panic），且 ESR 的 EC=0x21（instruction abort from *same* EL）是**引擎 `deliver_fault` 用 `from_el0 == false` 分支合成**的。引擎在 pc 是 EL0 地址时认为自己在 EL1。机制锁定到 `take_exception`/`eret`/`deliver_fault` 的 EL/SPSel 记账链，但**尚缺失败现场**（4 次复跑全部先死于表现 B / 卡死，未再进 Ignition）。 | 机制：强；根因行号：未定 |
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
