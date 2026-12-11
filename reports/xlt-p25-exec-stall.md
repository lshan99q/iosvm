# xlt P2.5 — guest hang in `load_init_program` → `exec` path (t267)

Status: **未定位到根因；已给出可靠卡点证据链 + 可判定的下一步实验**（task t267, attempt 3992f3a8…）
Date: 2026-12-08
Baseline: `2ea6fa6`（t265 之后；工作区诊断改动未提交）
Artifacts: `/data3/xlt-logs/t267/`（`serial.log`/`serial2.log`/`stderr*.log`、`tcg2.serial.log`、`tcg3.serial.log`、`tcgint.log`）
Binaries: xlt `10:24` 15,123,416 B；QEMU `/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64`（10:26 重建，含 `XLT_WALK_DIAG`）

## 1. 现象（与 t264 一致，已复核）

引擎（`-M xlt -accel xlt`，7G，fresh vars）串口停在：

```
No POST boot-arg set.
load_init_program: attempting to load /usr/appleinternal/sbin/launchd.development
GenericARMPE: the slower cores started too: 1 processors running
memory: free 1763, files 0, programs 0, wired 2460 ...   (每 ~10 s 一条，持续到 300–420 s)
```

- **没有** `hakios: exec pid=1 path=...`（TCG 在 13.5 s 打出两条）。
- 内核未 panic：`memory:` 行说明 memorystatus 线程仍在跑 → **挂起（livelock）**，不是崩溃。
- `hakios: exec` 的打印点在 `exec_activate_image` 内（`VA 0xfffffff00782ff54`，fmt 字符串 `0x710f5e4`：`hakios: exec pid=%d path=%s`，位于 payload 文件偏移 `0x10b604`）。

## 2. 关键证据：内核态 user-copy 故障风暴（地址 0x3000/0x4000）

`XLT_WALK_DIAG=1`（`xlt/src/p2.cpp`，未提交）在故障投递时 walk 当前 TTBR0/TTBR1：

```
P2WALK va=4000 va_bits=38 first=1 ttbr0=100019055b800 ttbr1=18fa19000 tcr=22a51a251a tlbi_count=34646
P2WALK l1 idx=0 table=19055b000 desc=fffffff0b075a800
P2WALK translate ok=0 pa=0 fsc=5 read_ok=0 write_ok=0 attrs=0 sh=0
P2WALK va=3000 ... ttbr0=100019055b800 ... desc=fffffff0b075a800 translate ok=0 fsc=5
```

- `0x4000` 与对照页 `0x3000` 在引擎的页表视图里都是 **L1[0] invalid（desc bit0=0）**；而同一次运行里 `0x57000` 的 walk 链完整（L1→L2→L3 有效，PTE `0xfffffff8f9b3c703`）。
- 故障页翻页连贯：`L1[0]` 不是 table descriptor，直接 fault `fsc=5` → 不是“走到 L2/L3 才 missing”，而是 **整个 pmap 在该 VA 区间无映射**。
- 故障来源是 `__bcopyout+0x1c`（`VA 0xfffffff007464eb0`，store 到 `x1=0x4000`，`ESR=0x96000045`：EC=0x25 DABT same EL、WnR=1、DFSC=5）。调用者：`x0=0x710f6a5`（`hakios: exec ...` 的 fmt），`x2=0x1c`（28 字节）——即 **把 launchd 路径串 copyout 到用户地址 0x4000**。
- 故障率：`sync_faults` 在 t=300 s 为 36,616，t=420 s 为 57,959（≈120–140/s），**持续整个运行**；`ptw` 3.8M→5.2M；`p2_steps` 264k→406k。
- 纯 P2（`XLT_JIT_MMU=0`，t265m）复现同样循环与故障 → 不是 JIT 链路特有。

## 3. 交叉对照（TCG oracle）

同一 payload + 同一 vars 副本，`-M virt,gic-version=3 -accel tcg,thread=multi`：

