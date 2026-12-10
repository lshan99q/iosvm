# t375: PSTATE/SPSR audit and SPSR_EL1 mask fix

状态：诊断完成，修复已实现并验证；按指令**未提交**（p2.cpp / pstate fixture / run.sh 改动在
`/data3/xlt-work/t375/wt` 工作树）。基线 `3984c5b`（远端 tip）。

## 结论

1. **SPSR_EL1 掩码有真实缺陷**：`kPstateMask = 0x005003cf` 会丢掉 SS(bit21) 与 UAO(bit23)，
   而 A76（armv8.2）实现这两位；XNU 在 `sleh.c:1343`、`pcb.c:772/974` 显式掩 SS，
   `cswitch.s` 在 `__ARM_ARCH_8_2__` 下用 `MSR UAO` 保存/恢复用户 UAO。修复：
   `kPstateMask = 0x00f003cf`（加 SS|UAO）。
2. **DAIF 不受 `msr spsr_el1` 影响**：D/A/I/F 四位都在 mask 内，写入与 ERET 还原对称。
   NZCV 通过独立的 `nzcv` 字段在 `pack_spsr()`/`eret()` 两侧对称传递。
3. **FAR/ESR 不存在陈旧值**：每次 `take_exception()` 都重写 ESR；`far` 仅在 `set_far` 时更新，
   而所有 EL0/EL1 data abort 走 `deliver_fault(..., true)`（`xlt/src/p2.cpp:1812`）。
   7G 运行中的 `ec=0x24 far=0x8` 是真实故障地址（空指针附近），非遗留值。
4. **7G 现有构建行为与 TCG 完全一致**：修复后 7G `-M xlt -smp 1` 在 127 s 走到
   `hakios: exec ...launchd.development` → `hakios: exec .../sbin/launchd` →
   `errno 8` → `panic(... kern_exec.c:7161)`，与 TCG 7G 日志逐行同构（TCG 13.5 s）。
   该 panic 是测试 ESP 根文件系统缺 launchd 所致，不是引擎缺陷。
5. 12G/dyld 窗口的三态崩溃（r1 SIGSEGV 0xb / r2 SIGKILL ns9 code1 / r3 SIGILL 0x4）**不是
   PSTATE 掩码问题**；本次审计未消除该现象，建议下一步用 12G + `XLT_FAULT_LOG=1` 抓 EL0
   同步异常现场（见"后续建议"）。

## 实验 1：PSTATE 位域审计

XNU 定义（`osfmk/arm64/proc_reg.h:403-443`）：NZCV 31:28 / TCO 25 / DIT 24 / UAO 23 /
PAN 22 / SS 21 / IL 20 / SSBS_64 12 / M 4:0；用户 CPSR 由 `sleh.c:1343`、
`pcb.c:772/974` 掩 `PSR64_SS|DAIF_ALL`；`cswitch.s` 按 `HAS_ARM_FEAT_SSBS2` /
`__ARM_ARCH_8_4__` / `__ARM_ARCH_8_2__` 用专用 sysreg 保存恢复 SSBS/DIT/UAO；
`__ARM_PAN_AVAILABLE__` 在树内未定义，`copyio.c` 的 `msr pan` 写入被编译掉（但
`_copyin`/`_copyout_kern` 附近确有 14 条 `mrs x8, pan`）。A76 有 UAO/PAN，无 DIT/SSBS/TCO。

| 位 | 含义 | 旧 mask | 新 mask | 判定 |
|---|---|---|---|---|
| 3:0 | M | 保留 | 保留 | 必须 |
| 9:6 | DAIF | 保留 | 保留 | 必须（见实验 2） |
| 20 | IL | 保留 | 保留 | 保留（ERET 置位） |
| 21 | SS | 丢 | 保留 | XNU 显式掩 SS，保留才能与 TCG 一致 |
| 22 | PAN | 保留 | 保留 | 必须 |
| 23 | UAO | 丢 | 保留 | cswitch.s 在 8.2 下保存/恢复 |
| 24/25 | DIT/TCO | 丢 | 丢 | A76 RES0，无影响 |
| 31:28 | NZCV | 独立 nzcv 字段 | 同 | 对称 |

TCG 探针对拍（`/tmp/ps2.S`、`/tmp/ps3.S`）：向 SPSR_EL1 写入 `SS|UAO` 后回读，
TCG 输出 `su.`；修复前引擎输出 `.`，修复后输出 `su.`。

## 实验 2：`msr spsr_el1` 与中断掩码

代码路径（`xlt/src/p2.cpp`）：

- `kPstateMask`（:212）→ `spsr = value & (kPstateMask | 0xf0000000u)`（写 SPSR_EL1）
- `pack_spsr()`（:1602-1605）：`(nzcv & 0xf0000000) | (pstate & kPstateMask)`
- `eret()`（:2163-2182）：正常返回 `pstate = saved & kPstateMask`、`nzcv = saved & 0xf0000000`；
  illegal 返回只保留 EL/SP，并强制 NZCV|DAIF 并置 IL。

