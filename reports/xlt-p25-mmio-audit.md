# xlt p25 — guest 访存转发点审计 & F1（SMP-4 / 7G 引擎 MMIO write fatal）兜底缺口

- 审计者：code4（只读审计，**未改任何源码**，仅新增本报告），任务 t290
- 审计对象：`/home/lshan/iosvm&o`，分支 `feat/xlt-translator`，HEAD `e2dc314`（p36 持久代码缓存）；QEMU 侧 `xlt/qemu/patches/000*`
- 交叉证据：t277 协作式 SMP 栈（out-of-tree 补丁，`/data2/xlt-work/t277/0001-*.patch`）、t285 的 F1 复现日志 `/data3/xlt-logs/t285/smp4-base/`
- 相关任务：t272（2 KiB 根表对齐，已修）、t284/code5（F1 修复）、t279（F1 = 设备栈 + SMP-4 才复现）

---

## 1. 结论摘要

1. **引擎里「guest 访存 → host」共有 22 个转发点/缺口**（表 A 的 T1–T22，按第 4 节归为 A/B/C 三类）。它们的共同形态是：`translate()` 成功 → 认为结果就是合法 PA → 直接交给 `read_phys/write_phys`；而 `read_phys/write_phys` **只认 256 MiB 编译期窗口**（`xlt/src/p2.cpp:40-41`），窗口外一律扔给 QEMU 的 `address_space_rw`（`hw/arm/xltm.c:127`/`:142`，fatal 在 `:137`/`:151`），未映射就 `exit(70)`。**没有任何一处会把「PA 非法」翻译成 guest data abort。**
2. **F1（`xlt: guest MMIO write failed addr=0xfffffffbcaba3a80 size=8 value=0x1 pc=0xfffffff0072c907c cpu=0`，rc 70）的地址不可能是 walker 产物**：walker 每一级都被 `& 0x0000fffffffff000` 截到 48 位（`xlt/src/p2.cpp:1126`、`:1214`、`:1160`、`:1165`），不可能出现 bit48 以上置位的宿主地址。该地址只能是 **guest VA 被当成 PA** 送入宿主桥。
3. 能把 guest VA 当 PA 的路径只有两条：**JIT flat 分支**（`xlt/src/lift.cpp:1032-1045` 读 / `:1129-1155` 写，`if (!r.mmu_on)`，直接把 `addr` 交给 host 指针或 `xlt_host_write`）与 **p2 identity 出口**（`xlt/src/p2.cpp:1065`，`if ((sctlr & 1) == 0) { *pa = va; }`）。因此 F1 是「某次 guest 访存在 MMU-off 语义下执行」，不是页表问题。
4. in-tree 引擎是**单 vCPU**（`xlt/src/p2.cpp:4353` 注释、全仓无 per-CPU 状态），只有一条 `sctlr`/`ttbr0` shadow；SMP 栈把 `g_engine` 做成进程级 `make_current()` 指针、块缓存跨 vCPU 共享（`MmuCache`）。**一旦某个 vCPU 的 slice 以 MMU-off 状态执行到「kernel VA 所以为合法 PC」的块**，就会产生 F1 这种「高地址宿主写」。这段机制在 in-tree 代码里不存在，是补丁引入的，但**兜底缺口在 in-tree 代码里就存在**（P1-1/P0-1）。
5. 所有转发点都不产生 guest data abort：`mmu_slow_read/write`（`p2.cpp:2130/2175`）只有 `translate` 失败才 `record_sync_fault`，`translate` 成功但物理访问失败时是**进程 fatal**（读/写）或**静默丢写/静默 0**（GIC 窗口只读 0、`xlt_sysreg_read` 缺 host op 返回 0）。
6. 唯一确定的「静默 0」：`xlt_sysreg_read`（`xlt/src/libxlt.cpp:158-167`）在 `HostOps::read_sysreg == nullptr` 时返回 0 且不报错；`xlt_sysreg_write` 同理静默丢弃。
7. 单测缺口明确：`xlt/tests/` 现有夹具全是 256 MiB 内、单 vCPU、MMU-on 的组合，**没有一条覆盖「未映射/high-half/设备窗口/跨页/ASID≠0」**，所以 F1 这类回归可以一路绿灯进到 7G 启动。

