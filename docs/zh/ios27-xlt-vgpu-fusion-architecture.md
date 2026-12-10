# iOS 27 × `QEMUAppleSilicon` × `reims-vgpu` × `metal2vulkan` × `xlt` 融合工程架构文档

| 项 | 值 |
|---|---|
| 版本 | v1.1（2026-12-10 定稿） |
| 作者 | lshan99q |
| 状态 | 设计基线：挂载点、上游版本、接口边界已对齐，可以进入 M0 |
| 目标宿主 | Linux x86-64（首发主平台，NVIDIA / AMD Vulkan GPU）；Windows x86-64 仅在 ABI 上预留 |
| 目标客机 | iOS 27.0.1（`iPhone17,3`）/ iOS 27.1（`iPhone19,4`）原版固件，由用户本地经 `vphone-linux` 下载并还原，仓库零苹果资产 |
| 战略定位 | 复用 `vresearch101` 整机设备模型与 Vulkan GPU 图形栈，用自研 `xlt` 动态二进制翻译引擎替换 QEMU TCG，突破单核串行与重负载性能天花板 |

**怎样读这份文档**：每个关键结论都标了来源。`【实测】` 指 `reports/` 里有可复现的测量；`【上游代码】` 指本机对 `qemu-vphone` / `reims-vgpu` / `metal2vulkan` / `vphone-linux` 源码的核对；`【设计】` 指本文做出的工程决策；`【待验】` 指尚未有实验证据、必须在 M0/M1 证伪的假设。上游版本锚点见 §2.2，证据索引见附录 B。

---

## 0. 执行摘要

- **结论一：融合点只有一个，就是 QEMU 的标准 accelerator 接口。**【上游代码】`AccelOpsClass`（`include/accel/accel-cpu-ops.h:29`）把“每 vCPU 一个执行线程、CPU 复位、中断注入、同步点”全部收口；`create_vcpu_thread` 与 `handle_interrupt` 是**必填**回调。xlt 挂在这里即可复用 `vresearch101` 的 GIC、SEP、`apple-gfx`、USB、vsock、NVRAM，不需要新机器，也不允许改 `hw/vmapple/vresearch101.c` 的启动顺序。
- **结论二：GPU 栈一行不用改。**【上游代码】`apple-gfx` 在 realize 时把“当前所有 file-backed 共享 RAM”的 host 指针和 fd 交给 `reims-vgpu`，`metal2vulkan` 再把 Metal 翻译成 Vulkan 1.3。xlt 只是同一份 guest RAM 的另一个读者，**不参与任何内存布局与回调**。这条边界一旦破坏，黑屏会以“xlt 的 bug”形式出现，实际根因却在 GPU 侧。
- **结论三：iOS 27 的硬前提先于性能。**【上游代码】`vresearch101` 的客机按 **16 KiB 页**运行（`VPHONE_TARGET_PAGE_BITS=14` → `TARGET_PAGE_BITS=14`，见 `system/vl.c:2175`），启动链依赖 **GXF/SPRR**（SPTM/TXM）、**PAC**、**CSSC**、**LSE**；这些语义在 `qemu-vphone` 的 TCG 里都有实现，xlt 必须逐项对齐，而不是“先跑起来再补”。
- **结论四：性能收益有明确顺序。**【实测】TCG 的税主要在寄存器写回（23%）、SoftTLB（17%）、TB 调度（16%），平均 TB 只有 4.6 条指令；xlt 已有 bare-metal 10.1×、`mmu16k` 编译 9.37× 的底子。融合后的第一波收益来自**寄存器常驻 + 跨分支超级块**，其次才是选择性 `TLBI`、异步编译、`pack.bin`，密码学直通放在最后。
- **结论五：门禁是结论的一部分。**【设计】未通过 G2（≥2/3 次进主屏、Settings/Safari、0 engine trap）不许谈性能；未通过 G3（同机同负载 5 项指标全胜 TCG）不许对外宣称“超越 TCG”；未通过 G4（4–8 vCPU 30 分钟压测）不许发布 SMP。
- **本文明确不做**：不重写 SEP 固件；不实现第二个 accelerator；不把 TCG 与 xlt 放进同一个虚拟机进程（机级只能有一个 accelerator）；不提供、不下载、不入库任何苹果二进制。

一句话：**把 vresearch101 的执行引擎从 TCG 换成 xlt，其余全部复用；先语义等价，再性能反超。**

---

## 1. 总体架构与核心决策

### 1.1 系统分层架构

```mermaid
flowchart TD
    Guest["iOS 27 Guest<br/>AVPBooter → iBoot → SPTM/TXM → XNU + sepOS → SpringBoard / Apps"]
    Machine["qemu-vphone<br/>-M vresearch101（QEMU 10.2.2 hybrid）"]

    subgraph CPU["CPU 执行层（核心差异化）"]
        AP["AP 主核 apple-gxf × 1..8 vCPU"]
        XLT["-accel xlt：AccelOpsClass + 每 vCPU 宿主线程"]
        T0["xlt P2 解释层（冷块 / 异常边界 / SEP）"]
        JIT["xlt LLVM 18 JIT（T1 模板 → T2 优化）+ 内联 SoftTLB"]
        Helper["QEMU C helper（cpregs / GIC / 异常注入）"]
        SEP["SEP 核（同一 accel 的第 N+1 个 CPU）"]
        AP --> XLT --> T0
        XLT --> JIT
        XLT -.-> Helper
        SEP --> XLT
    end

    subgraph GPU["GPU 渲染层（零改动复用）"]
        AGFX["apple-gfx（PGDevice MMIO）"]
        REIMS["reims-vgpu（libreims_vgpu.a 静态链接）"]
        M2V["metal2vulkan（AIR → SPIR-V + Metal runtime）"]
        VK["宿主 Vulkan 1.3 驱动 + SDL3 窗口"]
        AGFX --> REIMS --> M2V --> VK
    end

    subgraph IO["内存与外设层"]
        MEM["共享客机 RAM：memory-backend-file / memfd，share=on"]
        DEV["USB 触控/键盘 · virtio-vsock(vphoned) · virtio-sound · NVRAM · 虚拟电池"]
    end

    Oracle["独立进程差分对照：同一 payload 跑 qemu-vphone TCG<br/>逐块比对 PC / 寄存器 / 内存哈希（不是同一 VM 内混跑）"]

    Guest --> Machine
    Machine --> CPU
    Machine --> GPU
    Machine --> IO
    CPU -. 对照 .-> Oracle
    GPU --> MEM
    XLT --> MEM
```

### 1.2 六条不可动摇的架构铁律

1. **唯一挂载点**：`-M vresearch101 -accel xlt`。彻底放弃 `-M xlt` 精简机器；不新建 machine，不改 `hw/vmapple/vresearch101.c` 的启动顺序与内存布局。`xlt` 只以 QEMU 标准 `AccelClass`/`AccelOpsClass` 存在。
2. **一台机器只有一个 accelerator**：`vresearch101` 的 SEP 是同一 machine 里的第 `smp.cpus` 个 `ARMCPU`（`cpu_index = ms->smp.cpus`，`maxcpus = smp+1`），它没有独立的 `-accel`。因此 SEP 也必须由 xlt accel 执行（初期 P2 解释层，足够快即可）；**“AP 用 xlt、SEP 用 TCG”在 QEMU 里不存在**，所谓 Hybrid 只能发生在 xlt 内部（T0/T1/T2/QEMU helper），或表现为“两份 QEMU 进程的差分对照”。
3. **CPU 语义以 QEMU 10.2 为唯一事实源**：`CPUARMState`、`ARMCPRegInfo`、GIC/定时器/异常注入都走 QEMU；xlt 不复制第二套系统寄存器语义。能调 QEMU C 函数的走 QEMU；不能调的（依赖 `GETPC` 的 helper）在 xlt 内实现，但必须过差分 oracle。
4. **GPU 内存零改动**：`apple-gfx` 对 Linux 的要求是“guest RAM 必须是 file-backed、share=on、`qemu_ram_pagesize == host page size` 的映射”（`hw/display/apple-gfx.c` 的 `apple_gfx_new_memory_ranges`）。xlt 只在同一 `RAMBlock` 的 host VA 上读写；不新增映射、不改 `RvgMemoryMap`、不碰 `reims_vgpu` 的 fd。
5. **零苹果资产、零冒充校验**：固件、`Disk.img`、`dyld_shared_cache`、字体全部由用户本地从苹果公开 CDN 获取；仓库只提交脚本与文档。任何“让客机通过 Apple 服务器校验”的代码不进入本工程。
6. **性能优化不得改变可观察语义**：任何内联、快路径、超级块、缓存，先过 oracle 再上性能门禁。顺序是“先对后快”，不是“跑分高就算对”。

