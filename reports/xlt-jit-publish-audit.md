# xlt JIT 代码发布 / 跨线程可见性审计（12G Ignition panic 与早崩随机性）

日期：2026-12-12。触发：12G 在 `-smp 1` 下三种结局（表现 A SP1 panic / `unexpected SIGKILL of init` /
`initproc failed to start … subcode 0x4`）run-to-run 随机，且二分已排除提交级回归
（`reports/xlt-12g-binary-bisect.md`，commit `9d2810e`）。本文回答 lead 指派的三问：
① T1/T2 编译线程 → vCPU 的代码发布顺序；② TLB/页摘要失效顺序；③ 若主因是 timer/IRQ 给证据。

## 结论先行

1. **代码发布路径不是随机性来源。** xlt 里根本没有编译线程（`xlt/src/` 无任何
   `std::thread`/`pthread_create`），hot/cold 两个 `SimpleCompiler` 只被 guest 线程同步调用；
   可执行内存全部由 LLVM ORC 的 SectionMemoryManager 分配（W^X + 每模块 I-cache 同步由 LLVM
   负责），xlt 自己从不 mmap 可执行页，也没有需要手写 `__builtin___clear_cache` 的裸代码缓冲。
   "块入口指针在指令写完前被替换" 在这个设计里不成立：入口地址由 LLJIT `lookup()` 在 materialize
   完成之后才返回，且只有 guest 线程会 lookup。
2. **真实的高风险点是设备 IRQ 的跨线程注入**（与 lead 的猜想方向一致，但不是编译发布，而是
   GIC 线状态的数据竞争）：设备模型在 `QEMU` 主线程（持 BQL）调
   `xlt_engine_set_irq` → `P2Engine::set_irq` → `Impl::set_irq` → `gic_set_line`，
   而 guest 线程在 **不持 BQL** 的情况下执行引擎并在 `gic_ack`/`gic_clear_pending`/`timer_update`
   里改同一批状态。原实现用普通 `|=` / `&=` 读写 `gic_line_pending_words`，是读-改-写竞态：
   设备上升沿与 guest 的 ack 并发时会**丢中断**或**复活刚清掉的 pending 位**。
   丢失的 virtio-blk 完成 ⇒ launchd 的读永远不返回 ⇒ 内核超时路径（`initproc failed to start`、
   `unexpected SIGKILL of init` 两种结局）；复活的 pending 位 ⇒ 一次没有设备状态支撑的中断，
   落在任意 guest PC 上（表现为随机异常/怪现象）。
3. **timer/IRQ 是"随机性"的第二来源，且证据充分**：guest 的 `CNTVCT` 来自
   `qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)/16`（`0002-hw-arm-add-xlt-machine.patch:329`，
   经 `.cntvct = xltm_cntvct` 注册），即**宿主时间**；JIT 编译停顿（秒级）会让 guest 时间瞬跳，
   内核的 deadline/超时类逻辑因此在编译暂停的任意位置到期。p2.cpp:658-663 的注释
   （"across a JIT compile pause"）本身就承认过这一点。这解释了 `-smp 1` 下仍随机，以及
   TCG 能到 hakios 而 xlt 卡在 Ignition 之外的表现；但它**不能**单独解释 SIGILL（见 §4）。

## 1. 代码发布审计（结论：干净）

- `xlt/src/jit.cpp:180-181` 建 `hot_compiler` / `cold_compiler`（两个 `SimpleCompiler`，各自
  ThreadSafeModule）；`jit.cpp:552` 按 `cold_machine` 选择，`jit.cpp:679` 同步编译并立即
  materialize。全仓 `xlt/src/` 没有 `std::thread`/`pthread_create`，所以没有任何"编译线程"。
- `xlt/src/code_cache.cpp:446/555` 的 `mmap` 全是 `PROT_READ` 的**磁盘码缓存**文件映射，
  不产生可执行内存；磁盘缓存命中走 `jit.cpp:488-515` 的 `disk_cache.lookup` + `p2_register_compiled_page`，
  也发生在 guest 线程。
- 可执行页的 W^X 与指令缓存同步由 LLVM 的 `SectionMemoryManager`/`RuntimeDyld` 负责
  （它在 finalize 时对代码段做 `sys::Memory::InvalidateInstructionCache`，即 DC CVAU/IC IVAU）。
  **因此不存在需要 xlt 补 `__builtin___clear_cache` 的路径**——除非将来有人自己 mmap 代码页。
- 对照 TCG：TCG 是 `tb_flush` + `tcg_ctx` 全局同步；xlt 的对应物是 `code_epoch`（p2.cpp:509）
  与 `g_ic` 的 per-page bloom（p2.cpp:514-519）。二者都在 guest 线程内读写，无跨线程发布问题。

**唯一相关的共享可执行状态**：`g_ic`（`P2IcState`）是进程级全局，注释（p2.cpp:101）称调度器只跑
一个宿主线程，所以无锁。当前 `-smp 1` 下该假设成立（只有一条 guest 线程执行引擎），但
`LibXlt::set_irq_all`（libxlt.cpp:1736-1746）会**从主线程**遍历 `impl_->vcpus` 并调
`vc->p2->set_irq`；它不碰 bloom/epoch，所以不构成发布问题，但下一条的竞态确实经由这条路径。

## 2. 跨线程 IRQ 注入审计（结论：真竞态，已修）

调用链：

```
主线程（持 BQL，设备回调）
  xltm_pl011_irq_handler  (patch 0002:346)  xltm_virtio_irq_handler (patch 0002:356)
  → xlt_engine_set_irq (libxlt_c.cpp:221) → LibXlt::set_irq_all (libxlt.cpp:1736)
  → P2Engine::set_irq (p2.cpp:3502) → Impl::set_irq (p2.cpp:1045) → gic_set_line (p2.cpp:351)

guest 线程（patch 0001:113 "Run outside the BQL"）
  → gic_ack (p2.cpp:747) / gic_clear_pending (p2.cpp:408) / timer_update (p2.cpp:642)
  → gic_set_line
```

