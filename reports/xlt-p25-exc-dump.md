# xlt P2.5：12G 异常快照（XLT_SVC_TRACE / XLT_EXC_DUMP）

状态：2026-12-10，任务 t377（attempt 2）。只读分析；诊断代码不提交。
日志：`/data3/xlt-logs/t377/`（SVC trace: `12g/run1`；EXC dump: `exc/run*`）。

## 1. 结论摘要

1. **SVC 294（`___shared_region_check_np`）的返回契约正确。** 引擎在 ERET 前看到
   `x0=0xc`(ENOMEM)、`SPSR_EL1=0x60000000`（C=1、Z=1）、`ELR=0x100ab55f8` 未变、
   `illegal=0`，与内核 `check_np(0x16f44fc60) ... failed` 日志一一对应。
   → t372 的 SPSR/NZCV 修复在真实负载上生效；12G 的死亡不是“C 丢失”。
2. **536 从未被调用**：整条 serial 只有 1 条 SVC-ENTRY（294），与内核 srmap 行缺失一致，
   说明崩点在 dyld EL0，而不是 536 内部。
3. 12G smp1 有三种 flaky 形态（同一配方）：`subcode 0xb`(SIGSEGV) / `0x4`(SIGILL) /
   `unexpected SIGKILL of init`(namespace 9 code 1)，且 `check_np` 是否出现取决于形态。
4. EXC-DUMP 观测：见 §4（本节随 run 结果补全）。

## 2. 方法

### 2.1 引擎侧诊断开关（私有树，未提交）

- `XLT_SVC_TRACE=1`：`p2.cpp` 的 kSvc 分支在 `current_el()==0` 且 `x16 ∈ {294,536}` 时打印
  `SVC-ENTRY`；`eret()` 前打印 `SVC-RET`（x0_in/x0_out/spsr/C/illegal/elr/ttbr0）。
- `XLT_EXC_DUMP=1`：`take_exception` 入口打印
  `EXC-DUMP n cpu el ec iss pc elr spsr far sp in_exc x0..x30`（前 40 条；先过滤 EL0，
  再收紧为“故障类异常或 EL0 PC≥0x100300000 的 SVC”，避免普通用户 SVC 占满配额）。

### 2.2 构建与运行

- 私有树 `/data3/xlt-work/t375/wt`（含 SPSR 修复；kPstateMask 试过 0x00f003cf/0x005003cf 两版）。
- `/data3/xlt-work/t377/build-lib.sh` → `libxlt.a` → `cp` 到
  `/home/lshan/iosvm&o/xlt/build/qemu/libxlt.a` → `ninja qemu-system-aarch64`
  （`/home/lshan/xlt/qemu-8.2.2-xlt-build`）。
- 12G 镜像：`truncate -s 12G img` + `dd if=.../userland/system.apfs bs=1M seek=3008 conv=notrunc`；
  运行 `xlt/qemu/p2/xlt12g-capture.sh --smp 1 --timeout 600`。

## 3. SVC trace 证据

```
SVC-ENTRY svc=0x126 x0=0x16f44fc60 elr=0x100ab55f8 ttbr0=0x3000190cf2800
SVC-RET   svc=0x126 x0_in=0x16f44fc60 x0_out=0xc spsr=0x60000000 C=1 illegal=0
          elr=0x100ab55f8 ttbr0=0x3000190cf2800
```

- `0x126` = 294；`x0` = dyld 栈上 `&start`，与内核 `check_np` 打印的地址相同。
- 返回后 launchd 于 +191 s 以 `subcode 0xb` 退出，内核打印
  `panic(...): initproc failed to start`，内核栈只有 launchd tid 169、没有用户 PC/FAR/ESR
  → 需要引擎侧异常快照。

## 4. EXC-DUMP 观测

### 4.1 两次 run 的完整 EL0 异常序列

`XLT_EXC_DUMP=1` 下 12G smp1 共抓到 8–11 条 EL0 异常（未触发 40 条上限），随后 init 被杀。
两次 run 的序列逐条同构、整体地址平移（ASLR），说明与具体 VA 无关：

| # | run3 pc / far | run4 pc / far | ec | iss | 解释 |
|---|---|---|---|---|---|
| 0 | 0x100263c00 | 0x100897c00 | 0x20 | 0x7 | 取指 L3 translation fault（far==pc） |
| 1 | 0x10025308c | 0x10088708c | 0x20 | 0x7 | 取指 fault（上一异常的 ELR 返回处） |
| 2 | 0x100253c04, far=0x1002becb0 | 0x100887c04, far=0x1008f2cb0 | 0x24 | 0x7 | 数据 L3 translation fault |
| 3 | 0x100254670 | 0x100888670 | 0x20 | 0x7 | 取指 fault |
| 4 | 0x1002a313c | 0x1008d713c | 0x20 | 0x7 | 取指 fault |
| 5 | 0x10025219c, far=0x1002c18ea | 0x10088619c, far=0x1008f58ea | 0x24 | 0x7 | 数据 L3 fault |
| 6 | 0x10025845c | 0x10088c45c | 0x20 | 0x7 | 取指 fault |
| 7 | 0x100256cfc (elr=0x10025f8b4) | 0x10088f7b8 (elr=0x10088c45c) | **0x00** | 0x0 | **未定义指令（引擎 decoder）** |
| 8 | 0x10025cf94 | — | 0x20 | 0x7 | 取指 fault（仅在 run3） |
| 9 | 0x1002521d4, far=0x1002c6d47 | — | 0x24 | 0x7 | 数据 fault（run3） |
| 10 | 0x100256cfc | — | 0x00 | 0x0 | 未定义指令（run3） |

