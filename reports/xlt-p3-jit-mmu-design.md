# xlt P3 JIT-MMU 快速路径设计报告

> 状态：只读设计与可行性评估（未修改任何源码、未提交）
> 基准仓库：`/home/lshan/iosvm&o` 分支 `feat/xlt-translator`（HEAD `8236bab`，参考 `t151-mmu-jit-wip.patch` 与 `t153-green-work.patch`）
> 目标：在开启 stage-1 MMU（`SCTLR_EL1.M == 1`）后以 **LLVM JIT + 内嵌 SoftTLB** 取代当前 P2 解释器（~0.76 MIPS），把 7G/12G 启动相对 TCG 的 73–153× 差距压缩至 MVP ≤ 10×、完整版 ≤ 3×，为 P2.5 主屏 parity 腾出单跑预算。

---

## 1. 现状剖析：引擎流水线、MMU 判定、故障路径与 t151 复盘

### 1.1 当前 JIT 区域生成与执行模型

核心代码位于 `xlt/src/{xlt.h,libxlt.cpp,jit.cpp,lift.cpp,decode.cpp,p2.cpp}`：

| 组件 | 关键位置 | 现状行为 | MMU 化障碍 |
|---|---|---|---|
| **寄存器状态** | `xlt.h:38-46` (`CpuRegs`) | 扁平 standard-layout：`x[31]`, `sp`, `pc`, `nzcv`, `halted`, `exit_code`, `v[32]`；无 MMU/TLB/fault 字段 | 缺少 SoftTLB 指针与故障/回退通信通道（或独立 `JitRuntimeCtx`） |
| **区域构造** | `lift.cpp:2754-2829` (`translate_region`) | 以 `entry_pc` 为根，用工作表 `r.wl`/`r.bbs` 递归吸收所有直接分支目标（`B`, `B.cond`, `CBZ/CBNZ`, `TBZ/TBNZ`）；顺序直线上限 `p - pc > 256*4` | **无 4 KiB 页边界切分**：顺序顺落和内部条件分支都会跨页，进入非连续 PA、未映射页或 XN 页 |
| **翻译期取指** | `lift.cpp:2795-2803` | `p` 落在 `[ram_base, ram_base+ram_size)` 则 `memcpy`，否则 `xlt_host_read(p, 4)` | 完全按平坦 PA 取指，不走 stage-1 翻译与执行权限检查 |
| **寄存器/标志缓存** | `lift.cpp:72-97, 2685-2750` | `buildEntry` 把全部 `x`/`v`/`sp`/`nzcv` load 进局部 `alloca`；`setReg`/`setVec`/`setSPV`/`setFlags` **即时写回**对应 `alloca`；`finalizeRegion` 在统一 `exit_bb` 把 `written` 集合刷回 `CpuRegs` | **利好**：任意位置只要跳转到 `exit_bb`，`CpuRegs` 就是截至当前指令的精确架构状态；但直接从块内调 C helper 发异常会绕过 `exit_bb`，导致寄存器与 `NZCV`/`SP` 失步 |
| **数据访存** | `lift.cpp:570-628` (`emitLoad`/`emitStore`) | **全部**数据访存（标量 LDR/STR/LDP/STP、向量 LDR/STR/LD1..4/ST1..4、LDXR/STXR、LDAR/STLR、LSE 原子、STZERO）统一汇聚在此；做 `addr - ram_base <= ram_size - size` 判定，命中直接 GEP，未命中调 `xlt_host_read/write` | 单一汇合点极利于改造；但当前无 VA→PA 转换、无权限检查、无故障退出 |
| **指令解码** | `decode.cpp:815-851, 1660-1923` | 产出中性 `Insn`，已区分 `kTlbi`/`kDc`/`kIc`/`kAt`/`kDsb`/`kIsb`/`kEret`/`kSvc`/`kBrk`/`undefined_encoding` | `decode()` 本身可复用；但在 `lift.cpp:746-767` 中 `kTlbi`/`kDc`/`kIc`/`kDsb`/`kIsb`/`kWfi`/`kWfe` 全被当作 **no-op** |
| **隐蔽缺陷：`DC ZVA`** | `lift.cpp:756` vs `p2.cpp:3666-3688` | `decode.cpp` 把 `DC ZVA`（`0xd50b7420`）解码为 `Opcode::kDc`；P2 把它执行为 64B 清零写，但 **`lift.cpp:756` 把 `kDc` 直接当 no-op 吞掉** | EDK2/XNU 用 `DC ZVA` 清零页表和内存池；在 MMU-JIT 下不实现它必导致页表垃圾数据与随机崩溃 |
| **块缓存与 ORC** | `libxlt.cpp:269-353`, `jit.cpp:217-228` | `static DCacheEntry dc[8192]` 仅按 `(pc, mmu_now)` 键控；`jit.cpp` 用固定符号名 `"g" + pc` 且无模块回收 | 重译同一 PC 会撞 ORC 符号重定义；缺少 `pa`/`mmu_mode`/`code_epoch` 维度；缺 `ResourceTracker` 会内存泄漏 |
| **调度与中断** | `libxlt.cpp:292-378` vs `p2.cpp:1825-1832` | `LibXlt::run()` 循环仅在 `p2->enabled()` 为真时进入 P2；JIT 循环**从不**调 `timer_update()` 或检查 `gic_irq_pending()` | 一旦绕过 P2，时钟和外设 IRQ 彻底饿死 |

### 1.2 当前 MMU 使能判定与故障退出路径

1. **MMU 使能判定（`p2.cpp:1924-1934`）**：
   ```cpp
   static const bool force_flat = getenv("XLT_P2_FORCE") != nullptr;
   static const bool mmu_jit = getenv("XLT_MMU_JIT") != nullptr;
   if (mmu_jit && (sctlr & 1) != 0)
       return false;
   return (sctlr & 1) != 0 || gic_active || force_active || force_flat;
   ```
   - 默认路径下，只要 `SCTLR_EL1.M == 1` 或任意一次访问过 GIC（`gic_active == true`），`enabled()` 恒返回 `true`，整机锁死在 P2 解释器。
   - 实测（`reports/xlt-p2-throughput-report.md`、`reports/xlt-p25-baseline.md`）：EDK2 开启 MMU 前仅跑 48 条 JIT 指令，之后 **99.9999%** 指令走 P2（每条指令 4 字节逐字节 `fetch()` + 每次调 Capstone `cs_disasm_iter()` + 解释器大 `switch`），吞吐仅 **~0.76 MIPS**，7G 启动里程碑比 TCG 慢 **73×–153×**（`vm_page_bootstrap` 1375.45 s vs 8.98 s）。