---

## 2. 审计方法（只读）

- 阅读引擎全部访存路径：`xlt/src/p2.cpp`（translate/read_data/write_data/fetch/mmu_slow/read_phys/write_phys/gic/DC/IC/excl）、`xlt/src/lift.cpp`（emitLoad/emitStore/emitLoadPair/emitStorePair/LSE）、`xlt/src/libxlt.cpp|.h`（HostOps、xlt_host_*、xlt_sysreg_*、make_opts/BlockKey/run loop）、`xlt/src/vec.cpp`、`xlt/src/exclusive.cpp`。
- 阅读 QEMU 侧：`xlt/qemu/patches/0002-hw-arm-add-xlt-machine.patch`（物理窗口、`xltm_read_mem/write_mem`、HostOps 接线）、`0003-hw-arm-xlt-ramfb-display.patch`；对照 QEMU 8.2 语义 `system/memory.c`（unassigned → `MEMTX_DECODE_ERROR`）、`system/physmem.c:2838-2876`（`address_space_read/write` 原样返回 error）。
- 交叉核对 out-of-tree SMP 补丁（t277）与 t285 的 F1 日志。
- 复现尝试：用 t285 的 7G `-smp 4` 命令 + t284 诊断二进制在 gdb 下断 `xlt_host_write`（`$rdi > 4GiB`），日志在 `/data3/xlt-logs/t290/gdb-f1/`。7 次尝试全部落在另一种 flaky 失败（`Synchronous Exception at 0x00000001FFC61570`，QEMU 挂住直到 timeout），未命中 F1，因此**未取得 gdb 旁证**；报告结论基于静态证据链 + t285 的 F1 日志。

---

## 3. 表 A：guest 访存 → host 转发点全表

风险等级：**P0** = 可直接导致进程级 fatal 或错误写入宿主内存；**P1** = 语义偏差（应产生 guest abort 却没有）；**P2** = 健壮性/诊断。