### 1.3 与现有 iosvm 路线的边界

| 维度 | 现有 iosvm（`main` / `feat/xlt-translator`） | 本融合工程 |
|---|---|---|
| 客机 | iOS 16.5 用户态（Darwin 16.5），自编 XNU + 自写驱动（HakiOS） | iOS 27 原版固件（AVPBooter/iBoot/SPTM/TXM/XNU/sepOS），**不可替换内核** |
| 机器 | `-M virt` / 自建 `-M xlt`（QEMU 8.2.2） | `-M vresearch101`（QEMU 10.2.2 hybrid） |
| CPU 加速 | TCG，xlt 以 `-M xlt` 验证 | `-accel xlt`：标准 `AccelOpsClass` |
| GPU | HakiOSMetal + metalwire + 宿主 vkbridge（Metal 子集翻译） | `apple-gfx` + `reims-vgpu` + `metal2vulkan`（原版 iOS 图形栈） |
| 内核/驱动 | 自己编译、自己写 | 苹果原版，靠 GXF/SPRR/PAC 语义保真 |
| 可复用 | xlt 引擎、指令级差分器、`tools/ab.py` 方法论、仓库治理与报告规范 | 全部继承 |
| 不可复用 | HakiOS 驱动模型、metalwire 协议、自编内核的符号/ABI | —— |
| 目标 | 证明“Linux 上能跑 iOS 用户态并出桌面” | 证明“原版 iOS 27 能在 xlt 上完整启动，且 CPU 侧快过 TCG” |

**为什么必须分开**：原版 iOS 27 的 SPTM/TXM 与代码签名链不允许替换内核或驱动；`reims-vgpu` 要求客机侧运行 `apple-gfx` 的 PGDevice 驱动。这两条决定了本工程只能“整机复用 + 换 CPU 引擎”，不能把 HakiOS 的任何驱动搬过来。

---

## 2. 组件、拓扑与许可证

### 2.1 仓库拓扑

```text
ios27-fusion/                          # 顶层编排（私有开发仓，不入库任何镜像）
├── qemu-vphone/                       # 子模块：YahiaAngelo/qemu-vphone（QEMU 10.2.2 hybrid）
│   └── accel/xlt/                     #   GPL 胶水：AccelOpsClass、vCPU 线程、内存/系统寄存器桥
├── external/
│   ├── reims-vgpu/                    # 子模块：steelbrain/reims-vgpu（Linux Vulkan）
│   └── metal2vulkan/                  # 子模块：steelbrain/metal2vulkan（AIR → SPIR-V）
├── vphone-linux/                      # 造机/启动/控制（setup/create-vm.sh、run-vphone.sh、vphoned）
├── xlt/                               # 私有引擎（不进 public 仓）：libxlt.a + ABI 头 + 单测
│   ├── src/                           # 解码/翻译/SoftTLB/pack.bin
│   ├── accel-abi/                     # 只放头文件：xlt_accel.h / xlt_cpu.h / xlt_host_ops.h
│   └── tests/                         # 指令级差分、微型 payload、基准
└── tools/                             # ab.py、oracle-diff.py、screen-hash、采集脚本
```

**GPL 边界（重要）**：`accel/xlt/` 是 QEMU 的派生代码，随 QEMU 以 GPL-2.0-or-later 分发；`libxlt.a` 是独立私有库，只通过 `xlt_accel.h` 这层 C ABI 被链接。这样本地研发不受影响，但**一旦对外分发合并后的 `qemu-system-aarch64`，整体即受 GPL 约束**——首发前必须做一次许可证评审（见 §9 R9）。

### 2.2 上游锁定矩阵（2026-12-10）

| 组件 | 上游 / 仓库 | 锁定版本 | 许可证 | 角色 |
|---|---|---|---|---|
| `qemu-vphone` | `YahiaAngelo/qemu-vphone` | `74a7cda`（2026-11-11），`VERSION=qemu-vphone-0.1.0_QEMU-10.2.2_10.1.3_hybrid` | GPL-2.0（含 `COPYING_AGPL-3.0` 的 AGPL 部分） | 整机模型 + TCG 语义 oracle |
| `reims-vgpu` | `steelbrain/reims-vgpu` | `665f778` | `GPL-2.0-or-later OR LGPL-3.0-or-later` | GPU 设备库（静态链接） |
| `metal2vulkan` | `steelbrain/metal2vulkan` | `24496bd` | `GPL-2.0-or-later OR LGPL-3.0-or-later` | AIR → SPIR-V + Metal runtime |
| `vphone-linux` | `YahiaAngelo/vphone-linux` | `5c4e0ec` | MIT | 造机、启动、vphoned 控制 |
| `xlt` | 私有 | `feat/xlt-translator @ 123e0ac` + 本文所需补丁 | 私有（待定） | 执行引擎 |
| 本文档仓 | `lshan99q/iosvm` | `origin/main @ 95d80a2` | MIT（文档） | 架构与实验记录 |

**升级策略**：`qemu-vphone` 每月最多跟一次上游，升级窗口固定在里程碑之间；xlt 的 QEMU 补丁集必须保持可 rebase（目标 ≤ 800 行 diff）。所有版本号写进 `docs/zh/ios27-fusion-versions.md`，禁止“最新版”这种写法。

本文引用的 `docs/xlt-translator.md`、`reports/xlt-*` 与 `xlt/*` 证据当前位于 `feat/xlt-translator` 分支（尚未进入 `main`）；引用时以该分支的 commit 为准，合并进 `main` 后路径不变。

### 2.3 许可证与合规红线

| 组件 | 许可证 | 工程约束 |
|---|---|---|
| `xlt` 引擎 | 私有 | 本地研发/录屏/跑分可自由链接；分发合并二进制前必须解决 GPL，或改为独立进程 + 共享内存协议 |
| `accel/xlt/` 胶水 | GPL-2.0-or-later | 保留 QEMU 版权头；修改点集中、可 upstream 化更好 |
| `qemu-vphone` | GPL-2.0 / 部分 AGPL-3.0 | 不改版权头；不把 AGPL 部分静态链进闭源外围 |
| `reims-vgpu` / `metal2vulkan` | GPL-2.0+ OR LGPL-3.0+ | 保留 SPDX；不混改私有协议 |
| Apple 固件 / IPSW / `Disk.img` | 苹果专有 | **严禁入库、严禁公网分发、严禁云试玩**；本地脚本从苹果公开 CDN 下载 |
| 文档与脚本 | MIT | 与主仓一致 |

### 2.4 分支与子模块策略

- `main`：只放文档、脚本、可公开的实验记录；不放大二进制。
- `feat/ios27-fusion`：集成分支，对应本文 M0–M5；每个里程碑一个 PR。
- `experiment/ios27-*`：一次性实验，结论进 `reports/` 后删除分支或保留只读。
- submodule 固定到 §2.2 的 commit，**禁止跟踪分支**；升级 submodule 必须单独 PR，附 3 次回归结果。
- 多 agent 并行时：每人独立 `git worktree` + 独立 build 目录；不共享 `build/`、不覆盖他人 `reports/`（见 §9 R12）。

---

## 3. 核心工程设计

### 3.1 `xlt` 接入 `qemu-vphone`：五个接口

现有 `xlt/src/libxlt_c.h` 只服务无 `CPUState` 的 `-M xlt`。接入 `vresearch101` 必须完成下面五个接口；它们按依赖顺序排列，M1 只做 I1+I2+I5，I3/I4 在 M2 补齐。