2. **故障退出路径对比**：
   - **P2 路径（架构精确）**：`p2.cpp:1013-1126` 的 `take_exception()` / `deliver_fault()` / `alignment_fault()` / `deliver_illegal_state()` 完整实现了 `ELR_EL1`、`SPSR_EL1`（拼合 `regs->nzcv` 与 `pstate`）、`ESR_EL1`（EC+IL+ISS）、`FAR_EL1`、`SP_EL0/SP_EL1` 栈组切换、`SCTLR_EL1.SPAN` → `PSTATE.PAN` 传播、以及按 `(from_el, from_spx)` 跳转 `VBAR_EL1 + {0x000, 0x200, 0x400}`。
   - **JIT 路径（无异常模型）**：`lift.cpp` 中 `kAt`（`xlt_at_unsupported`）、`kSvc`/`kBrk`/`kEret`/`kUnsupported`（`xlt_unsupported`）、`emitAlignFaultCheck`（`xlt_lse_align_fault`）、以及越界访存全部调用 **noreturn `host_fatal()`** 直接以 rc 70/71/72 杀进程。

### 1.3 t151 WIP 复盘（`t151-mmu-jit-wip.patch` 与 `t153-green-work.patch`）

经核查 `/data2/xlt-work/t151-mmu-jit-wip.patch` 与 `/home/lshan/xlt/t153-green-work.patch`（lines 725–1450），t151 做了两套实验开关，分别暴露了完整的根因谱系：

1. **`XLT_MMU_JIT=1`（全 helper 翻译原型）**：
   - 做法：`emitLoad`/`emitStore` 在 `r.mmu == true` 时改为每次调用 `xlt_mmu_ld(addr, size)` / `xlt_mmu_st(addr, val, size)`，翻译期取指改为 `xlt_mmu_fetch(p)`，ORC 符号加了 `module_serial++`。
   - **致命问题**：
     - 故障直接 `host_fatal(..., 70)`，且传给 `p2_mmu_ld/st` 的 **`pc` 硬编码为 `0`**（`t153-green-work.patch:825,832`）；即使不 fatal，也未刷回 `CpuRegs` allocas，发异常必然写坏 `SPSR.NZCV`/`SP`/通用寄存器。
     - 未做跨页切分：`translate_region` 顺着未走到的分支跨页调用 `xlt_mmu_fetch`，在翻译期误触发未映射/XN 故障。
     - 性能上每条 load/store 都走 C ABI 跨界调用，失去内联快路径优势。
2. **`XLT_P2_HIGH=1`（低 VA 走平坦 JIT、高 VA 走 P2）**：
   - 做法：`p2.cpp` 中若 `(pc >> 48) == 0xffff` 或 `pc` 在 pflash/RAM 外则回 P2，其余低 VA 走平坦 JIT（不翻译地址）。
   - **停在 `DevicePathDxe` 的根因**：
     - EDK2 进入 DXE 后虽大部分代码低址恒等映射，但**低址代码块会访问非平坦数据页、保护页（guard/RO 页）或 MMIO/重映射区**；平坦 JIT 直接用 VA 当 PA 读写，或跳过权限故障，且缺少 `DC ZVA` / `TLBI` / `IC` / IRQ 轮询，导致状态漂移或 `xlt_bad_mem` 退出。
     - `DCacheEntry` 未含 `epoch`/`pa`，页表重映射或驱动卸载重加载后执行陈旧机器码。

**核心教训**：不能靠“猜低地址恒等映射”绕开 MMU，也不能靠“每条访存调 C helper + 遇 fault 就 fatal”。必须采用 **单页块切分 + 内嵌 SoftTLB 快路径 + 慢路径回填与精确故障退出 + P2 单步回退** 的统一架构。

---

## 2. 核心设计：JIT 内嵌 Stage-1 访问检查与慢路径交接

### 2.1 整体架构与执行流

```
                     ┌──────────────────────────────────────────┐
                     │        LibXlt::run() 主调度循环          │
                     │  1. 检查 pending_fault → p2->commit()    │
                     │  2. 检查 timer/IRQ（间隔/块边界）        │
                     │  3. 判定走 P2 单步 / P2 持续 / JIT-MMU   │
                     └───────────────┬──────────────┬───────────┘
                                     │              │
                        (回退/单步/P2_FORCE)     (JIT-MMU 模式)
                                     ▼              ▼
                            ┌──────────────┐  ┌─────────────────────────────┐
                            │   P2Engine   │  │ I-TLB 查 va_pc → (pa_pc,ok) │
                            │ (单步/权威模型)│  │ 失败 → deliver_fault(I-Abort)│
                            └──────────────┘  └──────────────┬──────────────┘
                                                             ▼
                                              ┌─────────────────────────────┐
                                              │ CodeCache 查                │
                                              │ (va, pa, mmu_mode, code_ep) │
                                              │ miss → translate_region(1页)│
                                              └──────────────┬──────────────┘
                                                             ▼
                                              ┌─────────────────────────────┐
                                              │ 执行 LLVM JIT 机器码        │
                                              │  • 数据访存：Inline SoftTLB │
                                              │    ├─ hit  → 宿主 RAM 直访  │
                                              │    └─ miss → slow_ld/st()   │
                                              │       ├─ ok    → 回填/MMIO  │
                                              │       └─ fault → emitExit() │
                                              │  • TLBI/IC/ISB/MSR → 钩子+退│
                                              │  • AT/ERET/SVC/WFI → P2 单步│
                                              │  • exit_bb 统一刷回 CpuRegs │
                                              └─────────────────────────────┘
```

### 2.2 SoftTLB 数据结构与多权限视图（`mmu_idx`）

#### 为什么不能复用当前 `P2Engine::Impl::TlbEntry`
当前 `p2.cpp:128-139` 的 `TlbEntry` 有 6 个独立 `bool`，每次查表都要动态读 `current_el()` 与 `pstate.PAN`，在 IR 里展开分支过重。