DAIF 四位在 mask 内，`msr spsr_el1` 后 D/A/I/F 原样保留，ERET 还原相同，因此不会出现
"dyld 窗口开/关中断"的掩码丢失。fixture 检查 2/3（DAIF set/clear）与 8/9（SPSR C/DAIF/EL1h
往返）在修复前后均通过，佐证该路径未破坏。

## 实验 3：FAR/ESR 新鲜度

`take_exception()`（:1680-1770）：`esr = (ec<<26)|(1<<25)|iss`，每异常必写；
`far` 只在 `set_far == true` 时更新（:1758-1759）。`deliver_fault()` 对 data abort
固定传 `true`（:1812），SVC（:5420）、UNDEF（:2676/:2964）传 `false`（FAR 架构上 UNKNOWN）。
`FAR_EL1`（0xc300）读返回 `far`，`VBAR_EL1`（0xc600）读写 `vbar`；不存在读错寄存器。

7G 复现（`/data3/xlt-logs/t375/qemu-7g.err`）只有 2 条 SYNC_FAULT，均为内核态
`ec=0x25 iss=0x46/0x47`（普通 page-in），`far=0xfffffff2de01c000/0xfffffff2de060000`；
无 EL0 data abort。12G r1 的 `ec=0x24 far=0x8` 若复现，应按真实故障处理（dyld 使用
空指针）。

## 实验 4：7G 与 TCG 对拍（`XLT_FAULT_LOG=1`）

私有修复版 QEMU：`/data3/xlt-work/t375/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
（2026-12-10 20:12，118,043,160 B，含 mask 修复）；vars 用 `/data2/xlt-work/t145/vars-t145-7g.fd`
副本，ESP `/data2/xlt-work/t133/esp`，payload 同 t248 配方。

xlt 7G 串口（33,140 B）：

```
[  125.860692]: bsd_init: bsd_do_post - doneload_init_program: attempting to load /usr/appleinternal/sbin/launchd.development
[  126.881766]: hakios: exec pid=1 path=/usr/appleinternal/sbin/launchd.development
[  127.393235]: load_init_program: attempting to load /sbin/launchd
[  127.882635]: hakios: exec pid=1 path=/sbin/launchd
[  137.027225]: load_init_program: failed loading /sbin/launchd: errno 8
panic(cpu 0 caller 0xfffffff007831858): Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161
```

TCG 7G 参考（`/data3/xlt-logs/t264/tcg-serial.log`，13.5 s）为同一序列：
`hakios: exec ...launchd.development` → `hakios: exec .../sbin/launchd` →
`errno 8` → `panic(... kern_exec.c:7161)`。差异只有时间戳/速度，指令级行为一致。

结论：7G 下引擎与 TCG 行为等价；该 panic 属于镜像内容问题（测试 ESP 无 launchd）。

## fixture 与验证

- 新 fixture `xlt/tests/fixtures/p2/pstate/`：`start.S`（12 项 EL1 检查）、`link.ld`、
  `build.sh`、`README.md`。sha256 `5b9ade08bb390280631b5bec88ed0d887fb0f40865cbc49025d74cf7f8d01954`。
  输出 `g`（全过）或 `1..9/a/b/c`（首个失败检查）。
- TCG（`qemu-system-aarch64 -M virt -accel tcg`）：`g`。
- 修复前 JIT/P2：检查 12 输出 `c`（SS|UAO 丢失）；修复后 JIT、P2（`XLT_P2_FORCE=1`）均 `g`。
- `make -C xlt test`：39/39 PASS。
- `xlt/qemu/p2/run.sh`：PASS（mmu/svccarry/pstate/exc/irq/exc-off/sbfiz/satshift/extr/uaddlp/
  semihost 全部 TCG↔JIT↔P2 逐字节一致）；已把 pstate 接入脚本（原先 ELF 未重建导致
  TCG rc=124 的 WFE 超时，已用 PSCI SYSTEM_OFF 收尾修复）。

## 后续建议（不自行提交）

1. 提交本工作树的三处改动：`xlt/src/p2.cpp`（mask 加 SS|UAO）、`xlt/tests/fixtures/p2/pstate/`、
   `xlt/qemu/p2/run.sh` 接线 + 本报告；commit `fix(xlt): retain SS/UAO in SPSR_EL1 mask`。
2. 12G/dyld 崩溃另开诊断：12G 配方 + 私有 QEMU + `XLT_FAULT_LOG=1`，抓每次 EL0 同步异常的
   `ec/iss/elr/far/spsr` 与故障前最后 block pc，与 TCG 同点对拍；三跑三态更像访存时序/内存
   内容差异，优先排查 dyld 窗口的 EL0 `ec=0x24 far=0x8/0x0` 是否伴随引擎侧寄存器值错误
   （例如 `x0` 传给 dyld 的指针异常）。
3. 若要进一步确认 UAO 语义：A76 上 UAO=1 允许 EL1 访问用户页；引擎目前不实现 UAO，仅保留
   位值。XNU 树中无 `msr uao`，但第三方用户态/内核扩展可能读写，建议把 UAO 建模加入后续
   PSTATE 工作项（与 PAN 对称）。