#### I1 执行循环与 vCPU 线程（必填）

`xlt` 注册一个 `AccelClass`（name = `"xlt"`），并在 `AccelOpsClass` 里实现：

- `create_vcpu_thread(CPUState *cpu)`：**必须非空**。每个 CPU（含 SEP）创建一个宿主线程，线程函数照抄 `accel/tcg/tcg-accel-ops-mttcg.c:64 mttcg_cpu_thread_fn` 的生命周期：

```c
rcu_register_thread();
bql_lock();
qemu_thread_get_self(cpu->thread);
cpu->thread_id = qemu_get_thread_id();
cpu->neg.can_do_io = true;
current_cpu = cpu;
cpu_thread_signal_created(cpu);
qemu_guest_random_seed_thread_part2(cpu->random_seed);
do {
    qemu_process_cpu_events(cpu);
    if (cpu_can_run(cpu)) {
        bql_unlock();
        r = xlt_cpu_exec(cpu);      /* 返回 EXCP_*；内部循环直到退出条件 */
        bql_lock();
        /* EXCP_DEBUG / EXCP_HALTED / EXCP_ATOMIC 按 TCG 同款处理 */
    }
} while (!cpu->unplug || cpu_can_run(cpu));
```

- `handle_interrupt(CPUState *cpu, int mask)`：**必须非空**。设 `cpu->exit_request = 1`，必要时 `qemu_cpu_kick(cpu)`；xlt 在基本块边界检查 `cpu->exit_request` 并退出到 QEMU 循环。
- `cpu_reset_hold`：复位 xlt 的寄存器文件、SoftTLB、代码缓存；SEP 复位后 `pc = SEP_ROM_BASE`（QEMU 已设，xlt 不要覆盖）。
- `synchronize_state` / `synchronize_pre_loadvm` / `synchronize_post_init`：迁移/快照时把 xlt 寄存器刷回 `CPUARMState`；M1 可以只实现空操作 + 断言（不支持迁移），但**必须显式报错**而不是静默继续。
- `get_vcpu_stats`：暴露 xlt 的块数、编译时间、SoftTLB 命中率，供 QMP/基准脚本读取。

循环内绝不能持有 BQL 执行翻译代码；所有 QEMU 回调（MMIO、cpreg、异常注入）都在 `bql_unlock()` 之外完成，回到边界再拿 BQL。

#### I2 内存、MMU 与 16 KiB 页

- **RAM 身份窗口**：`vresearch101` 的 guest RAM 从 `0x70000000` 起（`VR_MEM`），大小 = `machine->ram_size`。xlt 用 `memory_region_get_ram_ptr(machine->ram)` 拿 host VA，建立 `(guest_phys - 0x70000000) → host_va` 的线性窗口，**只读偏移、不复制**。
- **每 CPU 地址空间**：`CPUState` 有 `AddressSpace *as` 与 `MemoryRegion *memory`（`include/hw/core/cpu.h:494-501`）；SEP 的 `memory` 指向 `vms->sep_mem`（私有 ROM/SRAM/邮箱）。xlt 必须按 `cpu->as` 建视图，不能假设所有 CPU 共享同一张平面表。
- **MMIO**：窗口外的访问走 `address_space_rw(cpu, addr, attrs, buf, len, is_write)`；设备侧只认 QEMU 的 `MemTxAttrs`，xlt 不要自己拼。
- **16 KiB 页**：本机器的 `TARGET_PAGE_BITS` 在运行时被设为 14（`VPHONE_TARGET_PAGE_BITS=14` → `mc->minimum_page_bits`，`system/vl.c:2175`）。因此 xlt 的区域切分、SoftTLB 索引、代码页失效粒度**必须用 `qemu_target_page_size()`**，不能硬编码 4 KiB；否则 4× 的页表项与失效开销会直接吃掉性能预算。
- **DMA 与自修改代码**：在 `system/physmem.c` 的 `invalidate_and_set_dirty` 单一钩子处通知 xlt “这段 guest 物理页被写过”。xlt 只失效映射到该 PA 的翻译块，不做整表 flush。Safari 的 JSC、dyld 的 fixup、`mprotect` 后的代码页都依赖这条路径。

#### I3 系统寄存器桥

- 用 QEMU 的 `ARMCPRegInfo` 表（`target/arm/cpregs.h`）做单一事实源：xlt 遇到 `MRS/MSR` 时，按 `(op0,op1,crn,crm,op2)` 查表，调用 `read_raw_cp_reg()` / 对应的写回调；GXF/SPRR 自定义寄存器由 `apple_gxf_define_cpregs()` 注册，xlt 无需知道细节。
- 第一批必须打通：`SCTLR_EL1`、`TTBR0/1_EL1`、`TCR_EL1`、`MAIR_EL1`、`VBAR_EL1`、`TPIDR_EL0/EL1`、`CNTVCT_EL0/CNTPCT_EL0`、`ICC_*`、`SPSR_EL1`、`ELR_EL1`、`SP_EL0/EL1`、`PAN/UAO`、GXF 的 `GXF_*` 与 `SPRR_*`。
- **不要镜像语义**：例如 `SPSR_EL1` 的 NZCV 必须原样保留。xlt 在 P2 里曾用 `kPstateMask=0x005003cf` 处理 `MSR SPSR_EL1`，把 NZCV 抹掉，导致 XNU 在 syscall 返回时设置的 carry 丢失、dyld 把失败当成功——这类 bug 只有差分 oracle 能秒抓（见 §3.5）。

#### I4 异常、中断、PSCI 与 SEP

- **异常注入**：xlt 不生成 TCG 代码，不能用 `gen_exception_*`。两条路：① 实现 xlt 自己的 `restore_state(ra)`，让 QEMU helper 里的 `GETPC()` 能正确回滚；② 在 xlt 内直接填 `CPUARMState` 的 `exception` 结构并调用 `arm_cpu_do_interrupt()`。M2 推荐 ① 只给无副作用路径，异常族统一走 ②。
- **`GETPC` 陷阱**：`include/accel/tcg/getpc.h` 把 `GETPC()` 定义为 `__builtin_return_address(0)`；PAC、非对齐访问等 helper 内部会 `pauth_check_trap(env, el, GETPC())` / `cpu_restore_state()`。**从 xlt 直接调用这类 helper 会把 xlt 的宿主返回地址当成 guest PC**，轻则断言，重则静默错位。必须逐 helper 审计，不能一句“直调 helper 100% 等价”。
- **PSCI**：`vresearch101` 用 HVC conduit（`psci-conduit=HVC`，无 EL2/EL3）。PSCI 的 CPU_ON/OFF、SYSTEM_RESET 由 QEMU 的 PSCI 实现处理；xlt 只负责在 guest 执行 `HVC` 时把参数交给 QEMU，并正确处理 `start-powered-off` 的 secondary CPU。
- **中断**：GICv3 + GICv2m 的 `cpu_interrupt()` 最终调到 `handle_interrupt`；xlt 在块边界采样 `cpu->exit_request` / `cpu->interrupt_request`，不要自己读 GIC 寄存器轮询。
- **SEP**：`cpu_index == ms->smp.cpus`，`maxcpus = smp+1`；它的 `AddressSpace`/`MemoryRegion` 与 AP 不同。M2 先用 P2 解释执行，不要求 JIT；M4 再看是否需要给它做轻量块缓存。**任何“给 SEP 单独换成 TCG”的方案都不可行**——同一 machine 只能有一个 accelerator。

#### I5 通知、失效与退出