#### JIT SoftTLB 结构（预计算权限 + Host Addend）
采用 QEMU TCG 风格的 **“权限折叠进 Tag + 宿主指针偏移量（addend）”** 设计，放在标准布局结构 `JitTlbState` 中，由 `CpuRegs` 持有其指针（或作为块入口参数传入，避免新增全局单例，兼容未来 SMP）：

```cpp
enum JitMmuMode : uint8_t {
    kMmuFlat     = 0,  // SCTLR_EL1.M == 0
    kMmuEl1Pan0  = 1,  // M == 1, EL1, PSTATE.PAN == 0
    kMmuEl1Pan1  = 2,  // M == 1, EL1, PSTATE.PAN == 1
    kMmuEl0      = 3,  // M == 1, EL0
};

static constexpr uint32_t kJitTlbBits    = 11;              // 2048 项（覆盖 8 MiB 工作集）
static constexpr uint32_t kJitTlbEntries = 1u << kJitTlbBits;
static constexpr uint64_t kJitTlbMask    = kJitTlbEntries - 1;
static constexpr uint64_t kTlbInvalidTag = 1ULL;            // 低位=1，永不等于 4 KiB 对齐的 va_page

struct alignas(32) JitTlbEntry {
    uint64_t tag_r;    // 若该页在当前 mmu_idx 下可读且落在平直 RAM 内，为 va_page；否则 kTlbInvalidTag
    uint64_t tag_w;    // 若可写且落在平直 RAM 内，为 va_page；否则 kTlbInvalidTag
    int64_t  addend;   // (intptr_t)ram_ptr + (int64_t)(pa_page - ram_base) - (int64_t)va_page
    uint64_t pa_page;  // 物理页基址（低位 bit0: exec_ok，供 I-TLB 与 exclusive PA 复用）
};
static_assert(sizeof(JitTlbEntry) == 32 && std::is_standard_layout<JitTlbEntry>::value);

struct JitTlbState {
    JitTlbEntry tables[3][kJitTlbEntries]; // 索引 0=El1Pan0, 1=El1Pan1, 2=El0（总计 192 KiB，L2 常驻）
    JitTlbEntry *active;                   // 指向当前 mmu_idx 对应表；EL/PAN 切换时 O(1) 切指针！
    uint64_t    tlb_epoch;
    uint64_t    code_epoch;
};
```

**四个关键设计亮点**：
1. **3 张独立表解决 `EL0↔EL1` 与 `PAN 0↔1` 抖动**：XNU 在 `copyin`/`copyout` 期间高频翻转 `PSTATE.PAN`，在系统调用/异常时高频切换 `EL0↔EL1`。维护 3 张表，只需在 EL/PAN 变更时 O(1) 切换 `active` 指针，**零清空成本**。
2. **一次比较同时完成 6 项检查**：填入 `JitTlbEntry` 时就已校验 `AF==1`、`AP[2:1]`、`PAN`、且目标 `pa_page` 落在 `[ram_base, ram_base + ram_size)` 且非 GIC/MMIO 窗口。因此快路径仅比对 `cmp_tag == entry.tag_{r,w}`，一次就排除：TLB 未命中、权限不足、AF=0、PAN 拒绝、MMIO/pflash、以及跨页访存！
3. **无分支跨页检测折叠进 `cmp_tag`**：
   - `va_page = va & ~0xfffULL`
   - 若 `size == 1`：`cmp_tag = va_page`（永不跨页）
   - 若 `size > 1`：`cross = ((va & 0xfffULL) + (size - 1)) >> 12`（跨页时为 `1`，不跨页为 `0`），`cmp_tag = va_page | cross`。
   - 跨页时 `cmp_tag` 最低位为 1，永远无法匹配合法的 `entry.tag_{r,w}`（低 12 位必为 0），自然落入慢路径！
4. **4 KiB 粒度天然兼容 16 KiB 扩展**：核查 `xlt/tests/fixtures/p2/mmu16k/README.md` 与 `p2.cpp:41,860-982`，XNU/HakiOS 实际 `TCR_EL1 = 0x22A51A251A` 的 `TG0=0b00`(4 KiB)、`TG1=0b10`(4 KiB) 均为 4 KiB 粒度。即便未来支持 16 KiB 粒度，因为 16 KiB 是 4 KiB 的整数倍，只需在慢路径按被访问的 4 KiB 子页填充 `JitTlbEntry`，快路径 IR 一行不用改。

### 2.3 LLVM IR 中的快路径与慢路径表示

块入口 `buildEntry` 加载一次 `r.tlb_base = load ptr, cpuField(offsetof(CpuRegs, active_tlb))`（单块内 `EL`/`PAN` 不变，见 §3.2），之后每次 `emitLoad(r, addr, size, insn_pc)` 发出如下 IR：

```llvm
; --- Inline SoftTLB Fast Path (MMU Load, size in {1,2,4,8}) ---
%idx      = and i64 (lshr i64 %va, 12), 2047
%entry    = getelementptr inbounds %JitTlbEntry, ptr %tlb_base, i64 %idx
%tag_ptr  = getelementptr inbounds %JitTlbEntry, ptr %entry, i32 0, i32 0  ; tag_r (store用 i32 1: tag_w)
%tag      = load i64, ptr %tag_ptr, align 8
%va_page  = and i64 %va, -4096
; size > 1 时叠加跨页位（size == 1 直接用 %va_page）
%off      = and i64 %va, 4095
%cross    = lshr i64 (add nuw nsw i64 %off, (size - 1)), 12
%cmp_tag  = or i64 %va_page, %cross
%hit      = icmp eq i64 %tag, %cmp_tag
br i1 %hit, label %m.fast, label %m.slow, !prof !branch_weights(999, 1)

m.fast:
  %add_ptr  = getelementptr inbounds %JitTlbEntry, ptr %entry, i32 0, i32 2 ; addend
  %addend   = load i64, ptr %add_ptr, align 8
  %host_i   = add i64 %va, %addend
  %host_p   = inttoptr i64 %host_i to ptr
  %fast_val = load i<size*8>, ptr %host_p, align 1
  br label %m.merge

m.slow:
  ; 冷路径：walk 页表 / 权限判定 / 回填 SoftTLB / 处理 MMIO 或跨页 / 记录 PendingFault
  %faulted  = call i32 @xlt_mmu_slow_ld(i64 %va, i32 size, i64 insn_pc, ptr %slow_val_slot)
  %is_fault = icmp ne i32 %faulted, 0
  br i1 %is_fault, label %m.fault, label %m.slow.ok

m.fault:
  ; 直接跳到区域统一 exit_bb！所有修改过的 a_x/a_v/a_sp/a_nz 精确刷回 CpuRegs！
  br label %exit   ; PHI incoming value = i64 insn_pc

m.slow.ok:
  %slow_raw = load i64, ptr %slow_val_slot, align 8
  %slow_val = trunc i64 %slow_raw to i<size*8>
  br label %m.merge

m.merge:
  %val = phi i<size*8> [ %fast_val, %m.fast ], [ %slow_val, %m.slow.ok ]
```