| # | 位置（file:line） | 触发 | 当前行为 | guest data abort 兜底 | 风险 |
|---|---|---|---|---|---|
| T1 | `xlt/src/p2.cpp:743` `Impl::read_phys` | 任何 interpreter/JIT-slow 读 | GIC 窗口 → 取 GIC；`0x40000000..0x40000000+256MiB` → `host->ram` 直拷；**其它** → `host->read_mem` → `xltm_read_mem` → `address_space_rw`；未映射 → `fatal(...,70)` | ❌ 无 | **P0** |
| T2 | `xlt/src/p2.cpp:768` `Impl::write_phys` | 任何 interpreter/JIT-slow 写 | 同上（GIC/256MiB/host→`xltm_write_mem`→未映射 `exit(70)`） | ❌ 无 | **P0**（F1 就在这里退出） |
| T3 | `xlt/src/p2.cpp:725` `Impl::mmio_read` / `:738` `Impl::mmio_write` | `xlt_host_read/write` 先查 | 只认 GICD（`gic_read/gic_write`，`p2.cpp:543/641`，窗口 `[0x08000000,0x08010000)` 64 KiB；GICR `0x080A0000+` 不识别 → 落宿主桥） | 返回 false 表示「不是我的窗口」 | P2 |
| T4 | `xlt/src/p2.cpp:2663` `p2_mmio_read` / `:2668` `p2_mmio_write` | JIT helper 入口 | 判空 `g_engine` → `mmio_read/write` | 无 | P2 |
| T5 | `xlt/src/libxlt.cpp:139-148` `xlt_host_read` | JIT/引擎 | `p2_mmio_read` → `ops->read_mem` → 缺失 `host_fatal(...,70)` | ❌ 无 | **P0** |
| T6 | `xlt/src/libxlt.cpp:150-157` `xlt_host_write` | JIT/引擎 | `p2_mmio_write` → `ops->write_mem` → 缺失 `host_fatal(...,70)` | ❌ 无 | **P0** |
| T7 | `xlt/src/lift.cpp:1032-1045` emitLoad flat 分支 | 块以 `mmu_on == false` 编译 | `off = addr - ram_base; off <= ram_size-size` → 直接宿主指针读；否则 `xlt_host_read(addr,...)` | ❌ 无（把 VA 当 PA） | **P0** |
| T8 | `xlt/src/lift.cpp:1129-1155` emitStore flat 分支 | 同上 | 命中 RAM 窗口 → 宿主指针直写（`:1147`）；否则 `xlt_host_write(addr,val,size)`（`:1150`） | ❌ 无（**F1 形态**） | **P0** |
| T9 | `xlt/src/lift.cpp:1088` SoftTLB store fast path / `:985` load fast path | `mmu_on && soft_tlb && mode≥1` | 命中条目后直接对宿主 RAM 指针 `CreateAlignedStore`；未命中/越权走 T10 | ❌ 无（TLB 条目由 translate 填充，窗口外不会填，但**没有运行时校验**） | P1 |
| T10 | `xlt/src/lift.cpp:992/1015/1092/1113` `xlt_mmu_slow_ld/st` | SoftTLB miss | → `P2Engine::mmu_read/write`（`p2.cpp:2461/2467`）→ `mmu_slow_read/write` | 仅 translate 失败时 `record_sync_fault` | **P1** |
| T11 | `xlt/src/p2.cpp:1322` `read_data` / `:1363` `write_data` | interpreter 访存、DC ZVA | translate → read_phys/write_phys（逐字节） | 仅 translate 失败 | **P0**（写路径同 F1 终点） |
| T12 | `xlt/src/p2.cpp:1400` `Impl::fetch` / `:2473` `P2Engine::mmu_fetch` | interpreter 取指 / JIT 慢取指 | 逐字节 translate + read_phys；**忽略 read_phys 失败** | 仅 translate 失败 → instruction abort | P1 |
| T13 | `xlt/src/p2.cpp:1103` walker 描述符读 | 页表遍历 | `read_phys(table + idx*8, 8, raw)`，失败 → 进程 fatal（或静默返回长度 0 继续解码） | ❌ 无（坏 TTBR 会把任意地址送进宿主桥） | **P1** |
| T14 | `xlt/src/p2.cpp:4350-4378` `kDc` DC ZVA | `dc zva` | `write_data(addr+off,8,0)` × 64 B，失败仅结束块 | 部分 | P2 |
| T15 | `xlt/src/p2.cpp:2217` `mmu_excl_pa` / `:2626` `P2Engine::mmu_excl_pa` / `:2734-2755` excl reserve/claim | LDXR/STXR/LSE | translate → 用 PA 做独占监控 key（**不访存**） | 无（但返回 false 时 `p2_mmu_excl_*` 会用 VA 当 key，见 `:2745/2753`） | P1（高half VA 会与 PA key 冲突） |
| T16 | `xlt/src/libxlt.cpp:158-167` `xlt_sysreg_read` | 任何 MSR/MRS 未建模寄存器 | host op 缺失 → **返回 0**，不报错 | — | **P1（静默 0，确定实例）** |
| T17 | `xlt/src/libxlt.cpp:169-175` `xlt_sysreg_write` | 同上 | host op 缺失 → 静默丢弃 | — | P2 |
| T18 | `xlt/src/p2.cpp:2560` `read_phys_u32` / `:2474-2484` `fetch_u32` | JIT 探针/诊断 | read_phys 失败返回 false（**但 read_phys 仍可能先 fatal**） | 无 | P2 |
| T19 | DTB 广告的 GICR：`0x080A0000` 起 `0x20000 × CPU`（`xlt/qemu/patches/0002:*:492-493`） | guest 做 GICR 访问（secondary 唤醒/waker/PPI、SGI 配置） | **机器和引擎都没建这个 region**（`pl011_create`/`virtio`/`fw_cfg` 之外无 GIC；p2 只认 GICD `[0x08000000,0x08010000)`）→ 落 `xltm_write_mem/read_mem` → unassigned → `exit(70)` | ❌ 无 | **P0（SMP 唤醒必经）** |
| T20 | 向量 Q load/store：`xlt/src/lift.cpp:3112-3135`（copy_in/copy_out 以 8B 为块调 emitLoad/emitStore） | `ldr q/str q`、lane/replicate | 逐 8B 块复用 emitLoad/emitStore → 继承 T7/T8/T9 | 同 T7/T8 | **P0 继承**（跨页时可能「前几块写成、后几块 fault」，无回滚） |
| T21 | LDP/STP 成对路径：`xlt/src/lift.cpp:1153-1215`（load pair，含 `:1195` 宿主指针快路径）与 store pair 对应段 | `ldp/stp` | 快路径直接宿主指针；miss 时两次 `xlt_mmu_slow_ld/st`，第二次 fault 时第一次已生效 | 仅 translate 失败 | **P1（跨页半写）** |
| T22 | cache 维护：`xlt/src/lift.cpp:1519-1543`（`xlt_tlbi/xlt_ic_ivau/xlt_ic_invalidate`）、`xlt/src/p2.cpp:337 ic_ivau` | `tlbi/ic ivau/dc cvau` | `dc cvau` 等为 no-op；`ic ivau` 只做「已编译页」比对，`sctlr.M==0` 时按 VA 比对 | 不访存（无 abort 需求） | P2 |