- **代码页失效**：见 I2 的 `invalidate_and_set_dirty` 钩子；xlt 维护 `PA → [翻译块]` 反向索引，失效时只清相关块，并让正在执行的块在下一个安全点退出。
- **TLB 失效**：guest 的 `TLBI *` 由 xlt 自己解码处理（它执行 guest 指令），但设备 DMA 改写页表内存时 QEMU 不会替 xlt 做 TLB shootdown——xlt 必须在 `invalidate_and_set_dirty` 里同时清 SoftTLB 对应项，或保守地清该 CPU 的 nG 项。
- **停止/复位/退出**：`cpu->stop`、`cpu->unplug`、`cpu->exit_request`、QMP `stop`、Ctrl-C 都要能在块边界退出；退出前把寄存器刷回 `CPUARMState`（`synchronize_state` 同款路径）。
- **统计**：每 vCPU 输出 `executed_insns`、`blocks`、`compile_ms`、`tlb_hit`、`tlb_miss`、`exit_reason`；基准脚本直接读 QMP。

### 3.2 面向 iOS 27（`apple-gxf` / `arm64e`）的语义补齐清单

v1.0 的“5 类能力”保留，但按“是否已有 TCG 参考实现”重排优先级：

| 优先级 | 能力 | iOS 27 依赖点 | 实现策略 | TCG 参考 |
|---|---|---|---|---|
| **P0** | 解码器覆盖 | LSE、PAC、CSSC、FP16、Apple 私有编码 | 现用 Capstone 4.0.2（`xlt/src/decode.cpp`，`Makefile:26 -lcapstone`）；M2 前升级 Capstone 5.x 或热路径自研查表解码器，目标解码 5–10× | `target/arm/tcg/a64.decode` |
| **P0** | GXF / SPRR | SPTM/TXM 启动、GPU 协处理器固件写 SPRR | xlt 状态里加 `gxf_active`、`sprr_perm`；SoftTLB/代码缓存键加入 `(gxf_mode, sprr_key)`；`GENTER/GEXIT` 与 SPRR `MSR` 先走 QEMU cpreg 回调，稳定后内联 | `hw/arm/apple-silicon/a13_gxf.c`、`target/arm/arm-powerctl.c:70`、`ptw.c` |
| **P0** | PAC（`arm64e`） | 内核、dyld 共享缓存、所有系统库 | 不直接调 `helper_pacia`（带 `GETPC`）；xlt 内实现一套自洽的签名算法（QARMA 或 impdef）并维护自己的 key 域，保证“签名/验证”自我一致；`pauth-noop` 只改 ID 寄存器与算法选择，签名/验证指令仍要执行，xlt 不必复刻 QEMU 的密钥 | `target/arm/tcg/pauth_helper.c:497/558/631` |
| **P1** | 完整 LSE + RCPC + CSSC | XNU 锁、iOS 27.1 新指令 | LSE 全宽度 + `LDAPR/CASP`；`CNT/CTZ/ABS/SMAX/UMIN` 等 CSSC 直接映射 x86 `popcnt/tzcnt/cmov`；BTI 在 Apple 核上不存在（`ID_AA64PFR1.BT=0`），不要为它付检查开销 | `a64.decode:704`、`translate-a64.c:10140` |
| **P1** | 16 KiB 页语义 | 全系统 | 区域/SoftTLB/失效全部用 `qemu_target_page_size()`；代码页 16 KiB 对齐 | `vresearch101.c` 的 `minimum_page_bits` |
| **P2** | 密码学直通 | APFS 加密卷、哈希/签名 | `SHA256*`/`AES*`/`PMULL` → x86 SHA-NI/AES-NI/PCLMULQDQ；先保证 `-cpu max` 下可用，缺失时回退查表实现 | `target/arm/tcg/crypto_helper.c` |
| **P2** | 指针/内存标签（MTE） | iOS 27 可能启用 | 先确认 `ID_AA64PFR1.MTE`；未启用就不做，避免无收益复杂度 | `target/arm/tcg/mte_helper.c` |

**关于 CAPSTONE 5.x**：v1.0 写“升级 Capstone 5.x”是方向，不是现状；当前代码明确是 Capstone 4 后端。若 5.x 的授权/维护不可接受，自研查表解码器是备选。

### 3.3 GPU 与显示栈：零改动复用

```text
guest Metal → apple-gfx PGDevice MMIO → reims-vgpu（static lib）→ metal2vulkan（AIR→SPIR-V）→ host Vulkan 1.3 → SDL3
```

- **`apple-gfx` 的内存契约**：Linux 下每个 guest RAM range 必须是 file-backed `share=on` 的映射，且 `qemu_ram_pagesize(rb) == qemu_real_host_page_size()`；启动脚本用 `-object memory-backend-file,id=ram0,...,mem-path=/dev/shm,share=on,align=2M`（4K 宿主）或 sealed memfd（16K 宿主）。`-machine ...,gfx-device=apple-gfx-mmio,memory-backend=ram0,gfx-modes=1290x2796@60`。
- **`reims-vgpu`**：C 库 `libreims_vgpu.a` + `reims_vgpu.h`，静态链接进 QEMU；macOS 侧要求 Linux 7.2+ 才能借用其 Vulkan 栈（该上游 README 自述）。默认进程隔离（`process-isolation=on`），给每个 guest 任务单独进程，xlt 不需要也不应该介入。
- **`metal2vulkan`**：Rust workspace，`metal2vulkan`（翻译器）、`metal2vulkan-runtime`、`metal2vulkan-air`；要求 Vulkan 1.3 设备、Rust 1.98+（按其 README）；可独立进程运行，也可被 vphone 启动脚本拉起。
- **xlt 的唯一职责**：按序完成 guest 的 MMIO 写（`address_space_rw`），并保证对共享 RAM 的写有正确的 release 语义；**不缓存设备寄存器、不延迟 MMIO、不自己映射 IOSurface**。
- **验收**：Settings 滚动、Safari 首屏、旋转（0°/180°/270°）、外接窗口缩放；每项同时看 guest 帧与宿主 `metal2vulkan` 日志，出现黑屏先查 `apple-gfx` 内存 range 数，再查 xlt。

### 3.4 性能架构：如何真正打赢 TCG

【实测】`vphone-windows` 的真实 iOS 27 剖面：寄存器写回 23%、SoftTLB 17%、TB 调度 16%、平均 TB 仅 4.6 条指令、热点极分散。xlt 侧已有 bare-metal 10.1×、`mmu16k` 编译 9.37×。融合后的路线按 ROI：

1. **寄存器常驻 + 跨分支超级块（核心增益）**
   把 `x0–x7`、`sp`、`fp/x29`、`lr/x30` 在区域内与链式块间常驻 x86-64 寄存器；只在异常边界/冷退出点按需写回（lazy spill / side-exit materialization）。区域最长 256 条指令、按 **16 KiB 页**边界截断，压低 22× 代码膨胀与 I-Cache 抖动。
2. **选择性 SoftTLB + ASID/nG**
   放弃整表 `tlb_epoch++`；实现 `TLBI VAE1` 单 VA 槽失效、ASID 标记、内核全局页（`nG=0`）跨进程保留。参考 `vphone-asid-ng` 的收益，但必须先在 16 KiB 页下重测。
3. **异步编译 + `pack.bin`**
   主线程遇冷块先走 T0 解释/T1 模板，绝不同步等 LLVM `-O2`；热点块交后台线程池，编译完成原子热替换并写内容寻址 `pack.bin`。`dyld_shared_cache` 每次重启不变，预热后磁盘命中率目标 95%+；【实测】xlt 在 7G payload 上已做到 cold 175 s → warm 101 s、`opt_jit` 71.5 s → 2.9 s、99.4% 命中。
4. **密码学与内存操作直通**
   SHA/AES/PMULL → SHA-NI/AES-NI/PCLMULQDQ；`memcpy/memset` 的内联阈值按 guest 页大小调。

**不要过早做的**：多核并行翻译、跨 vCPU 块共享、指令融合（macro-op）、动态剖析重编译。它们都要等 G2 通过、且有稳定 profile 后再评估。