**关键实现细节**：
- **分支权重 `!prof`**：给 `m.fast` 标高权重（如 999:1），LLVM 代码布局会把 `m.slow`/`m.fault` 放到函数末尾冷区，保证主线热指令 i-cache 紧凑。
- **`emitStore` 与 Exclusive Monitor**：
  - 现有 `lift.cpp:596-611` 检查全局 `xlt_excl_active`。在 MMU 模式下，当 `xlt_excl_active != 0` 时，可直接借 `entry.pa_page | (va & 0xfff)` 传 **PA** 给 `xlt_excl_invalidate(pa, size)`，或者干脆在 `xlt_excl_active != 0` 时让该次 store 走慢路径（因 `LDXR..STXR` 窗口极短，对性能无感且省去在每个 store 发射额外块）。
  - 同样，`LDXR`/`STXR`（`lift.cpp:1421-1514`）在 MMU 模式下必须传翻译后的 **PA** 给 `xlt_excl_reserve/claim/claim_pair`，避免高低 VA 别名导致 monitor 漏失效或误判。
- **跨页多字节/对存原子性**：
  - `xlt_mmu_slow_ld/st` 遇到跨页访问（`size <= 8` 最多跨 2 页）时，**先连续 `translate()` 校验首尾两页权限**，任一页失败立刻记录该页首故障地址（`va` 或次页起始地址 `(va & ~0xfff) + 0x1000`）并返回 `faulted=1`，确认两页均合法后再执行读写——避免出现写坏第一页才在第二页 fault。
  - 对于 `LDP`（`lift.cpp:2647-2657`），两个 `emitLoad` 都在 `write(0)/write(1)` 和 `writeback` 之前完成，第二半页故障时寄存器与基址均未污染。
  - 对于 `STP`/16B `STR Q`/`ST1..4` 跨页写：AArch64 允许跨页非原子多存部分写入；若需 100% 复现 TCG 的全有/全无行为，可在首字节写前对尾字节页做一次 `probe`（仅跨页时触发，成本几乎为零）。
- **无 `TLBI` 权限升级兼容**：
  - 若 OS 将某页从 RO 升级为 RW 且省略 `TLBI`，旧 SoftTLB 的 `tag_w == kTlbInvalidTag` 会使写操作落入 `xlt_mmu_slow_st`。慢路径必须以 **`allow_tlb = false` 强制重走页表**，若新 PTE 已允许写则刷新 SoftTLB 并完成写入，不误报 Permission Fault。

### 2.4 TLB 与 Code Cache 失效钩子（TLBI / DSB / ISB / IC / MSR）

| 指令/事件 | `lift.cpp` 行为（MMU 模式） | SoftTLB 动作 | P2 TLB 动作 | Code Cache 动作 | 是否结束当前块 |
|---|---|---|---|---|---|
| `MSR SCTLR_EL1` | 调 `xlt_sysreg_write` | 清 3 张表 + 更新 `active` | `invalidate_tlb()` | `mmu_mode` 变化自动隔离；`WXN`/M 变清 L1 `dc` | **是** (`emitExit(pc+4)`) |
| `MSR TTBR0_EL1` | 调 `xlt_sysreg_write` | 清低 VA 表项（MVP 清 3 表） | `invalidate_tlb()` | I-TLB 重 walk 验 `pa`，自动隔离新映射 | **是** |
| `MSR TTBR1_EL1` | 调 `xlt_sysreg_write` | 清高 VA 表项（MVP 清 3 表） | `invalidate_tlb()` | 同上 | **是** |
| `MSR TCR_EL1` / `MAIR_EL1` | 调 `xlt_sysreg_write` | 清 3 表 | `invalidate_tlb()` | 同上 | **是** |
| `MSR PAN`（imm 或 reg） | 调 `xlt_pstate_write` / `xlt_sysreg_write` | **O(1) 切 `active` 指针**（零清空） | 无需清空 | `mmu_mode` 变化自动切换视图 | **是** |
| `MSR DAIFClr` / `DAIF` / `SPSel` | 调 `xlt_pstate_write` / `xlt_sysreg_write` | 无 | 无 | 无（`DAIFClr` 退出以便立即响应 pending IRQ） | **是** |
| `TLBI *` | 调 `xlt_tlbi(raw, reg_val)`（不再是 no-op！） | MVP：全清 3 表；完整版：按 `VAE1`/`VALE1` 单槽清除 | `invalidate_tlb()` 或单槽清 | 清 I-TLB（重 walk 后若 `pa` 相同则复用机器码！） | **是** |
| `IC IALLU` / `IC IVAU` | 调 `xlt_ic_invalidate(raw, reg_val)` | 无 | 无 | **`code_epoch++` + 清 L1 `dc`**（必须废除旧机器码） | **是** |
| `DC ZVA` (`0xd50b7420`) | **补齐实现**：64B 对齐，发射 8×8B `emitStore`（或 `xlt_mmu_dc_zva`） | 正常走写检查/fault | — | 若写入代码页，遵循 Arm 模型由 guest 发 `IC` 失效 | 否（fault 时退） |
| 其他 `DC *` (`CIVAC`/`CVAU`等) | no-op（保留） | 无 | 无 | 无 | 否（避免打断 XNULOADER 的 `dc civac` 循环！） |
| `DSB` / `DMB` | 单核 no-op（SMP 时发 host `fence`） | 无（`TLBI` 已即时生效） | 无 | 无 | 否（避免高频切块） |
| `ISB` | 上下文同步点 | 无 | 无 | 无 | **是** (`emitExit(pc+4)`) |

> **关键性能点**：`reports/xlt-p24-kernel-sampling.md:60-68` 显示 XNULOADER 的头号热点就是 `dc civac` 4 指令循环。其他 `DC` 保持 no-op 不切块、仅对 `DC ZVA` 执行 64B 清零存储，能直接把该段提速 50× 以上！