> 附：`xlt_sysreg_read/write` 的 p2 版本（`p2.cpp:1764/2416`）是内部寄存器模型，不属于「转发出 guest」范畴，但同样静默接受未知寄存器。

---

## 4. 缺口分类（这是给 code5 的判据）

- **A 类（进程 fatal，最严重）**：T1、T2、T5、T6、T7、T8、T11、T19（GICR 未建 region）、T20（向量 Q 经 emitLoad/emitStore 继承 T7/T8）—— 「guest 地址不可用」被当成宿主致命错误 `exit(70)`，等价于**把 guest 的 translation fault 升级成宿主机崩溃**。F1 属于这一类。
- **B 类（静默 0 / 静默丢写）**：T16（确定）、T12（read_phys 失败静默继续）、T14（DC ZVA 部分失败）、T3（GIC 窗口外一律「不是我的」→ 最后走 A 类）。
- **C 类（语义偏差，不产生 guest abort）**：T9（TLB 命中直接写宿主 RAM，快路径没有 FAR/ESR 可报）、T10（translate 成功即认为 OK）、T13、T15、T21（LDP/STP 跨页可能半写）、T22（dc cvau 为 no-op）。
- **架构性**：in-tree 引擎没有 per-CPU `sctlr/ttbr0`，SMP 把 `g_engine` 做成全局「当前引擎」；任何「块编译期状态 ≠ 执行期状态」的失配都会放大成 A 类。**这是 F1 在 SMP-4 才出现的结构性原因**。

---

## 5. F1 的静态证据链（为什么落点是 flat/identity，而不是页表）

1. 日志（`/data3/xlt-logs/t285/smp4-base/qemu.err` 末行；打印点 `hw/arm/xltm.c:142-151`）：
   `xlt: guest MMIO write failed addr=0xfffffffbcaba3a80 size=8 value=0x1 pc=0xfffffff0072c907c cpu=0`，rc 70，wall 73 s，serial 8507 B。