| 优化 | 预期收益 | 风险 | 前置 |
|---|---|---|---|
| 寄存器常驻 + 超级块 | 高（直接吃 23%+16%） | 异常边界写回错误 → 静默偏差 | oracle 覆盖寄存器 |
| 选择性 TLBI + ASID/nG | 中高（吃 17%） | 失效漏了 → 脏读/随机崩溃 | 16 KiB 页失效测试 |
| 异步编译 + pack.bin | 中（消除卡顿，提升二次启动） | 热替换竞态 → 执行旧块 | 原子替换 + epoch |
| 密码学直通 | 中（特定负载） | 语义差异 → 校验失败 | 指令级差分 |
| SMP 并行 | 高（M4） | 内存序/LR-SC → 偶发死锁 | 30 分钟压测 |

### 3.5 与 TCG 的差分 oracle（本工程的安全带）

**机器级不能混跑**，所以差分必须做成“两次运行 + 逐块比对”：

1. **指令级**（xlt 自有 harness）：同一条 AArch64 指令，xlt 语义 vs QEMU `helper_*`/TCG 翻译结果，比对寄存器与内存；覆盖 LSE、PAC、CSSC、GXF、非对齐、异常。
2. **块级**（QEMU 双进程）：同一固件、同一 `Disk.img`、同一命令行（仅 `-accel tcg` vs `-accel xlt`），在相同的“块边界”采样 `(PC, X0–X30, SP, PSTATE, 内存页哈希)`。用 `-d in_asm`/xlt 的 `XLT_TRACE` 对齐 PC 序列；首次分叉处 dump 前后各 32 条 guest 指令 + 对应 TCG TB。
3. **端到端**：主屏稳定后取帧 SHA-256；同一操作序列三次运行必须同哈希（允许 GPU 抖动时改为“像素差 ≤ 阈值 + 结构相似”并记录）。

**已证明 oracle 必要性的案例**：12G `-smp 1` 在 launchd exec 处停机，表面像 dyld/IPC 问题；实际是引擎 `MSR SPSR_EL1` 写入掩码丢了 NZCV，XNU 在 syscall 失败时置的 carry 被 `eret` 清掉，dyld 的 `b.lo` 把 ENOMEM 当成功。块级 oracle 在第一条分叉处就能定位；没有它，这种 bug 会以“跑 100 秒后随机 SIGSEGV”的形式浪费数天。

**规则**：任何 xlt 在 iOS 27 上的非 `unsupported` panic，第一步不是猜，而是开 `XLT_OPT=0` + 块级 oracle；定位时间目标 < 4 小时。

### 3.6 ABI、线程与锁约定

- **ABI v2**（`xlt/accel-abi/xlt_accel.h`，纯 C，无 QEMU 头依赖）：
  - `xlt_accel_config`：RAM base/size、target page bits、CPU 数、每 CPU 的 `as`/`memory` 句柄（opaque）、日志级别、pack.bin 路径。
  - `xlt_cpu_regs`：`x[31]`、`sp_el0/sp_el1`、`pc`、`pstate`、`v[32][2]`、`fpcr/fpsr`、`tpidr*`、`spsr/elr`、`gxf/sprr` 快照。
  - `xlt_host_ops`：`mem_read/mem_write`（MMIO 回退）、`sysreg_read/write`、`raise_exception`、`mmio_read/write`、`kick`、`log`、`stats`。
  - `xlt_stats`：见 I5。
- **线程**：一个 vCPU 一个宿主线程（与 TCG MTTCG 同构）；LLVM 编译线程池独立；GPU 进程隔离由 `reims-vgpu` 管理，xlt 不创建 GPU 线程。
- **锁**：vCPU 线程执行期间不持 BQL；进入 QEMU 回调前拿 BQL，回调返回即放。guest RAM 是设备与 vCPU 的共享内存，xlt 的 inline store 必须用 C11 atomic/编译器屏障表达 release，不能假设“设备不会同时写”。
- **信号/退出**：`qemu_cpu_kick` 只保证宿主线程被唤醒，xlt 必须在每个块入口检查 `cpu->exit_request`；长指令（`memcpy`、`dc zva`、大 `ldp`）要做中断点。
- **可观测性**：统一 `XLT_LOG` 级别 + `-d xlt`；QMP `query-xlt-stats` 可选；禁止在热路径 `printf`。

---

## 4. 宿主环境与复现

### 4.1 硬性要求

| 项 | 要求 | 说明 |
|---|---|---|
| 发行版 | Ubuntu 25.10/26.04、Fedora 43/44、Debian 13、Arch | Ubuntu 24.04 缺 `libimobiledevice-glue`/`libtatsu`，造机放容器内 |
| CPU | x86-64，≥ 8 核（推荐 16） | 8 vCPU + JIT 线程 + GPU 进程 |
| 内存 | ≥ 32 GB（推荐 64） | 8 GB guest + LLVM + pack.bin + 宿主 |
| GPU | Vulkan 1.3，`VK_EXT_external_memory_host`；NVIDIA 已验证 | `metal2vulkan` 要求 Vulkan 1.3；AMD 的 udmabuf 路径上游注明需验证 |
| 内核 | Linux 7.2+（reims-vgpu 上游要求） | `/dev/udmabuf` 可读写（通常 `kvm` 组），`vm.max_map_count` 调高 |
| 磁盘 | ≥ 100 GB SSD | VM 约 60 GB + 固件 13 GB + 构建 |
| 工具链 | clang-18 / llvm-18-dev / lld、meson、ninja、glib、pixman、gnutls、Rust（按 `rust-toolchain.toml`）、Swift 工具链（按 `setup.sh`） | 造机脚本另需 `libimobiledevice`、`libtatsu`、7z ≥ 23 |

### 4.2 造机流程（本地、合法）

1. `vphone-linux/setup/setup.sh`：装依赖、编译 `vphone-cli`/OpenAVB/OpenSEP、准备 `vphoned`。
2. `vphone-cli` 登录 Apple ID（设备端流程，凭据只留在本地 keychain/配置，**不入库**），触发 iOS 27.0.1/27.1 的 PCC 研究 VM 下发。
3. `setup/create-vm.sh`：下载 13 GB 级固件并还原，生成 VM 包（`Disk.img`、`nvram.bin`、`SEPStorage`、`ROMs`、`config.plist`），约 60 GB、首次约 1 小时。
4. `run-vphone.sh` 启动。上游 README 记录过早期测定：冷启动 App 约 19–20 s、热启动 4–8 s（2026-10-19，后续 TCG 优化已更快）；整机 boot-to-unlock 的 iPhone Duo 数据约 171–205 s（见其 `docs/PERFORMANCE.md`）。M0 必须以本机实测重新标定，不得直接引用这两个数。

> 合规：脚本只从苹果公开 CDN 下载；不绕过激活/校验；仓库不提交 VM、不提交 UDID/ECID/serial。

### 4.3 启动命令模板

**TCG 基线（oracle / 对照）**：

```bash
./run-vphone.sh --accel tcg              # 内部即 -accel tcg,tb-size=2048
```

**xlt（M1 目标形态）**：

```bash
./run-vphone.sh --accel xlt --xlt-pack ~/.cache/xlt/ios27.pack \
  --qemu-arg '-accel xlt,thread=multi'
```

两条命令必须只差 `-accel`；任何其他差异（`-smp`、`-m`、`gfx-modes`、`machine` 属性）都会让 A/B 失去意义。`run-vphone.sh` 需要增加 `--accel xlt` 分支与参数透传，这一改动在 M0 完成。

### 4.4 `pack.bin` 与热缓存

- 首次启动：冷编译，记录 `compile_ms`、块数、命中率；生成内容寻址 `pack.bin`。
- 二次启动：加载 `pack.bin`，目标热启动 ≤ TCG 的 80%，且首帧时间不劣化。
- 每次 QEMU/xlt/固件版本变化，`pack.bin` 必须失效（键包含 QEMU commit、xlt commit、CPU 型号、页大小）。

---

## 5. 分阶段里程碑与硬验收门禁

### 5.0 总览