### 2.5 跨页块切分（Single-Page Region Rule）

在 MMU 模式下，将 `translate_region()` 收紧为 **严格单 4 KiB 页区域**：

1. **页界常量**：`page_base = entry_pc & ~0xfffULL`，`page_end = page_base + 0x1000ULL`。
2. **入口单次校验**：调用 `translate_region` 前，dispatcher 已用 I-TLB 完成 `translate(entry_pc, false, true, &entry_pa, &fsc)`。因此整个页 `[page_base, page_end)` 的映射 `pa_page = entry_pa & ~0xfffULL` 和执行权限 `exec_ok` 在本页内全部成立。
3. **页内极速取指**：若 `pa_page` 在 RAM 窗口内，区域内每条指令 `p ∈ [page_base, page_end)` 直接 `memcpy(&word, ram + (pa_page - ram_base) + (p & 0xfff), 4)`，零重复 walk、零误触发取指异常；非 RAM（如 pflash）则 `read_phys(pa_page | (p & 0xfff), 4)`。
4. **顺序越页切分**：`lift()` 后执行 `p += 4`；若 `!ended && p >= page_end`，立即 `emitExit(r, c64(r, p))` 并结束该基本块。
5. **分支越页切分**：将 `lift.cpp:770-820` 的 `ensureBB(r, target)` 改为 `resolveBranchTarget(r, target)`：
   - 若 `(target & ~0xfffULL) == page_base` 且累计指令数 `< kMaxRegionInsns`（建议 128）且基本块数 `< kMaxRegionBBs`（建议 32）：归入内部 `ensureBB(r, target)`；
   - 否则（跨页或超预算）：生成一个微型出口块 `emitExit(r, c64(r, target))`，绝不提前取指未映射/XN 目标页！
6. **回边预算（防单块死循环饿死 IRQ）**：
   - 若 `target <= pc`（页内向后分支），在局部 `alloca` 计数器 `loop_budget` 递减；每 4096 次回边 `emitExit(r, c64(r, target))` 回 dispatcher 轮询一次 timer/IRQ 与 `max_instructions`。非循环代码零开销，热循环开销 < 0.5%。

### 2.6 Fault 到 P2 的精确交接（`ELR`/`ESR`/`FAR`/`PSTATE`）与 P2 单步回退

定义统一交接结构（挂在 `P2Engine::Impl` 内，并通过 `CpuRegs` 或 `LibXlt` 访问）：

```cpp
enum class JitExitReason : uint8_t {
    kNormal      = 0,  // 正常块出口（分支/越页/SysReg/ISB/预算耗尽）
    kSyncFault   = 1,  // Data Abort / Alignment Fault / SVC / BRK / Undef
    kStepInP2    = 2,  // 回退 P2 精确单步 1 条指令（AT / ERET / WFI / WFE / 未 lift 指令）
};

struct PendingFault {
    JitExitReason reason = JitExitReason::kNormal;
    uint32_t      ec     = 0;     // 0x24/0x25 Data Abort, 0x00 Undef, 0x15 SVC, 0x3c BRK
    uint32_t      iss    = 0;     // (WnR<<6)|FSC 或 imm16
    uint64_t      elr    = 0;     // 精确故障指令 PC（或 SVC/BRK 的 pc+4）
    uint64_t      far    = 0;     // 故障 VA
    bool          set_far = false;
};
```

**精确交接时序（以 Data Abort 为例）**：
1. 块内指令 `pc = P` 执行 `emitLoad`/`emitStore`，SoftTLB miss → 调用 `xlt_mmu_slow_ld/st(va, size, P, ...)`。
2. 慢路径 walk 失败（Translation/AF/Permission fault）→ **不调用 `take_exception()`**，仅填写 `PendingFault{kSyncFault, ec=(el0?0x24:0x25), iss=(w?0x40:0)|(fsc&0x3f), elr=P, far=fault_va, set_far=true}`，返回 `1`。
3. JIT IR 检测到返回值非 0，跳转到 `r.exit_bb` 并返回 `P`。
4. `r.exit_bb`（`finalizeRegion`）把 `a_x[i]`、`a_vlo/hi[i]`、`a_sp`、`a_nz` 全部刷回 `CpuRegs`——此时 `CpuRegs` 与故障指令 `P` **开始执行前**的架构状态 100% 严格一致（`write(dest)` 与 `writeback` 均在 `emitLoad`/`emitStore` 之后，尚未执行）。
5. `LibXlt::run()` 收到块返回后立即检查 `p2->exit_reason()`：
   - 若为 `kSyncFault`：调用 `p2->commit_pending_fault()` → 调用现有权威实现 `take_exception(ec, iss, elr, far, set_far)`：
     - `save_active_sp()` 读到的是刚刷回的精确 `regs->sp`；
     - `spsr = pack_spsr()` 读到的是刚刷回的精确 `regs->nzcv` 与当前 `pstate`；
     - 设置 `elr`、`esr`、`far`；
     - 更新 `pstate`（切 EL1h、屏蔽 DAIF、清 IL、按 `SCTLR_EL1.SPAN` 设置 `PAN`）并 **同步更新 `JitTlbState::active`**；
     - `load_active_sp()` 切换 `regs->sp = sp_el1`；
     - `regs->pc = (vbar & ~0x7ffULL) + offset`（EL0→+0x400, EL1h→+0x200, EL1t→+0x000）；
     - 清除本地 exclusive monitor（`xlt_excl_clrex()`）；
     - 同步设置 `in_exception = true`，下一轮直接从异常向量继续执行。
   - 若为 `kStepInP2`：调用 `p2->step_one(error)`，在 P2 解释器中执行当前 `regs->pc` 处的 **1 条指令**（覆盖 `AT`、`ERET`、`WFI`/`WFE`、罕见 `MSR`/`MRS`、以及未来尚未在 JIT 实现的新 SIMD 指令），执行完同步更新 `JitTlbState::active` 后自动回到主调度循环，无缝重入 JIT！