- `tcg2.serial.log`：13.5 s 内到 `hakios: exec pid=1 path=/usr/appleinternal/sbin/launchd.development`、`hakios: exec pid=1 path=/sbin/launchd`，随后 `panic ... exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161`（ENOEXEC，ESP 里没有可执行 launchd，非引擎问题）。
- 说明：**同镜像在真 TCG 上能走完 load_init_program → exec 的 early path**；引擎卡在 `exec_activate_image` 之前。
- `-d int -D tcgint.log` 60 s 采样：5,407 条 `Taking exception`，无 DABT 记录（尚未到内核 exec 阶段；TCG 慢于引擎，60 s 仍在 EDK2/内核早期——所以这条对照目前只证明“TCG 在 13.5 s 已过”，未拿到 TCG 的页表快照）。
- gdb oracle 不可用：`/usr/bin/gdb` 只编 i386，`gdb-multiarch`/`lldb` 未安装（`lldb`/`lldb-18` 均不在 PATH），`-gdb tcp:` 能起 stub 但没有能 attach 的客户端。**需要 `apt install gdb-multiarch`** 才能读取 TCG 的 `ttbr0_el1/tcr_el1`。

## 4. 机制判断（当前证据能支持的部分）

1. 不是“负项/TLB 陈旧”：`dump_walk` 每次故障都重新读页表内存，读到 `desc bit0=0`；`MSR TTBR0/TTBR1/TCR` 写入都会 `invalidate_tlb()`，且 `tlbi_count` 在涨（34,646 → 34,664 → …），TLBI 有执行。
2. 不是“PTE 已 present 而引擎仍 fault”：引擎视图里 PTE 确实不存在；`fsc=5` 与 L1[0] invalid 自洽。
3. 可疑点是**两侧对“当前 pmap 表基址/翻译制度”的理解不一致**：
   - 内核在 `exec` early path 把路径串 copyout 到 `0x4000`（用户 VA）；当前 `TTBR0=0x000100019055b800`（ASID 1，表基 `0x19055b000`），但该表 `L1[0]` 为 0 —— 用户低地址完全无映射；
   - 内核持续 fault 并处理（热点 `vm_fault_page+0x2934`、`arm64_thread_exception_return+0xd4` 循环），但引擎读到的 pmap 表始终没有 0x4000 的 PTE；
   - 这要么说明内核 pmap_enter 把 PTE 写进了**另一张表**（别的 pmap/ASID/翻译制度），要么说明我们 walk 的基址/层级与内核实际使用的不一致（TCR/T0SZ/ASID 或 TTBR0 切换未跟上）。
4. **TTBR0 交替已核实（新增，t267b）**：`XLT_TTBR_DIAG=1` 记录 11,183 次 TTBR 写入，在 `arm64_thread_exception_return`（`pc 0xfffffff007464c04`/`0x…c08`）上 TTBR0 交替写 `0x1000190563800`（用户表，表基 `0x190563000`）与 `0x18fa18000`（内核侧表），说明异常返回/进入的 TTBR0 切换**正常工作**；同期 walk 的 `L1[0]` 为 `0xfffffff0b6962800`（bit0=0，无效），即当前用户 pmap 确实没有 `0x4000` 映射——**排除“TTBR0 陈旧/负项 cache”**。
5. 另一个可能（未排除）：`0x3000/0x4000` 本就是未映射的用户地址，内核 copyout 应返回 `EFAULT`（XNU 的 `copyio_recover_table` 恢复机制），xlt 的异常投递/恢复路径让内核陷入**恢复失败→重试**的循环。`copyio_recover_table` 位于 `VA 0x719fb44`（条目覆盖 `0x72c91e0..0x72c9464`，即 copyout 包装函数），故障 PC `0x7464eb0`（`__bcopyout+0x1c`）不在表内，需确认内核处理路径是否依赖 ELR 匹配。

## 4b. 补充证据（t267c）：fault 被反复重投，ERET 回到同一条 store