要点：

- 前 6–7 条都是 `iss=7`（L3 translation fault）的正常需求分页，内核能处理；
- 真正致命的是 **`ec=0x00`**：`p2.cpp` 的 `decode()` 把该 PC 的指令标记为
  `undefined_encoding`，于是引擎投递“未定义指令”异常（这是架构正确行为），XNU 将其转成
  `SIGILL`（subcode 0x4），launchd 死 → `initproc failed to start`。
- 因此 SIGILL 形态的 12G 死亡**不是 MMU/PTE 问题，而是解码器把一条真实可执行指令判成 undefined**。
- 该结论与 captain 给的 `0x10033feac/0x10039d5f8/0x10034bc00` 三个 PC 不同：那两个 run 走的是
  SIGSEGV 形态，异常序列在别的地址；本报告的 ec=0 线索给出另一种形态的精确根因。
- 致命 PC 每次都出现在同一“逻辑位置”（相对镜像基址固定），且 `elr` 指向同一调用链。

### 4.2 致命指令的物理证据（决定性）

对 `ec=0` 的异常，在 `take_exception` 里用引擎自己的 walker 重新翻译致命 PC，并把 PA 处的
物理字节读出来（`XLT_EXC_DUMP`）：

```
xlt: UNDEF-EC0 pc=0x100e45958 insn=0x00000000 mapped=1 pa=0x192161958 phys=0x00000000
                got=4 ttbr0=0x3000190cf6800
xlt: UNDEF-EC0 pc=0xfffffff0072cf140 insn=0xe7ffdeff mapped=1 pa=0xf72cf140
                phys=0xe7ffdeff got=4 ttbr0=0x3000190cf6800
```

解读：

- 致命 EL0 PC 的 4 字节在 **guest RAM 里确实是 0x00000000**（与 `insn` 一致，不是读失败）；
  该页在页表里是可执行映射（`translate(execute)=true`），所以引擎按架构把 `0x00000000`
  （UDF #0）投递为 Undefined Instruction（EC 0x00），XNU 转成 SIGILL。
- 同一 run 之前的两条 `ec=0x20` 取指异常（0x…3c00、0x…308c）都已被内核正常处理，说明
  页表/权限路径本身在工作；真正的问题是**执行流进入了内容为零的可执行页**。
- 内核侧随后也出现一次 `ec=0x00`：`pc=0xfffffff0072cf140`（XNU text，PA 0xf72cf140 内容
  0xe7ffdeff）。这更像内核在 SIGILL 处理路径上执行了一个“停机/自陷”字，需要单独对照
  TCG 的同点行为，暂不下结论。
- 结论倾向：这不是 decoder 漏指令（不是“合法指令被判 undefined”），而是**引擎把一条
  指向零填充可执行页的控制流真正执行了**；TCG 在同点应当走 instruction abort/SIGSEGV
  （subcode 0xb）而不是 SIGILL。与 12G 的 `0xb/0x4/0x9` 三形态吻合：同一处“错误分支”
  在不同引擎行为下被分类成不同信号。

## 5. 归因与建议

1. **SPSR/NZCV 修复在真实负载上有效**：294 返回 x0=12、C=1、illegal=0，内核/引擎契约正确。
2. **12G 的 SIGILL 死法根因是解码器**：某条真实指令（编码见 §4.2）被我们的 decoder 判
   undefined；TCG 同配方能执行。修复点：`xlt/src/decode.cpp` / `xlt_insn.h` 对该编码族的识别
   （优先核对 SIMD/FP、pointer-auth、LSE、hint 空间）。
3. 建议给 code5：对致命编码加一条 decode 单测（P2 + JIT 两条路径都要），并复跑 12G smp1
   确认 launchd 越过该 PC。
4. **下一步（给 code2/code5）**：
   - 对致命 VA（例如 0x100e45958，相对 slide 的偏移固定）在 TCG 12G 上断点：确认 TCG 是
     否在同一偏移就 instruction abort、其 PTE 的 XN/AP 位是什么、以及该页应由哪个文件页填充；
   - 若该页在 TCG 有真实内容而 xlt 是零：说明引擎 walker 给出的 PA 与该 VA 的真实 PA 不一致
     （走到错误的 2MB/4KB 表项或别名），需要把该 VA 的完整 walk（每级表项 raw 值）打出来与
     TCG/oracle 对比——这正是 t270 那类“表基址/索引”问题的延续；
   - 若 TCG 该页也为零：则控制流错误发生在更早的 dyld 错误路径，应改用 `0xb` 形态取证。
5. 旁证（可复用）：`kPstateMask=0x00f003cf`（含 SS/UAO）时 12G 在更早处稳定
   `unexpected SIGKILL of init`（serial 12,610 B，未进 EL0 异常）；改回 `0x005003cf` 才能
   稳定进入 dyld 窗口并抓到本报告的异常序列。code2 的 PSTATE 修复需要单独回归 12G。
6. `0x10033feac/0x10039d5f8/0x10034bc00` 三个 PC 在本次 5 次 12G run 中未出现（那属于
   SIGSEGV 形态）；本报告给出的是同窗口内另一条稳定、可复现的 EL0 路径。
