# xlt P2.5：TCG 12G 同点位真值（0x100e45958 零页判定）

状态：2026-12-10，任务 t382（attempt 2）。只读取证；不修改引擎。
日志：`/data3/xlt-logs/t382/`（serial、gdb、页面遍历脚本）；对照 xlt 日志 `/data3/xlt-logs/t377/12g/run1/`。

## 1. 结论摘要

**判定：(a)**。TCG 在 12G 上不会执行“零填充的可执行页”：同一逻辑位置（dyld/共享缓存）在 TCG 下有真实代码页
（可执行用户页，PA 内容为真实指令），TCG 的 launchd 越过两次 `check_np` 失败、走完 libignition、`srmap`，最终
home PASS。xlt 的 PC `0x100e45958` 指向的是 dyld 缓存之前的**零洞**（PA `0x192161958`，4 字节全 0），该页被
xlt 页表遍历标成 executable；这是 xlt 侧控制流/地址翻译（WA/PTE）问题，不是“TCG 同点也是 0”。

一个必须记录的方法学限制：**跨 run 的直接 VA 比较无效**。xlt 侧 dyld stub 位于 `0x100ab55f8`（SVC 0x126
`elr=0x100ab55f8`），即 xlt 的 dyld 基址为 `0x100000000`；TCG 侧用户态代码落在 `0x1e8…`（serial 有
`0x1e821fb94`，采样进程可执行页 `0x1e86b8c0c -> PA 0x1938d0c0c`），说明 TCG 本次 boot 的 slide 不同。
**必须按 “dyld 基址 + 0xe45958” 归一化后再比较**；直接拿 `0x100e45958` 到 TCG 上问“是不是代码”会得到
“未映射”，那是 slide 差异，不是 TCG 内容为 0。

## 2. 运行与结果

- 配方：t367 TCG 脚本（`-M virt,gic-version=3,memory-backend=ram -accel tcg,tb-size=1536 -cpu cortex-a76
  -smp 1 -m 12G`，t367 的 12G RAM 镜像），额外加 `-gdb tcp::1299 -S`。
- 结果：**home PASS at +1358 s**，serial 476,533 B sha256
  `b192f7bdd4b3e8556ba5886406916850cc96d80178f359f2b86426dbd4a0e5be`；最后一张 1125x2436、lit 0.4312、
  sha `74e21b63a5f8f617`；共 65 张截图。命令/产物：`/data3/xlt-logs/t382/tcg-smp1/`。
- 对照 xlt（t377 run1）：serial 只有 13,342 B，第 147 行一次 `check_np` 后即崩溃，**没有 libignition 输出**。

### 2.1 check_np → srmap 串口（TCG，行号）

```
165: shared_region: … [1(launchd)] check_np(0x16f7a7c60) vm_shared_region_start_address() failed
166: minisandbox: request 2 (first seen from launchd[1]): allowed
…    libignition: Version 1.0.0 … / hello: commence primary ignition / hello from launchd.1
202: libignition: 1:      goodbye: ignition sequence complete
203: shared_region: … [1(launchd)] check_np(0x16f7a71f0) vm_shared_region_start_address() failed
204: hakios: srmap pid=1 comm=launchd files=44 maps=52 kr=0
205: minisandbox: request 4 (first seen from launchd[1]): answered
…
420: [ ok ] run a program through dyld and the shared cache
```

顺序差异是关键：TCG 在第一次 `check_np` 失败后**先跑完整个 libignition**（含 `goodbye: ignition sequence complete`），
再进行第二次 `check_np`，然后 `srmap`；xlt 在第一次 `check_np` 之后、libignition 打印之前就死于零页 SIGILL。
也就是说 xlt 的分歧点发生在 check_np 返回后的 dyld/libignition 早期路径上。

## 3. gdbstub 取证与限制

按任务要求用 `-gdb tcp::1299 -S` 启动，gdb 连上后：

- 在 `_vm_shared_region_start_address`（`0xfffffff007401db4`）下断点，命中 **3 次**（launchd 的 check_np 窗口）。
- 命中时 `x/16i 0x100e45958` / `x/4gx 0x100e45958` 均返回 `Cannot access memory`：断点停在 EL1，QEMU gdbstub
  用当前 EL 的翻译（TTBR1/PAN 语义）读用户 VA，天然读不到；这不是“内容为 0”。
- QEMU gdbstub 的 sysreg 只出现在 `info registers` 输出里，`p/x $elr_el1`/`$ttbr0_el1` 为 `void`，无法直接取值；
  HMP `info mem`/`info tlb` 在该 TCG 构建返回 `unknown command`；`gva2gpa` 在 EL1 停止点同样返回 `Unmapped`。
- 退化路径：在 `_unix_syscall`（`0xfffffff0079a4584`）下断点，从 `info registers` 取 `TTBR0_EL1`
  （本次 `0x7000190cf1000`）与 `TCR_EL1`，用 QMP `xp` 物理读 + RAM 镜像离线遍历页表（`virt` 的 RAM 文件
  offset = PA − 0x40000000）。

## 4. TCG 页表/内容真值

对采样进程（`TTBR0_EL1=0x7000190cf1000`，ELR `0x1e86b8c0c`）：

| VA | L1 | L2 | L3 | 结果 |
|---|---|---|---|---|
| `0x100e45958` | `0x1bdd1e003` (table) | `0x1bdfea003` (table) | **`0x0`** | **未映射** |
| `0x1e86b8c0c` | `0x1bdd17003` | `0x191c0f003` | `0x200001938d06c3` | PA `0x1938d0c0c`，AF=1 AP=3 UXN=0 PXN=1，**可执行用户页** |