**统一收益**：
- `emitAlignFaultCheck`（`lift.cpp:652-665`）改为填写 `PendingFault{DFSC=0x21}` + `emitExit(pc)`，替换 noreturn `xlt_lse_align_fault`。
- `Opcode::kSvc` / `Opcode::kBrk` / `insn.undefined_encoding` 改为填写对应 `PendingFault`（`EC=0x15/0x3c/0x00`）+ `emitExit`，不再 `xlt_unsupported`。
- `Opcode::kAt` / `Opcode::kEret` / `Opcode::kWfi` / `Opcode::kWfe` 改为 `kStepInP2` + `emitExit(pc)`，零重复代码、100% 复用 P2 经验证的语义！
- `regs->pc` 处若发生 **Instruction Abort**（I-TLB walk 失败），在进入块前由 dispatcher 直接调用 `p2->deliver_fault(true, pc, pc, false, fsc)`，无需进入 JIT。

---

## 3. 何时可以安全地 JIT 高 VA（TTBR1）代码？

**核心结论**：高 VA（TTBR1，`0xffff...`）与低 VA（TTBR0）在 SoftTLB + 单页切分模型下**完全对称**。只要满足以下 5 项不变式，**从内核入口 `__start`（`0xfffffff00745d4a8`）开始就可以安全全速 JIT TTBR1 代码**：

1. **移除低地址白名单限制（`libxlt.cpp:39-46`）**：
   - `executable_pc()` 仅在 `mmu == false`（flat 模式）生效。
   - `mmu == true` 时，PC 合法性完全由 I-TLB / `translate(pc, false, true, &pa, &fsc)` 判定（校验 `T1SZ` 规范高位、`AF`、`PXN/UXN`、以及 EL1 不可执行 `AP_USER && !AP_RO`），且先检查 `(pc & 3) == 0`（不对齐交 P2 触发 PC alignment fault `EC=0x22`）。
2. **严格的块边界与特权状态同步**：
   - 任何可能改变翻译体制（`SCTLR`/`TTBR0`/`TTBR1`/`TCR`/`MAIR`）、权限视图（`PAN`/`ERET`/`SVC`）、栈组（`SPSel`/`SP_EL0`/`SP_EL1`）、中断屏蔽（`DAIFClr`/`DAIF`）或指令流（`TLBI`/`IC`/`ISB`）的指令**必须作为块尾**结束当前 region。
   - 当 `PSTATE.IL == 1`（非法 `ERET` 后的状态）时，dispatcher 强制走 P2 1 步以触发 `EC=0x0e`，不进 JIT。
   - **关于 `in_exception` 与向量表**：在向量表内（`in_exception == true`）代码同样可以安全 JIT，只要把 `gic_active` 从 `P2Engine::Impl::enabled()` 中解耦，且在 `LibXlt::run()` 的块边界做与 `p2.cpp:1827-1832` 等价的 `timer_update()` + `if ((pstate & 0x80) == 0 && !in_exception && gic_irq_pending(&irq)) take_irq(irq)`（并在 `ERET` 回退 P2 单步时清 `in_exception`）。
3. **`SCTLR_EL1.M` 切换（0→1 与 1→0）**：
   - `MSR SCTLR_EL1` 立即调用 `xlt_sysreg_write`（清空 3 张 SoftTLB 表 + `p2->invalidate_tlb()` + 更新 `active`）并 `emitExit(pc + 4)`。
   - Dispatcher 下一轮观察到 `mmu_mode` 切换（`kMmuFlat ↔ kMmuEl1Pan*`），直接按新 `mmu_mode` 查/建 Code Cache，确保紧随 `MSR SCTLR_EL1` 后的 `ISB` 和 `BR x9`（从低 VA trampoline 跳向 `0xfffffff00745d4a8`）全程在正确模式下执行。
4. **页表更新与自修改代码失效**：
   - **Code Cache 键**：`(va_pc, pa_pc, mmu_mode, code_epoch)`。
   - **页表改映射（VA→PA 变更）**：`TLBI` 清 SoftTLB/I-TLB → 下次入口 walk 得到新 `pa_pc'` → Code Cache 自动 miss 并翻译新物理页；若其他页修改未动当前代码页，重 walk 命中原 `pa_pc`，旧机器码免重编译直接复用。
   - **缺页首次填充（Invalid→Valid，无 `TLBI`）**：SoftTLB 永不缓存无效项，天然安全。
   - **权限升级（RO→RW，无 `TLBI`）**：慢路径写权限 miss 时强制 `allow_tlb = false` 重走页表，天然安全。
   - **原地代码修改（EDK2 驱动加载、XNULOADER 拷贝内核、dyld 写可执行页）**：guest 执行 `IC IALLU`/`IC IVAU` 触发 `code_epoch++` + 清空 L1 `dc`，旧机器码彻底作废。
   - **极少数无 `IC` 的页表自修改风险**：AArch64 架构规范强制写代码后必须 `DC CVAU; DSB; IC; DSB; ISB`，EDK2 和 XNU 均严格遵守（见 `reports/xlt-p24-loader-flush.md`）。
5. **高 VA 下的完整指令覆盖与逃生阀**：
   - 任何 JIT 尚未 lift 的指令不再 `host_fatal`，而是通过 `kStepInP2` 退回 P2 单步执行（例如未来遇到的新指令或 `AT`），再自动切回 JIT；同时保留 `XLT_P2_FORCE=1` 与 `XLT_JIT_MMU=0` 作为回归定位对照阀。
   - **EL0 分阶段策略**：MVP 可先对 `EL1`（涵盖整个 EDK2 + XNULOADER + XNU 内核态启动）启用 JIT-MMU，将 `EL0`（`mmu_mode == kMmuEl0`）默认走 P2 或通过开关启用；验证 `el0` / `launchd` 后在完整版全面放开 `EL0`（此时已具备独立的 `tables[2]`，放开成本极低）。

---

## 4. 风险评估、工作量估计（MVP vs 完整版）与验证方案

### 4.1 主要技术风险与缓解措施