| 阶段 | 名称 | 核心任务 | 硬验收（必须实测） | 周期 |
|---|---|---|---|---|
| **M0** | 环境与黄金基线 | 装环境、编 `qemu-vphone`+`reims-vgpu`+`metal2vulkan`、造 iOS 27 镜像、TCG 跑通主屏、采集基线 | TCG 主屏/Settings/Safari；启动、5 款 App、Settings 滚动 fps、CPU 热点剖面；三次复现 | 1–2 周 |
| **M1** | `-accel xlt` 骨架 | AccelOpsClass、vCPU 线程、RAM 窗口、MMIO、`invalidate_and_set_dirty`、指令级 oracle | `-M vresearch101 -accel xlt` 跑通 `AVPBooter → iBoot`；oracle 在 EDK2 payload 上 0 分叉；无 TCG 回退 | 2–3 周 |
| **M2** | iOS 27 语义闭环与主屏 | 解码器、GXF/SPRR、PAC、LSE/CSSC、SEP 解释层、GPU 联调 | `-smp 1`/`-smp 4` 连续 **≥2/3 次**进主屏；Settings/Safari 可点开；0 engine trap；主屏帧 SHA 稳定 | 4–6 周 |
| **M3** | 单核性能反超 | 寄存器常驻+超级块、选择性 TLBI/ASID、异步编译+pack.bin、密码学直通 | 同机同负载 5 项指标（冷启、热启、App 均值、Settings 1% low、CPU 时间）全胜 TCG | 3–4 周 |
| **M4** | 真 SMP 与长稳 | 4–8 vCPU 并行、TLBI shootdown、IPI、独占监视器、内存序 | 4–8 vCPU 连续操作 30 分钟无 panic/死锁/泄漏；SMP 吞吐优于 TCG 同核数 | 2–3 周 |
| **M5** | 封装与首发 | 一键脚本、Web 远控/桌面壳（可选）、TCG vs XLT 分屏实录、技术报告、许可决策 | 一键可复现；基准 JSON + 实录归档；许可评审通过 | 2 周 |

总计 **14–20 周**（单人全职，按关键路径）。两人并行可压到 10–14 周；瓶颈在 M2 的 GXF/PAC 语义，不在写胶水。

### 5.1 M0：环境与黄金基线

- 交付：`reports/ios27-m0-host.md`、`reports/ios27-m0-tcg-baseline.json`、3 次启动录像/截图、`run-vphone.sh --accel tcg` 可用。
- 门禁 G0-a：同一命令 3 次都能进主屏；主屏 SHA 三次一致（GPU 抖动记录例外）。
- 门禁 G0-b：基线数据完整——冷/热启动、5 款 App 首次打开、Settings 30 s 滚动 fps（均值 + 1% low）、`perf stat` vCPU 时间。
- 失败止损：造机失败先查发行版/依赖；GPU 黑屏先查 `apple-gfx` 的 range/fd 日志，不碰 xlt。

### 5.2 M1：`-accel xlt` 骨架

- 交付：`accel/xlt/` 补丁集、`xlt_accel.h` ABI v2、`reports/ios27-m1-accel.md`、block-level oracle 工具。
- 门禁 G1-a：`qemu-system-aarch64 -M vresearch101 -accel xlt -smp 1` 能加载 `AVPBooter` 并进入 iBoot；`-d xlt` 显示块执行计数 > 0。
- 门禁 G1-b：QEMU 侧 0 处 TCG 翻译（用 `-accel xlt` 时 `tcg_enabled()` 必须为假；代码审计 + 运行时断言）。
- 门禁 G1-c：oracle 在 EDK2 小 payload 上逐块 0 分叉；人为注入 1 条错误指令能被抓到。
- 失败止损：若 `AccelOpsClass` 某回调无法覆盖（如 GDB stub），先禁用该功能并显式报错，不静默降级。

### 5.3 M2：iOS 27 语义闭环

- 交付：`reports/ios27-m2-boot.md`、`reports/ios27-m2-gxf.md`、`reports/ios27-m2-gpu.md`、失败样本库（每条 panic 的 PC/寄存器/差分结论）。
- 门禁 G2-a：`-smp 1` 与 `-smp 4` 各连续 3 次，≥2 次进主屏；两次失败若是同一原因，必须先修再重跑。
- 门禁 G2-b：Settings 滚动 60 s、Safari 打开 3 个页面、旋转 3 个方向，无 panic/无 engine trap。
- 门禁 G2-c：`reims-vgpu` 日志 0 error；`metal2vulkan` 不出现 unsupported AIR op（出现则记录并评估是否阻塞）。
- 失败止损：SPTM/TXM 阶段失败优先查 GXF/SPRR 的 cpreg 读写 diff；XNU 阶段失败优先查 PAC/异常/页表；用户态失败优先查 LSE/CSSC/信号。

### 5.4 M3：单核性能反超

- 交付：优化补丁、`reports/ios27-m3-perf.md`、`bench/*.json`、TCG vs XLT 分屏录像。
- 门禁 G3-a：同机、同镜像、同命令（仅 `-accel` 不同），每项 5 次取中位数：冷启动 ≤ TCG、热启动 ≤ 0.8×TCG、5 款 App 均值 < TCG、Settings 1% low ≥ TCG、宿主 CPU 时间 < TCG。**五项全过才算赢**。
- 门禁 G3-b：性能模式下 oracle 仍 0 分叉（抽样 10 亿条指令/10 分钟）。
- 失败止损：若只赢一两项，先定位是编译抖动、SoftTLB 还是寄存器写回；禁止用“关掉校验/跳过页失效”换分。

### 5.5 M4：真 SMP 与长稳

- 交付：`reports/ios27-m4-smp.md`、30 分钟压测脚本、内存泄漏对比（guest + host RSS）。
- 门禁 G4-a：4/8 vCPU 各 30 分钟，脚本循环开关 App、滚动、旋转；无 panic、无死锁、无 watchdog。
- 门禁 G4-b：跨核 `TLBI`/IPI 压力测试 10 分钟；`LDAXR/STLXR` 独占监视器在 8 核下 0 失败。
- 门禁 G4-c：guest 可用内存不随时间单调下降；host RSS 波动 < 5%。

### 5.6 M5：封装与首发

- 一键脚本、版本自检、错误信息可读；`docs/zh/ios27-fusion-usage.md`。
- TCG vs XLT 分屏实录（同操作序列、时间戳对齐）；基准 JSON 与机器配置一并归档。
- 许可证评审：若分发合并二进制，必须在 GPL 与闭源之间做选择（§9 R9）。

### 5.7 分级门禁汇总

| 门禁 | 内容 | 不过的后果 |
|---|---|---|
| **G0** | 构建 + TCG 基线可复现 | 不进入 M1 |
| **G1** | accel 挂载 + iBoot + oracle 0 分叉 | 不进入 M2 |
| **G2** | 2/3 次主屏 + Settings/Safari + GPU 0 error | 不宣称“能跑 iOS 27” |
| **G3** | 5 项性能全胜 TCG | 不宣称“超越 TCG” |
| **G4** | SMP 30 分钟 + 无泄漏 | 不发布 SMP |

---

## 6. 验证矩阵与测量方法

### 6.1 七层验证

| 层 | 工具 | 频率 | 通过标准 |
|---|---|---|---|
| 指令级 | `xlt/tests/isa_diff` | 每次引擎提交 | 覆盖指令 0 差异 |
| 块级 | `tools/oracle-diff.py` + 双进程 | 每个 M 里程碑、每次语义补丁 | 首次分叉 = 无；有则定位到指令 |
| 端到端 | 主屏/设置/Safari 帧 SHA | 每次启动 | 3 次同哈希（或记录容差） |
| 性能 | `tools/ab.py` 5 轮配对 | 每个优化 PR | 中位数 + 1% low 达标 |
| SMP | 压测脚本 | M4 起每日 | 30 分钟 0 异常 |
| 长稳 | soak（2 h/8 h） | 发布前 | 无泄漏、无 RSS 增长 |
| 回归 | `dyld_shared_cache` 预热 + 常用 App | 每周 | 热启动不退化 > 5% |

### 6.2 黄金指标（JSON 必填）

`boot_cold_s`、`boot_warm_s`、`app_launch_ms{5 apps}`、`settings_fps_mean`、`settings_fps_p1`、`vcpu_time_s`、`host_rss_mb`、`compile_ms_total`、`pack_hit_rate`、`tlb_hit_rate`、`insns`、`screen_sha256`、`gpu_errors`、`engine_traps`。