2. `addr` 高 26 位全 1（38 位 VA 的 kernel 半区形状）→ 是 VA，不是 PA。
3. walker 四条出口（`p2.cpp:1126/1160/1165/1214`）全部 `& 0x0000fffffffff000`，**结构上不可能产生该地址**。
4. 因此只有两个出口能产生它：`p2.cpp:1065`（`sctlr.M == 0` → `*pa = va`）或 `lift.cpp:1032-1045/1129-1155`（`mmu_on == false` 的 flat 块）。
5. `executable_pc` 门（`libxlt.cpp:84-91`，`pc < 64MiB` 或落在 RAM 窗口）在 `mmu_now == false` 时生效（`libxlt.cpp:859`），所以**一个正常编译的 flat 块不可能起手于 kernel VA**；剩下的可能是「块以 `mmu_on == true` 编译、执行期 shadow 的 `sctlr&1 == 0`」，或者 SMP 栈里「块的 `BlockKey.mmu_mode` 与当前 vCPU 状态不一致」的路径。两者都指向**执行期状态与编译期状态失配 + 没有 PA 守卫**，而不是页表内容。
6. 佐证：同一份日志里 `sync_faults=0`、`p2_steps≈31663`，全程**没有产生过任何 guest data abort** —— 如果是页表问题，walker 会走 `record_sync_fault` 并在 serial 打出 fault 统计。

> 这条链的价值：**先加守卫（P0-1/P0-2）就能把 F1 从「进程崩溃」降级成「guest data abort / 明确日志」，无论 mmu_mode 失配的确切来源是什么**；随后 code5 的 `XLT_SMP_P2STEP` 打印（每 slice 打 `cpu_index/engine 指针/sctlr.M/pc`）就能定位失配点。

---

## 6. 给 code5（t284/F1）的优先级清单

### P0-1 物理访问守卫（必须先做，F1 直接受益）
- 位置：`xlt/src/p2.cpp:743` / `:768`。
- 改法：新增 `bool pa_valid(uint64_t pa, unsigned size, bool write)`，窗口用**运行时** `host->ram_base/host->ram_size`（HostOps 已正确传入 7G，`xlt/qemu/patches/0002:*:631-634`）+ 显式设备白名单（GICD/GICR/PL011/fw_cfg/virtio-mmio/pflash/payload，见附录 A）；**未命中一律不走宿主桥**，转 `deliver_fault(false, pc, addr, write, 0x21)`（`xlt/src/p2.cpp:1242`，即 data abort DFSC=translation fault）并让调用方返回失败。
- 验收：在 7G `-smp 4` 下把 F1 的 `exit(70)` 变成 serial 上一行 fault 记录，QEMU 不退出。

### P0-2 让 `read_phys/write_phys` 可失败
- `read_phys` 现在返回恒定 `size`、`write_phys` 返回 void（`p2.cpp:743-786`）。改成返回 `bool`/`uint64_t` 实际长度，并让 T10/T11/T12/T13 全部按失败→guest abort 处理。
- 这一条同时修掉「walker 读到坏表就 fatal」（T13）与「fetch 忽略失败」（T12）。

### P0-3 RAM 窗口用运行时值（7G 必需）
- `p2.cpp:40-41` 的 `kRamBase/kRamSize = 256MiB` 是**编译期常量**，7G 机器上 256MiB 以上全部走 QEMU 桥（每个页表写/内核堆写都过一次 `address_space_rw`，K 级变慢且放大 F1 风险面）。改为 `host->ram_base/ram_size`（`libxlt.h:26-27` 已有）。
- 验收：`-m 7G` 启动到 BSD root 的 wall time 显著下降；`XLT_PTE_DIAG` 下 `write_phys` 的 `XLTPTE3` 行数从「几乎全部」降到「只剩 GIC/PL011」。