`XLT_ERET_DIAG=1` / `XLT_P2_EXC=1`（`xlt/src/p2.cpp`，未提交）150 s 运行：

```
P2ERET same-pc elr=fffffff007464eb0 spsr=204 n=1    pc=fffffff00745a994
P2ERET same-pc elr=fffffff007464eb0 spsr=204 n=501  pc=fffffff00745a994
... (每 500 次一条，150 s 内约 17,000 次)
P2EXC ec=25 pc=fffffff007464eb0 el=1 spx=0 sp=fffffff9e7063c10 sp1=fffffff1f5450000 sp0=fffffff9e7063c10 pstate=204 far=4000
```

- 内核在 `arm64_thread_exception_return`（`pc 0xfffffff00745a994`）用 `SPSR=0x204`（EL1t、DAIF.D=1、M=0b0100）ERET 回 **同一条** store `0x7464eb0`，随后立刻再次 fault —— 每秒约 110 次，形成 livelock。
- 故障进入状态：`ec=0x25`（same-EL DABT）、`el=1`、`spx=0`（EL1t 用 SP_EL0，符合 XNU 用 EL1t 跑内核）、`pstate=0x204`、`far=0x4000`。
- 结论：**内核的 fault 恢复路径没有把 ELR 改到 `copyio_error`/恢复地址，也没有建立 0x4000 的映射**；每轮都在同一 PC 重试。这不是 TLB 陈旧（walk 每轮都读到 L1[0] invalid），而是“fault→处理→重试”的循环本身。
- 待判定二分：
  (a) 内核将 0x4000 视为“用户副本可恢复”地址却恢复失败（`copyio_recover_table` 匹配失败）→ 查 `fleh_synchronous`/`sleh_synchronous_sp1` 的查找键（ELR/PC 比较、表条目格式）；
  (b) 内核走 `vm_fault_page`（运行中热点 `vm_fault_page+0x2934`）真去建映射，但 pmap_enter 的 PTE 写入在引擎里没有落到当前用户表（L1[0] 始终 invalid）→ 查 PTE 写路径。

## 5. 建议的下一步（可判定的实验）

1. **TTBR/TCR 写日志**：在 `p2.cpp` 的 `sysreg_write` 对 `0xc100/0xc101/0xc102` 打印 `pc/value`（env `XLT_TTBR_DIAG`），确认 exec 前后是否发生 pmap 切换、ASID/基址是否变化；重点看 `0x4000` fault 期间是否有 `MSR TTBR0`。
2. **TLBI 参数日志**：打印 `tlbi` 的 `arg/op`，确认是否带 ASID、`tlbi vaae1`/`vae1` 的覆盖范围；与 `soft_tlb`/`tlb` 失效语义核对（JIT 与 P2 共用路径）。
3. **每级 walk 全打印**：把 `dump_walk` 扩为 L1→L3 全链（含 `table/index/desc`），并在故障后下一次进入时再 dump 一次，判断 pmap_enter 是否真的写入。
4. **TCG 对照（需装 gdb-multiarch）**：TCG 跑到 `hakios: exec` 前在 `0x7464eb0` 下断点，读 `ttbr0_el1/tcr_el1` 与 `0x4000` 的 L1 表内容，判定是“引擎值错”还是“内核本就未映射 + 恢复路径差异”。
6. **最小 fixture**：EL1 内核态对未映射用户 VA 做 `str`，观察 xlt 的异常投递/恢复是否与 QEMU 语义一致（可参考 `xlt/tests/fixtures/p2/irq` 的 P2 单元测试写法）。

## 6. 工作区状态

- 未提交诊断（`git status`）：`xlt/src/p2.cpp`（P2WALK/`dump_walk`、之前已回滚的其它诊断）；`reports/` 下若干未跟踪报告；未动 `xlt/src/lift.cpp/libxlt.cpp/jit.cpp`。
- 7G 复现脚本：`/data3/xlt-logs/t267/`（vars 副本 `tcgvars*.fd`、串口/err 日志）；命令见本报告命令记录。