### 6.3 反作弊与严格性

- 同一镜像、同一 `config.plist`、同一宿主、同一驱动；只允许 `-accel` 与 xlt 自身参数不同。
- 性能数字必须来自冷启动 + 热启动两种；只报热启动视为无效。
- 禁止选择性截图；主屏/设置/Safari 各 3 张原图 + SHA 归档。
- 禁止“关校验、跳失效、少执行指令”换性能；发现即回滚。

---

## 7. WBS 与关键路径

| # | 工作包 | 依赖 | 产出 | 估算 |
|---|---|---|---|---|
| W1 | 环境/基线/造机 | — | M0 报告、JSON、录像 | 1–2 周 |
| W2 | AccelOpsClass + vCPU 线程 | W1 | `accel/xlt/` 骨架 | 1 周 |
| W3 | RAM/MMIO/16K/失效钩子 | W2 | I2/I5 | 1 周 |
| W4 | sysreg 桥 + 异常注入 | W3 | I3/I4 | 1–2 周 |
| W5 | 指令级 + 块级 oracle | W2 | `tools/oracle-diff.py` | 1 周（可与 W3 并行） |
| W6 | 解码器/GXF/SPRR/PAC/LSE/CSSC | W4/W5 | M2 语义补丁 | 3–4 周 |
| W7 | GPU 联调 | W4 | 主屏/Settings/Safari | 1–2 周（与 W6 并行） |
| W8 | 单核优化 | W6/W7 | 寄存器常驻/超级块/异步/pack | 3–4 周 |
| W9 | SMP | W8 | 多核/压测 | 2–3 周 |
| W10 | 封装/实录/报告 | W8/W9 | M5 交付 | 2 周 |

**关键路径**：W1 → W2 → W3 → W4 → W6 → W8 → W9 → W10。W5、W7 可并行，但不能省——oracle 是 W6 的加速器，GPU 联调是 M2 的门禁。

---

## 8. 补丁清单与 8.2.2 → 10.2 移植 checklist

### 8.1 QEMU 侧（目标 ≤ 800 行）

| 文件 | 改动 | 估算 | 风险 |
|---|---|---|---|
| `accel/xlt/xlt-accel.c` | AccelClass/AccelOpsClass、vCPU 线程、kick、stats | ~700 行 | 中 |
| `accel/xlt/xlt-cpu.c` | 寄存器同步、reset、异常注入、退出条件 | ~400 行 | 高 |
| `accel/xlt/xlt-mem.c` | RAM 窗口、`AddressSpace`、MMIO 回退、失效通知 | ~350 行 | 高 |
| `accel/xlt/xlt-sysreg.c` | cpreg 查表/读写、GXF/SPRR 转发 | ~500 行 | 高 |
| `accel/xlt/xlt-smp.c` | IPI、TLBI 广播、secondary CPU 启动 | ~250 行 | 高 |
| `accel/xlt/meson.build` + Kconfig | `CONFIG_XLT`、编译开关 | ~30 行 | 低 |
| `include/accel/xlt.h` | QEMU 内部接口 | ~80 行 | 低 |
| `system/physmem.c` | `invalidate_and_set_dirty` 单钩子 | ~10 行 | 中 |
| `qemu-options.hx` | `-accel xlt` 文档 | ~20 行 | 低 |

**不动**：`hw/vmapple/vresearch101.c`、`hw/display/apple-gfx.c`、`hw/arm/apple-silicon/*`、`target/arm/*`（除非修 bug，单独 PR）。

### 8.2 xlt 引擎侧

- 新增 `xlt/accel-abi/xlt_accel.h`（纯 C，不引 QEMU 头）。
- P2 解释器：异常路径、`SPSR/ELR` 完整写回、GXF/SPRR 钩子、16 KiB 页。
- JIT：PAC 内联、CSSC 映射、LSE 原子、代码页失效回调、异步编译队列、pack.bin v2。
- 工具：`xlt/tests/isa_diff`、`xlt/tests/block_diff`、`XLT_TRACE` 格式。

### 8.3 QEMU 8.2.2 → 10.2.2 移植 checklist

- [ ] `AccelOpsClass` 新回调：`cpu_target_realize`、`cpus_are_resettable`、`cpu_reset_hold`、`cpu_thread_is_idle`、`synchronize_post_reset/init`、`get_vcpu_stats`；`create_vcpu_thread`/`handle_interrupt` 仍必填。
- [ ] BQL API：`qemu_mutex_lock_iothread()` → `bql_lock()` / `bql_unlock()`。
- [ ] 线程创建：`qemu_thread_create` + `cpu_thread_signal_created` + `qemu_process_cpu_events`；`cpu->neg.can_do_io`。
- [ ] `CPUState` 字段：`as`/`memory`/`cpu_ases`；`CPUNegativeOffsetState`。
- [ ] 内存 API：`address_space_rw` 的 `MemTxAttrs`、`MemTxResult`；`memory_region_get_ram_ptr`/`qemu_ram_pagesize`/`qemu_ram_is_shared`。
- [ ] `TARGET_PAGE_BITS` 变为运行时可变的 14；所有硬编码 12 的地方改 `qemu_target_page_size()`。
- [ ] 定时器/中断：`cpu_interrupt` → `handle_interrupt`；GICv3 的 `qemu_set_irq` 路径不变。
- [ ] PSCI：`psci-conduit=HVC`、`start-powered-off`、`maxcpus=smp+1`。
- [ ] 迁移/快照：M1 明确 `synchronize_state` 不支持就报错，不静默。
- [ ] `-d` 日志与 QMP：对齐 10.2 的 `qemu_log`/`qmp_query_*`。

### 8.4 ABI 草案（节选）

```c
typedef struct {
    uint64_t x[31], sp_el0, sp_el1, pc, pstate;
    uint64_t v[32][2];
    uint32_t fpcr, fpsr;
    uint64_t tpidr_el0, tpidr_el1, spsr_el1, elr_el1;
    uint64_t gxf_status, sprr_cfg, sprr_el0br[2], sprr_el1br[2];
} xlt_cpu_regs;

typedef struct {
    void *opaque;
    bool (*mem_read)(void *, uint64_t pa, void *buf, size_t len);
    bool (*mem_write)(void *, uint64_t pa, const void *buf, size_t len);
    uint64_t (*sysreg_read)(void *, uint32_t op0, uint32_t op1, uint32_t crn,
                            uint32_t crm, uint32_t op2);
    void (*sysreg_write)(void *, uint32_t op0, uint32_t op1, uint32_t crn,
                         uint32_t crm, uint32_t op2, uint64_t val);
    void (*raise_exception)(void *, uint32_t excp, uint64_t pc);
    void (*kick)(void *);
} xlt_host_ops;
```

---

## 9. 风险登记册