### P0-4 补上 DTB 已广告的 GICR region（SMP 唤醒必经）
- `xlt/qemu/patches/0002:*:492-493` 在 DTB 里广告 `intc@8000000`：GICD `0x08000000/0x10000` + **GICR `0x080A0000/0x20000`**；但机器 (`xltm_init` 只建 pflash/PL011/virtio/fw_cfg) 和 p2（只认 `[0x08000000,0x08010000)`）**都没有**对应 region。
- 后果：任何 GICR 访问（secondary 的 `GICR_WAKER`、`GICR_SGI_base+0x0100..0x0400`、`GICR_ICENABLER` 等）都落宿主桥 → unassigned → `exit(70)`。`-smp 4` 的 CPU_ON 唤醒流程会触碰这个窗口，**这是除 F1 之外的第二个 SMP 硬阻塞**（且与 F1 症状同族）。
- 改法（二选一，推荐后者）：(a) 在 `hw/arm/xltm.c` 建 `memory_region_init_io` 的 GICR stub（按 CPU 0x20000 步进，建模 WAKER/ISENABLER/IGROUPR/ISACTIVER 最小集合）；(b) 让 p2 的 `gic_read/write` 同时认 GICR 窗口，并让 `xltm_*` 在 GICR 命中时交回引擎。
- 验收：`-smp 4` 下不再出现 `guest MMIO write failed addr=0x080A....`；serial 里 secondary 能走到 `slower cores started too`。

### P1-1 flat 分支不许把任意地址交给宿主桥
- `lift.cpp:1032-1045`（读）/`:1129-1155`（写）：RAM 窗口外改为调用已有 helper `xlt_record_sync_fault`（`xlt/src/libxlt.cpp:283`，可带 FAR/ESR）或新增薄封装，**不要** `xlt_host_read/write`。
- 理由：flat 分支的设计前提是「MMU off ⇒ VA==PA」，一旦前提不成立（SMP 失配、identity 之外的映射），当前实现直接把任意地址写进宿主 MMIO 空间，这是**可写宿主设备内存的越权面**，不只是崩溃。

### P1-2 SoftTLB 快路径加窗口/epoch 校验
- `lift.cpp:1088`/`:1147` 直写宿主 RAM 指针；建议 store 前校验 `pa` 落在运行时 RAM 窗口（一次 `sub+cmp`，热路径成本可控），并确认 `tlb_epoch` 与 `chain_gen` 同步（跨 vCPU 共享块缓存时尤为重要）。

### P1-3 独占 key 用 PA 失败时不要退化成 VA
- `p2.cpp:2745/2753`：`mmu_excl_pa` 失败后仍用 `va` 调 `xlt_excl_claim`，高 half VA 会与合法 PA 空间混淆。改为失败即返回 0（视为独占失败）。

### P2-1 静默 0 加一次性告警
- `libxlt.cpp:158-167`：host op 缺失时 `warn_once`（或计数进 `XLTCACHE` 统计行），避免 SMP 下把「没建模的 sysreg」当成 0 继续跑。

### P2-2 DC ZVA / IC IVAU 语义
- `p2.cpp:4350-4378`：`dc zva` 失败要 abort；64B line 大小硬编码加注释/常量。`ic_ivau`（`p2.cpp:337`）在 `sctlr.M==0` 时只按 VA 页比对，可接受但要写进注释。

---

## 7. 单测矩阵（给 code5 的回归网，全部可在 `xlt/tests/` 落地）

夹具建议：`xlt/tests/p2_irq_test.cpp:55-58` 的 `HostOps` 构造方式 + `xlt/tests/jit_mmu_test.cpp` 的页表搭建；QEMU 级用 `xlt/qemu/p2/run.sh`。