| 编号 | 风险 | 严重度 | 根因说明 | 缓解措施 |
|---|---|---|---|---|
| **R1** | **LLVM `O2` 冷块编译时间爆炸** | 高 | 当前 `jit.cpp:53` 默认 `O2`；EDK2+XNU 启动涉及 10k–30k 个唯一 4 KiB 块，其中大量只执行 1–5 次，每块跑 O2（~1–3 ms）会消耗 20–60 s 编译时间 | MVP 实测并默认 MMU-JIT 用 `XLT_OPT=1`（或 `O0` 对比）；完整版加 **热点阈值分层**（前 N=16 次走带解码缓存的 P2，达标再 JIT） |
| **R2** | **ORC JIT 内存无界增长 & 符号冲突** | 高 | `jit.cpp:217` 固定符号名 `"g"+pc`，且从不释放模块；反复 `IC`/`code_epoch++` 会撞名或 OOM | 采用唯一符号名 `g<pc>_<serial>`；按 `code_epoch` 绑定 LLVM ORC `ResourceTracker`，旧 epoch 模块批量 `remove()` 回收 |
| **R3** | **异常交接寄存器/SP/NZCV 漂移** | 高 | 块内直接调 `deliver_fault` 会绕过 `exit_bb`，导致 `SPSR.NZCV` 与 `SP` 过时 | 严格执行“慢路径只填 `PendingFault` → 经 `exit_bb` 刷回 `CpuRegs` → dispatcher 提交 `take_exception()`”单向协议 |
| **R4** | **同页死循环饿死 Timer IRQ** | 中 | 区域内向后分支若不退出，`LibXlt::run()` 无法轮询 GIC/timer（EDK2 DXE 曾因时钟停滞卡 BDS） | 向后分支（`target <= pc`）插入回边预算（4096 次强制退出）；`WFI`/`WFE` 走 P2 单步保持 bounded yield |
| **R5** | **遗漏 `DC ZVA` 或隐式访存点** | 中 | `lift.cpp:756` 吞掉 `DC ZVA`；`emitAlignFaultCheck` 直接 fatal；`LDXR`/`STXR` 传 VA | 审计全部 `emitLoad`/`emitStore`/`kDc`/`kTlbi`/`kIc`/`kAt`/`kEret` 汇合点；`DC ZVA` 补齐；Exclusive monitor 全面 PA 化 |
| **R6** | **`PAN`/`EL` 切换后误用旧权限** | 中 | SoftTLB 预计算权限；若忘记切表会导致 EL1 误读用户页或误报 fault | 3 表 `mmu_idx` 视图，`pstate` 任何修改（`MSR PAN`、`take_exception`、`take_irq`、`eret`）统一调 `sync_active_tlb()` |
| **R7** | **跨页 `STP`/`ST1..4` 半写差异** | 低 | 第二半页 fault 时第一半页已落盘 | 慢路径对单次 `<=8B` 跨页先验两页再写；跨页 pair/vector 可选 probe 尾页或回退 P2 单步 |
| **R8** | **多核（SMP）全局静态状态冲突** | 中（P3+） | 现有 `g_engine`/`g_host`/`static dc[]` 均为全局单例 | 本次新增的 `JitTlbState`、`PendingFault`、Code Cache 全部挂在 `LibXlt::Impl` / `CpuRegs` 上，零新增全局静态变量 |

### 4.2 最小可用版本（MVP）vs 完整版工作量与预期收益

| 维度 | MVP（先打通速度墙，解救 P2.5） | 完整版（对标/逼近 TCG，支撑 12G 主屏） |
|---|---|---|
| **目标范围** | EL1（TTBR0 + TTBR1）全量 JIT-MMU；EL0 可选先走 P2 或同开；单核先验证 | EL1 + EL0 全量 JIT-MMU；热点分层 + 精细 TLBI + 块链优化 + ORC 内存回收 + SMP-ready |
| **SoftTLB** | 3 表 × 2048 项（`tag_r`/`tag_w`/`addend`/`pa_page`），Inline 快路径 + `slow_ld/st`；`TLBI` 全清 3 表 | 增加 `TLBI VAE1/VALE1` 按 VA 单槽失效 + ASID 感知（减少 XNU 进程切换清表） |
| **Code Cache & ORC** | L1 `dc[16384]` + L2 `unordered_map` 按 `(va, pa, mmu_mode, code_epoch)`；唯一符号名；默认 `XLT_OPT=1` | 增加 ORC `ResourceTracker` 分代回收；增加热点分层（P2 解码缓存 16 次 → LLVM O1/O2）；页内直接块链（chaining）减少 dispatcher 往返 |
| **特殊指令与异常** | `PendingFault` 精确交接 + `kStepInP2` 单步回退（`AT`/`ERET`/`WFI`/`WFE`/未 lift 指令）+ `DC ZVA` + `IC` 失效 + 回边 IRQ 预算 | 全量覆盖常见 `ERET`/向量入口快路径（可选） |
| **涉及文件** | `xlt.h`, `p2.h`, `p2.cpp`, `lift.h`, `lift.cpp`, `jit.h`, `jit.cpp`, `libxlt.h`, `libxlt.cpp` | 同左 + `exclusive.{h,cpp}` + 新增单测 |
| **代码量估计** | **~600–850 LOC** | 额外 **~600–900 LOC**（累计 ~1200–1750 LOC） |
| **研发周期估计** | 4 个独立子任务，约 **2–3 天**（含全套验证） | 额外 3 个子任务，约 **3–5 天** |
| **预期吞吐** | **15–40 MIPS**（相对 P2 提速 **20×–50×**） | **40–100+ MIPS**（相对 P2 提速 **50×–130×**） |
| **7G `vm_page_bootstrap` 预期** | **~30–80 s**（基线 1375 s，相对 TCG 8.98 s 约 **3–9×**） | **~15–30 s**（相对 TCG 约 **1.5–3×**） |
| **12G 主屏预期** | 首次进入单跑可行区间（~30–60 min） | 压进 **15–25 min** 单跑预算内 |

### 4.3 验证方法与门禁标准

验证坚持 **“先单元测试 → 再 TCG Oracle 字节级比对 → 再 P2-force 同源差分 → 最后 7G/12G 实测倍率”** 的四层漏斗：

1. **L1 — 新增引擎单元测试（`make -C xlt test`）**：
   - 新增 `xlt/tests/jit_mmu_test.cpp`，逐项覆盖：
     - 4 KiB 页 & L2 块映射的 SoftTLB 命中/未命中与回填；
     - 跨页 2/4/8B 非对齐 load/store（含第二页未映射时寄存器与首字节零污染检查）；
     - RO 页写触发 Data Abort，校验 `ELR_EL1`（精确到故障指令 PC）、`ESR_EL1`（EC=0x25, WnR=1, DFSC=0x0f）、`FAR_EL1`、`SPSR_EL1.NZCV`、`SP_EL1`；
     - `PAN` 0↔1 切换下对 `AP_USER` 页的拒绝与放行；
     - 无 `TLBI` 的 RO→RW 权限升级慢路径重 walk；
     - `TLBI` 重映射同一 VA 到新 PA、`IC IALLU` 自修改代码失效；
     - `DC ZVA` 64B 清零与越界 fault；
     - LSE/exclusive 对齐故障（DFSC 0x21）精确交接 + 高/低 VA 别名 exclusive monitor 失效；
     - 页内向后死循环下的 timer IRQ 抢占。