| # | 风险 | 概率/影响 | 触发信号 | 缓解 / 退出条件 |
|---|---|---|---|---|
| **R1** | GXF/SPRR 语义隐蔽偏差 | 高/高 | SPTM/TXM 阶段异常、页表被静默改写 | 首版全部走 QEMU cpreg/helper；oracle 逐块；GXF 状态进代码缓存键 |
| **R2** | PAC helper 的 `GETPC` 陷阱 | 高/中 | PAC 指令后随机崩溃、`cpu_restore_state` 断言 | 不直调带 `GETPC` 的 helper；xlt 自实现 QARMA；差分覆盖 |
| **R3** | 16 KiB 页处理错误 | 中/高 | 偶发脏读、代码页失效漏、性能差 4× | 全部用 `qemu_target_page_size()`；专门测试 `mprotect`/JIT |
| **R4** | SMP 内存序 / LR-SC | 中/高 | 多核压测偶发死锁、`LDAXR` 失败 | x86 TSO + 显式屏障；独占监视器按 PA 分片；30 分钟压测 |
| **R5** | 静默寄存器偏差（前车之鉴：`SPSR_EL1` 丢 NZCV、`ipc_entry.c:247`） | 中/高 | 跑 100 秒后崩溃、看起来像 guest bug | `XLT_OPT=0` + 块级 oracle；任何 panic 先差分 |
| **R6** | LLVM 同步编译卡顿 | 高/中 | 首次触达新页掉帧 | 主线程绝不等 `-O2`；T0/T1 先执行；异步热替换 |
| **R7** | 上游 rebase 成本 | 高/中 | 每月跟 QEMU 时补丁冲突 | 补丁 ≤ 800 行、集中在 `accel/xlt/` + 1 钩子；季度升级窗口 |
| **R8** | `reims-vgpu` 闭源/单人维护风险 | 中/高 | 上游停更、GPU 驱动不兼容 | 锁 commit；保留 `metal2vulkan-air` 离线路径；GPU 问题可独立降级到无加速 |
| **R9** | GPL/苹果资产合规 | 低/致命 | 分发合并二进制、镜像外泄 | 本地研发；分发前评审；仓库零二进制；不云试玩 |
| **R10** | SEP 饥饿/解释层太慢 | 中/中 | SEP 超时、启动卡在 sepOS | SEP 专用轻量块缓存；优先级/CPU 亲和；先测再优化 |
| **R11** | 宿主 GPU 差异（AMD/Intel） | 中/中 | 黑屏、花屏、Vulkan validation error | NVIDIA 先行；AMD 按上游文档验 `udmabuf`；Intel 不作承诺 |
| **R12** | 多 agent/多 worktree 互相污染 | 中/低 | 构建目录混用、报告被覆盖、基准漂移 | 每人独立 worktree/build；`reports/` 只追加；基准机独占；本文档与实验分离 |

---

## 10. 交付物、分支与提交治理

### 10.1 本文档的落点

- 公共仓路径：`docs/zh/ios27-xlt-vgpu-fusion-architecture.md`（中文原始设计，属 `docs/zh/README.md` 的“其他中文文档”）。
- 索引：`docs/zh/README.md` 增加一行；`README.md` 中英文文档表各增加一行（英文表注明 Chinese）。
- 不附代码补丁：本文是架构基线，M0 的实测数据另起 `reports/ios27-m0-*.md`。

### 10.2 分支与提交

- 分支：`feat/ios27-xlt-vgpu-fusion-arch`，从 `origin/main` 切出，只含文档与索引。
- 提交信息：`docs(zh): add the iOS 27 × xlt × reims-vgpu fusion architecture`
- 作者/提交者：`lshan99q <lshan99q@users.noreply.github.com>`；不添加 `Co-authored-by`（除非实际有共同作者）。
- PR：标题同提交；正文列“文档范围 / 关键结论 / 未验证项 / 关联实验”，并注明“本文不含代码、不含苹果资产”。
- 合并：文档 PR 走 1 次 review；不 squash 掉作者信息。

### 10.3 内容红线

- 不写真实 UDID/ECID/serial/Apple ID/凭据；不贴 IPSW 下载直链；不写绕过校验的步骤。
- 不把未实测的数字写成结论；计划项必须标“设计/待验”。
- 引用上游代码给文件:行号；引用自家数据给 `reports/` 路径。

### 10.4 合并后的维护

- 每完成一个里程碑，更新 §5 的门禁结果与附录 B 的锚点；版本号 +0.1。
- 上游版本变化时，先更新 §2.2，再改代码；文档与代码同一 PR 或相邻 PR。

---

## 11. 结论

1. **可行，且路径唯一**：`vresearch101` + `-accel xlt` 是唯一能同时满足“原版 iOS 27 固件”“完整 GPU 栈”“自研 CPU 引擎”三个条件的组合。挂载点、内存契约、系统寄存器桥、异常/中断路径都已在 QEMU 10.2 的 `AccelOpsClass` 与 `vresearch101` 源码里对齐，不需要发明新机器。
2. **最大的风险不是性能，是语义**：GXF/SPRR、PAC、16 KiB 页、SMP 内存序，任何一项静默偏差都会以“随机崩溃/黑屏”出现。因此本工程把差分 oracle 放在 M1，把“先对后快”写成铁律；`SPSR_EL1` 丢 NZCV 的案例说明这条安全带不是形式主义。
3. **性能有真实抓手**：TCG 的 23% 寄存器写回、17% SoftTLB、16% TB 调度是结构性税；xlt 的寄存器常驻、超级块、选择性 TLBI、异步编译与 `pack.bin` 都已有独立 payload 的实测支撑。融合后先拿单核，再拿 SMP，最后才谈“全面超越”。
4. **下一步**：按 M0 复现 TCG 黄金基线并锁定 §2.2 的版本；M1 只做“能进 iBoot + oracle 0 分叉”，不做性能；M2 再谈主屏。任何门禁不过，不进入下一阶段。

---

## 附录 A 术语

| 术语 | 含义 |
|---|---|
| **xlt** | 自研 AArch64 → x86-64 动态二进制翻译器；T0 解释、T1 模板、T2 LLVM 优化 JIT |
| **TCG** | QEMU Tiny Code Generator；本工程的语义参考实现与性能基线 |
| **GXF / SPRR** | Apple Guarded Execution / Secure Page Table Protection Registers；SPTM/TXM 的硬件隔离机制 |
| **SEP** | Secure Enclave Processor；`vresearch101` 中作为第 `smp.cpus` 个 CPU 存在 |
| **PAC** | Pointer Authentication（`arm64e`）；QARMA 算法，签名/验证必须同一 key 域 |
| **SoftTLB** | xlt 自己的 guest 页表缓存；与 QEMU 的 CPUTLB 无关 |
| **pack.bin** | xlt 的内容寻址持久化代码缓存 |
| **oracle** | 同一 payload 跑 TCG，与 xlt 逐块比对寄存器/内存的差分工具 |
| **G0–G4** | 本工程的五级门禁，见 §5.7 |

## 附录 B 证据索引

| 主题 | 位置 | 说明 |
|---|---|---|
| QEMU accelerator 接口 | `qemu-vphone/include/accel/accel-cpu-ops.h:29` | `AccelOpsClass` 与必填回调 |
| vCPU 线程范式 | `qemu-vphone/accel/tcg/tcg-accel-ops-mttcg.c:64` | 生命周期/锁/退出 |
| 机器与 SEP | `qemu-vphone/hw/vmapple/vresearch101.c` | `maxcpus=smp+1`、SEP 私有地址空间、PSCI/HVC |
| 16 KiB 页 | `vresearch101.c`（`minimum_page_bits`）+ `system/vl.c:2175` | `VPHONE_TARGET_PAGE_BITS=14` 的真实作用 |
| GPU 内存契约 | `qemu-vphone/hw/display/apple-gfx.c` | `apple_gfx_new_memory_ranges` 的 fd/页大小检查 |
| GXF/SPRR | `qemu-vphone/hw/arm/apple-silicon/a13_gxf.c`、`target/arm/ptw.c` | TCG 参考实现 |
| PAC | `qemu-vphone/target/arm/tcg/pauth_helper.c:497/558/631` | QARMA/GETPC |
| CSSC | `qemu-vphone/target/arm/tcg/a64.decode:704`、`translate-a64.c:10140` | iOS 27 依赖的标量指令 |
| 启动命令行 | `vphone-linux/run-vphone.sh` | `-smp N,maxcpus=N+1`、`gfx-modes`、RAM backend |
| TCG 基线 | `reports/ios27-m0-*.md`（M0 产出） | 待建 |
| 12G 静默偏差 | `reports/xlt-p25-dyld-window.md`（本地） | `MSR SPSR_EL1` 丢 NZCV 的定位样本 |
| GPU 上游 | `reims-vgpu/README.md`、`metal2vulkan/README.md` | Linux 7.2+/Vulkan 1.3/Rust 1.98+ |
| 造机与支持矩阵 | `vphone-linux/README.md` | Fedora 43/44、Debian 13、Ubuntu 25.10/26.04、Arch；Ubuntu 24.04 过旧 |

---

*本文是架构基线，不是实验报告；所有“已完成”以 `reports/` 的实测为准。*