| # | 场景 | 输入 | 期望（不含修复的现状） | 修复后期望 | 挂点 |
|---|---|---|---|---|---|
| M1 | high-half 非设备 VA | `store [0xfffffffbc4ba3a80]`，`sctlr.M=1`，TTBR0 用户表无此映射 | 进程 `exit(70)`（T2） | guest data abort，ESR.DFSC=translation fault，引擎存活 | `xlt/tests/`（新增 `p2_abort_test.cpp`） |
| M2 | 设备窗口 | `0x080A0000+0x10000`（GICR，4 核偏移）、`0x09000000`（PL011） | GICR ≥ 窗口 → 走宿主桥；PL011 能写 | 显式白名单命中/未命中都**不** fatal | 同上 |
| M3 | RAM 高地址 | `pa = 0x40000000 + 0x1F0000000`（>256MiB） | 走 QEMU 桥（慢但能过） | 命中 `host->ram`，不触碰 `address_space_rw`（可用计数器断言） | `p2_*_test` |
| M4 | 未映射 PA | `0x30000000`（< ram_base） | fatal | guest abort | 同 M1 |
| M5 | 跨页写 | 8B 写 `0x...ffc`，第二字节页未映射 | 可能部分写入 | 全部预检后再写（`mmu_slow_write` 已有预检，需覆盖 `write_data`/flat 分支） | 同上 |
| M6 | ASID≠0 | `TTBR0 = 0x190563800 \| 0x1234`，2 KiB 对齐根表（SUBPAGE_L1） | t272 前会掩错 | 掩码 `& ~0x7ff` 且清 ASID 位，walk 正确；TLBI ASID 生效 | `xlt/tests/translate_root_test.cpp`（已存在，扩展） |
| M7 | JIT flat 模式高地址写 | `opts.mmu_on=false`，`store [kernel VA]` | `xlt_host_write(VA)` → 宿主桥 | `xlt_data_abort`，不触碰宿主 | `jit_mmu_test.cpp` 扩展 |
| M8 | MMIO 读未映射 | `load [0x09000000+0x1000]` | fatal | abort 或显式「未实现设备」日志 | 同 M1 |
| M9 | SMP 失配（可选，需 t277） | 4 vCPU，secondary 处于复位态时调度 | F1 | P0-1 后变 abort；配 `XLT_SMP_P2STEP` 打印 | t277 分支的 tests/ |

> 现有 `xlt/tests/` 的 `decode/exclusive/jit_mmu/p2_idregs/p2_irq/translate_root` 都不覆盖以上任何一行；M1/M3/M4/M6 是**最小可落地集合**（不依赖 t277）。

---

## 8. 如何复现（命令原样）

### 8.1 F1（需要 t277 SMP 栈 + t284 诊断二进制）
```bash
# 二进制：/data3/xlt-work/t279/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64（t285 复现所用）
#         /data3/xlt-work/t284/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64（20:02 诊断版）
/data3/xlt-work/t279/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 -M xlt -accel xlt \
  -cpu cortex-a76 -smp 4 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/data3/xlt-work/p2-fixtures/boot/images/efi64.fd \
  -drive if=pflash,format=raw,file=/data3/xlt-logs/t285/smp4-base/vars.fd \
  -drive file=fat:rw:/data2/xlt-work/t133/esp,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0,bus=virtio-mmio-bus.0 \
  -device virtio-tablet-device,id=tablet -device virtio-keyboard-device,id=keys \
  -global virtio-mmio.force-legacy=false \
  -device loader,file=/data3/xlt-work/p2-fixtures/boot/images/payload.bin,addr=0xF0000000,force-raw=on \
  -display none -monitor none -no-reboot \
  -serial file:/tmp/serial.log -qmp unix:/tmp/qmp.sock,server,nowait
```
- 期望：~70-75 s 后 `serial.log` 里 markers 出现 `bsd_root=true`、`slower cores started too=false`，`qemu.err`/stderr 末行出现 `xlt: guest MMIO write failed addr=0xfffffff... size=8 value=... pc=0xfffffff0072c907c cpu=0`，退出码 70。
- **flaky**：7G 启动还有两种无关失败（`Synchronous Exception at 0x00000001FFC61570`、shell 起来但没进 BSD root），多跑几次；t285 记录 smp4-base 3/3 复现 F1。

### 8.2 只读静态核对（我实际跑过的）
```bash
cd /home/lshan/iosvm&o
grep -n "kRamBase\|kRamSize" xlt/src/p2.cpp                      # 40-41 常量
grep -n "read_phys(\|write_phys(" xlt/src/p2.cpp                  # 全部调用点
grep -n "xlt_host_read\|xlt_host_write" xlt/src/libxlt.cpp        # 139-157
grep -n "CreateAlignedStore(v, hp" xlt/src/lift.cpp              # 1088 soft-tlb 快路径
sed -n 1129,1155p xlt/src/lift.cpp                                # flat store（F1 形态）
sed -n 743,786p xlt/src/p2.cpp                                    # 256MiB 窗口 + fatal
```