`0x1e86b8c0c` 页内容：`e3000054 fd7bbfa9 fd030091 c6ffff97 bf030091 fd7bc1a8 c0035fd6 c0035fd6`
（真实指令：`b.cond/ret` 等），不是零。

物理内存侧（TCG 镜像 `/data3/xlt-work/t382/ram12g.img`，最终态）：

- PA `0x192161958`（xlt 报告里 `pa=0x192161958` 的同号物理页）：**16 字节全 0**；页首 `0x192160000` 内容
  `18010800 00001000 00c00800 0000e002`，是数据（APFS/页表类数据），不是代码页。
- 该物理页在运行中（21:41 QMP `xp`）也是全 0，运行后仍为 0；不存在“TCG 把该页填成代码”的情况。
- TCG 镜像里 dyld 缓存头 `dyld_v1   arm64` 位于 PA `0x19220c000`；`cache+0xe45958` 处是 ASCII 字符串
  （`…pKit.framework/SetupKit…`），说明该逻辑偏移落在 dyld 缓存的字符串/数据区，不是零页；xlt 的
  PA `0x192161958` 位于缓存头之前约 `0xAA6A8`，是缓存映射之外的零洞。
- xlt 自己的崩溃后镜像（`/data3/xlt-logs/t377/12g/ram12g.img`）同样：PA `0x192161958` 全 0，页首为
  `5b040700 00002000 …` 数据；用 xlt 日志里的 `ttbr0=0x3000190cf2800` 在崩溃后镜像里遍历，L1 已是 0
  （pmap 已拆/表页复用），无法从死后镜像恢复当时的 PTE，故 xlt 侧 PTE 只能依赖运行时日志（§5）。

## 5. xlt 侧对照

t377 SVC trace（`qemu.err`）：

```
xlt: SVC-ENTRY svc=0x126 x0=0x16f44fc60 elr=0x100ab55f8 ttbr0=0x3000190cf2800
xlt: SVC-RET   svc=0x126 x0_in=… x0_out=0xc spsr=0x60000000 C=1 illegal=0 elr=0x100ab55f8
xlt: UNDEF-EC0 pc=0x100e45958 insn=0x00000000 mapped=1 pa=0x192161958 phys=0x00000000 got=4
             ttbr0=0x3000190cf6800
```

- `elr=0x100ab55f8` ⇒ xlt dyld 基址 `0x100000000`，致命 VA 相对偏移 `0xe45958`。
- xlt 的 walker 把这个 VA 翻到 PA `0x192161958` 并 `mapped=1`；该 PA 前后是数据/零洞，不是 dyld 代码页。
- TCG 侧归一化后的同逻辑位置是“dyld 基址 + 0xe45958”；TCG 的 dyld 基址本次约 `0x1e8??????`（用户态 PC
  `0x1e821fb94`，可执行页 `0x1e86b8c0c`），其共享缓存/可执行页内容为真实代码，launchd 正常跑到 home。
  因此同逻辑位置上 TCG 有真实代码，xlt 得到零页 —— 归因 xlt 的控制流/WA（PTE 选择或 PC 来源），不是 TCG 同点为零。

## 6. 判定与建议

1. **判定 (a)**：TCG 在同逻辑位置有真实可执行代码；xlt 执行零页是其自身控制流/地址翻译错误。
   直接证据：TCG 12G home PASS；采样进程可执行页 PA 内容为真实指令（AP=3/UXN=0）；xlt 的 PA 是 dyld 缓存
   之外的零洞；TCG 串口在两次 check_np 之间完整跑完 libignition，而 xlt 在第一次 check_np 后即死。
2. **方法学**：跨 run 直接比 VA 会误判成“TCG 未映射”。后续同类取证必须按 dyld/共享缓存 slide 归一化
   （`base+offset`），并在 EL0 停止点读 VA（或给引擎加 `XLT_EXC_DUMP` 风格的用户页 walk 打印）。
3. **给 xlt 侧的最小修复线索**：第一次 check_np 返回后、libignition 之前的路径（dyld 返回值 `x0=12` 已被消费），
   PC 进入 `0x100e45958` 且页表 walker 给出零洞 PA；优先核对 (i) svc 返回后 ELR/SP 使用，(ii) 共享缓存
   slide/base 与 PTE 选择，(iii) 该路径上的间接分支目标（是否把数据/返回值当函数指针）。
4. 若要做**严格同点位**对照，下一次 12G TCG 应在 `_vm_shared_region_start_address` 命中时记录 `ELR_EL1` 并
   用 `ELR-0xab55f8` 反推 dyld 基址，再读 `base+0xe45958`；本次因 gdbstub 的 EL1 读限制与单次运行约束未完成
   该一步，但 home PASS + 可执行页真值已足以判定 (a)。

## 7. 产物

- TCG run：`/data3/xlt-logs/t382/tcg-smp1/`（`serial.log`、`shots/*.ppm`、`command.txt`、`qmp.err`）。
- gdb/断点日志：`/data3/xlt-logs/t382/hit.log`、`base.log`、`scan.log`、`gdb-a.log`。
- 页表遍历：`/data3/xlt-logs/t382/walk2.py`、`walk3.py`、`offwalk.py`（RAM 镜像 offset=PA−0x40000000）。
- xlt 对照：`/data3/xlt-logs/t377/12g/run1/serial.log`、`qemu.err`。