原实现（修复前 p2.cpp:341-356）对 `gic_line[]`、`gic_line_armed[]`、`gic_line_pending_words[]`
用普通读写。跨线程并发时：

| 竞争 | 后果 |
|---|---|
| 主线程 `pending_words[w] |= bit` 与 guest `pending_words[w] &= ~bit` | 丢更新：丢失真实上升沿（中断丢失）或复活已清位（虚假 pending） |
| 主线程写 `gic_line[33/48+n]` 与 guest 读它判断 level | 无同步，可能看到 pending 位但看不到 line（虚假中断）或反之 |
| `gic_line_armed[id]` 置 1 与 guest 清 0 | 边沿记录错乱，level 中断永久丢失 |

修复（本提交）：所有访问改 `__atomic_load_n` / `__atomic_store_n` / `__atomic_fetch_or` /
`__atomic_fetch_and`（`__ATOMIC_SEQ_CST`），pending 字的 set/clear 变成原子的读-改-写，
不再有丢更新；`gic_set_line` 里先 store line 再 fetch_or/fetch_and pending，guest 侧用
SEQ_CST 读，保证"看到 pending ⇒ 看到 line"。改动集中在 p2.cpp（+28/−15），不触碰热循环语义。

单测：`make -C xlt test` → **pass (40 test binary(ies))**。

## 3. timer/IRQ 作为随机性来源的证据

- guest 计数器 = `qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)/16`（patch 0002:329, 640）。QEMU 的
  virtual clock 在运行态跟随宿主实时时间前进；JIT 编译一个 12G 启动链上的大块可花数百毫秒到数秒，
  期间 guest 时间照走。于是：guest 编程的 deadline 可能在"下一次读 CNTVCT"时已经过期，
  且过期点落在编译暂停之后的第一条指令附近——**编译点是随机的，中断落点就是随机的**。
- 实测（trB，`XLT_TIMER_LOG=1`）：`TIMER-WR=64`（封顶），首条 `cntv_cval=0xe3a7b`（932475 ticks ≈ 14.9 ms）
  而当时 `now=307865`（≈4.9 ms）——guest 以宿主时间编程 10 ms 后的 tick；`TIMER-EDGE=2964` 次
  27/30 号线的 0→1 边沿，说明虚拟定时器在整条启动链上持续抖动。
- 二分实验里三种结局在两份二进制上交叉出现（5 次 × 2 端点），失败信息分别是
  SIGILL（launchd 用户态异常）与 `initproc failed to start`/`unexpected SIGKILL of init`
  （内核侧的启动超时/主动 kill）。后两者与"时间跳变导致 deadline 提前到期"高度自洽。
- 这解释了 **TCG 同配方能到 hakios 而 xlt 卡在 Ignition**：TCG 的虚拟时间按指令数 icount 推进，
  xlt 按宿主时间推进，两者对内核的 deadline 语义完全不同。

## 4. 仍然无法解释的部分（剩余风险）

SIGILL 需要一次真实的 EL0 异常（`namespace 2 subcode 0x4` = 内核向 init 发 SIGILL）。
GIC 竞态与时间跳变可以解释"丢中断/超时/kill"，但**不能直接解释 launchd 为何取到非法指令**。
现有证据（`XLT_EL0_EXC=1`，trD）：15 条 EL0 异常全部是 `EC=0x20/0x24 + ISS=0x7`（level-3
translation fault）且引擎 `translate()` 同样判 fsc=7，没有出现 instruction-abort-with-permission
的错误合成——即异常合成路径（假设 A）在已抓到的样本里是**对的**。

因此建议下一步（需要 12G 窗口）：用 acc5 那组 assets 连跑 3 次直到出现 SIGILL 形态，
开 `XLT_EL0_EXC=1 XLT_TIMER_LOG=1` 抓"发 SIGILL 之前最后一次 EL0 异常"的
`ec/iss/pc/word/xlate_ok`，并与 `XLT_WSTORE` 的写记录做时间对齐（当前 trace 无时间戳，无法排序）。
若那条 EL0 异常本身合法（如 breakpoint/非法指令确实是 launchd 自己触发的 abort），
则应转向"用户态 dyld/launchd 在时间跳变下走了错误分支"这一解释。

## 5. 附：审计过的次要项

- `p2_set_irq`（p2.cpp:3989）用全局 `g_engine` 判空，`g_engine` 由 guest 线程在启动/收尾时写；
  主线程在引擎销毁后再收到设备 IRQ 会走 `p2_set_irq` 的 `g_engine == nullptr` 分支（安全返回 false），
  但该判空本身是非原子的——仅在 shutdown 竞态窗口内有害，未修（低风险）。
- `compiled_page_bloom`/`unordered_set` 仅 guest 线程访问（`ic_ivau`/`ic_iallu`/`register_compiled_page`），
  当前 `-smp 1` 安全；`-smp >1` 的协作 SMP（patch 0004）才需要加锁。
- `code_epoch` 是进程级 `uint64_t`，多 vCPU 时是数据竞争；同样只在 `-smp >1` 有意义。

## 6. 改动清单

| 文件 | 改动 |
|---|---|
| `xlt/src/p2.cpp` | GIC line/armed/pending 全部改原子 builtin；pending 字 set/clear 改 fetch_or/fetch_and |
| `reports/xlt-jit-publish-audit.md` | 本报告 |

验证：`make -C xlt test` 40/40 通过（无 12G 窗口，未跑大 VM）。