### 8.3 gdb 旁证（可选，未作为结论依据）
`/data3/xlt-logs/t290/try3.sh`：在 `xlt_host_write` 上断 `$rdi > 4GiB`，跑上面命令，命中后 `bt` 应显示调用者是不是 JIT 代码（无符号）还是 `p2::Impl::write_phys`。日志 `/data3/xlt-logs/t290/gdb-f1/r*/gdb.out`。

---

## 9. 附录 A：xlt 机器物理地址窗口（供 P0-1 白名单）

| 区域 | 基址 | 大小 | 读/写 | 备注 |
|---|---|---|---|---|
| RAM | `0x40000000` | `-m`（最大 7 GiB） | RW | `xlt.ram` |
| pflash bank0 | `0x00000000` | 64 MiB | RO | EFI 固件 |
| pflash bank1 | `0x04000000` | 64 MiB | RW | vars |
| GICD | `0x08000000` | 64 KiB | RW | `p2.cpp:543/641` 已建模 |
| GICR | `0x080A0000` | `0x20000 × ncpu`（4 核 → 到 `0x08120000`） | RW | **机器未建 region、p2 未建模**；DTB 却广告了它 → 访问即 unassigned fatal（见 P0-4） |
| PL011 | `0x09000000` | 4 KiB | RW | |
| fw_cfg | `0x09020000` | 0x18 | RW(wide) | |
| virtio-mmio | `0x0A000000` | `0x200 × 32` | RW | |
| payload (loader) | `0xF0000000` | payload 大小 | RO/RW | 引擎入口，`-device loader` |
| ramfb | （无 MMIO 窗口） | — | — | 通过 fw_cfg `etc/ramfb` 配置，帧缓冲落在 RAM 内 |
| PL031 / ITS | 未创建 | — | — | DTB 未广告；guest 若访问 → unassigned fatal（P0-4 同族） |

> 结论：**P0-1 的白名单要按机器实际 window 生成，而不是硬编码**；建议由 `hw/arm/xltm.c` 把窗口表塞进 `HostOps`（或在 `fatal` 之外新增 `mmio_map` 回调），引擎只做「是否在窗口内」判断。

## 10. 附录 B：关键证据摘录

- F1 探针（`hw/arm/xltm.c:142-151`，t279 诊断补丁）：打印 `addr/size/value/pc/cpu` 后 `exit(70)`。
- t285 `smp4-base` 末行：`xlt: guest MMIO write failed addr=0xfffffffbcaba3a80 size=8 value=0x1 pc=0xfffffff0072c907c cpu=0`。
- 引擎统计（同日志）：`sync_faults=0`、`p2_steps≈31663`、`softtlb_hits=2.2e8`、`misses≈2.1e6`、`ptw≈5.2e5`。
- in-tree 单 vCPU 证据：`xlt/src/p2.cpp:4353`（"single-vCPU interpreter"）、全仓 `grep cur_cpu` 无状态。
- SMP 栈证据：t277 补丁 `LibXlt::Impl` 持 `std::vector<std::unique_ptr<Vcpu>>` + 进程级 `g_engine`（`make_current()`）+ 跨 vCPU `MmuCache`。

## 11. 回退说明

本次为只读审计：**仓库里只新增了 `reports/xlt-p25-mmio-audit.md` 一个文件**，未改任何源码/构建/测试文件，与 t284 的改动不冲突，无需回退、不提交代码。我的临时产物都在 `/data3/xlt-logs/t290/`（gdb 脚本、日志）与 `/data3/xlt-work/t290/qemu-dbg`（t284 诊断二进制副本）。若不需要 gdb 尝试，可 `rm -rf /data3/xlt-logs/t290 /data3/xlt-work/t290`。