2. **L2 — TCG Oracle Fixture 字节级 parity**：
   - **`mmu16k.elf`**（核心 TTBR1 门禁）：与 TCG 字节一致（470 B，sha256 `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`），直接验证 TTBR1 4 KiB 高 VA、跨页调用、32 MiB L2 block、以及 L3 未映射故障（`ESR 0x96000007`, `FAR 0xFFFFFFF007480000`）。
   - **`atpar.elf`**：在开启 JIT-MMU 时与 TCG 字节一致，验证 `AT S1E1R/W` 回退 P2 单步后 `PAR_EL1` 无回归（消除 t151 的 rc 70 trap）。
   - **P1/P2 全套套件**：`xlt/qemu/p2/run.sh`（5 项：259/19/419/316/26 B）、`mmu/neg`、`el2trap`、`irq`、`exc`、`vec2/3/4/5`、`sbfiz`、`smp`。
3. **L3 — 同源差分（`XLT_P2_FORCE=1` vs `XLT_JIT_MMU=1`）**：
   - 在上述所有 fixture 上验证 `XLT_JIT_MMU=1` 与 `XLT_P2_FORCE=1` 输出 100% 字节一致，同时采样确认 JIT 指令占比 > 98%（杜绝“看似通过实则偷偷退回 P2”的假绿）。
4. **L4 — 7G 启动倍率与诊断指标（`xlt/qemu/p2/bench.sh`）**：
   - 对比 `reports/xlt-p25-baseline.md` 基线：
     - 串口前 26,628 B 必须与 TCG 冻结前缀（sha256 `cf8a777b...`）字节一致；
     - 记录各里程碑墙钟时间与相对 TCG 倍率：`== XNULOADER v3 ==`（基线 535.33 s / 73×）、`jumping to f745d4a8`（690.40 s / 91×）、`Darwin Kernel Version`（1104.55 s / 127×）、`vm_page_bootstrap`（1375.45 s / 153×）；
     - 输出并核对统计计数器：SoftTLB 命中率（目标 > 98%）、P2 单步回退比例（目标 < 2%）、总编译时间 `translate_ns + opt_jit_ns` 占比（据此决定是否立刻推进热点分层）。

---

## 5. 给 Captain 的实施顺序建议

建议将 P3 拆成 **5 个小粒度、每步可独立过测的阶段**，先通过环境变量 `XLT_JIT_MMU=1` 灰度开发（默认保持 P2 不破坏当前 P2.5 主线工作），待 L1–L4 全部变绿后再切换为默认：

1. **Step 1 — P3.1 精确交接与安全网（低风险，可先合入）**
   - 在 `P2Engine` 与 `LibXlt` 落地 `PendingFault`、`commit_pending_fault()`、`step_one()`，在 `lift.cpp` 补齐 `DC ZVA`、把 `kAt`/`kEret`/`kWfi`/`kWfe`/`kSvc`/`kBrk`/`undefined_encoding`/`emitAlignFaultCheck` 接入精确退出或 P2 单步回退；在 `jit.cpp` 补唯一符号名。
   - **验证**：`make -C xlt test` + P1/P2 全套无回归（此时仍默认 P2，零风险）。
2. **Step 2 — P3.2 单页切分 + Code Cache 重构 + 块边界 IRQ 轮询**
   - `translate_region()` 支持 `mmu` 模式的单 4 KiB 页切分、页内 `pa_page` 取指、向后回边预算；`LibXlt::run()` 改为 `(va, pa, mmu_mode, code_epoch)` 块缓存，移除 MMU 模式下的 `executable_pc()` 限制，加入块边界 `timer_update()`/`gic_irq_pending()` 检查，解耦 `gic_active` 强制 P2；补 `kTlbi`/`kIc`/`kIsb` 钩子。
   - **验证**：可先挂纯慢路径 helper 跑通 `mmu16k.elf` 和 `atpar.elf`（验证语义 100% 正确，彻底解耦“语义正确性”与“SoftTLB 优化”）。
3. **Step 3 — P3.3 Inline SoftTLB 快路径（核心提速）**
   - 落地 3 表 `JitTlbState`（`El1Pan0`/`El1Pan1`/`El0`）、`emitLoad`/`emitStore` 内联 IR 快路径与无分支跨页折叠、`xlt_mmu_slow_ld/st` 回填与权限升级重 walk、Exclusive monitor PA 化；落地 `jit_mmu_test.cpp`。
   - **验证**：L1 + L2（`mmu16k`/`atpar`/P2 套件）+ L3 差分 + **L4 7G 启动倍率首测**（对比 `XLT_OPT=0/1/2` 编译占比）。
4. **Step 4 — P3.4 默认开启与编译/内存治理**
   - 依据 Step 3 的 `opt_jit_ns` 实测结果：若编译占比 > 25%，加 **Tier-0 P2 解码缓存 + 热点阈值（N=16）**；同步补 LLVM ORC `ResourceTracker` 分代回收与按 VA 精细 `TLBI`（`VAE1`/`VALE1`）。
   - 将 `XLT_JIT_MMU` 切为默认开启（保留 `XLT_P2_FORCE=1`），跑通 7G 与 12G 启动基准，正式反哺 P2.5 主屏 parity。
5. **Step 5 — P3.5（按需扩展）EL0 全放开与块链/SMP 对齐**
   - 放开 `kMmuEl0` 进 JIT 加速用户态（`launchd`/`SpringBoard`）；按 profiler 热点决定是否做页内直接块链（chaining）。

**并发协作提醒**：Step 1–3 与当前 P2.5 缺失 SIMD/内核 bug 修复（如 code2 在 `decode.cpp`/`lift.cpp`/`p2.cpp` 的指令补齐）在 `lift.cpp`/`p2.cpp` 上存在代码接触面，建议先等 code2 手头的 SIMD 小改动合入后再开 P3.1 分支/任务，或严格按函数边界划分（code2 改 `execute/lift` 算术向量 case，P3 改访存/区域/调度框架）。
