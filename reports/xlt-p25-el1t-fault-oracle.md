# t332 — EL1t demand-fault TCG oracle

目的：给 xlt 的 EL1t lazy-fault 路径一个 TCG 真值，覆盖 7G 内核 `_skmem_sysctl_init+0x18`
的同一现场、handler 入口状态、前 20 条指令、建页表写点、ERET 返回，以及最小 EL1t
lazy-fault fixture 和“handler 内再次 fault”对照。

## 1. 环境

- TCG：`/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`
- 固件：`/home/lshan/xlt/p2-fixtures/boot/images/efi64.fd` + 干净 vars；ESP `/data2/xlt-work/t133/esp`；
  XNULOADER payload `0xF0000000`；12G 镜像/7G 桩
- TCG 命令（7G）：`-M virt,gic-version=3 -cpu cortex-a76 -smp 1 -accel tcg,tb-size=384 -m 7G
  -kernel QEMU_EFI_64M.fd -serial ... -S -gdb tcp::1262 -qmp unix:/data3/xlt-logs/t332/qmp.sock,server,nowait`
- gdb：`gdb-multiarch` 单寄存器 `info registers SPSR_EL1 ELR_EL1 SP_EL0 SP_EL1 ESR_EL1 FAR_EL1`
  （gdb13 一次读多系统寄存器会串位，gdb14 单读正常；pmemsave+离线解析页表可靠）
- 脚本/日志：`/data3/xlt-logs/t332/{run_tcg.py,t332b.py,prep_watch.py,chk.py,gdb2.log,gdb3.log,gdb4.log,t332.log,t332b.log}`

## 2. 7G 内核 EL1t demand fault（TCG）

断点 `_skmem_sysctl_init+0x18`（`0xfffffff0076f76c8`，`str w8,[x0]`, w8=3），第一个 7G 命中：

| 项 | 值 |
|---|---|
| PSTATE.SP / SPSel | 触发时 EL1t（SP_EL0 当前），SPSR_EL1=0x60400204（EL1t, D=1, Z=1, C=1） |
| VBAR / vector | VBAR_EL1=0xfffffff007459000；入口 `0xfffffff007459000: b 0xfffffff00745a000`（EL1t 同步，VBAR+0x000） |
| handler 入口 | `el1_sp0_synchronous_vector_long` @ 0xfffffff00745a000；运行时 PSTATE=0x4003c5（EL1h，SPSel=1） |
| SP | handler 用 SP_EL1=0xfffffff905b7c000（本 run；另一 run 0xfffffff91237c000）；SP_EL0=0xfffffff9c783bc10 |
| ESR_EL1 | 0x96000047（EC=0x25 data abort, WnR=1, DFSC=7 translation fault level 3）；另一 run 同指令为 0x96000046（level 2，取决于当时页表层级） |
| FAR_EL1 | = x0 = 0xfffffff1c0000000（本 run）/ 0xfffffff8f8318000（另一 run），即被写对象 |
| ELR_EL1 | 0xfffffff0076f76c8（原指令） |

handler 前 20 条（TCG gdb 反汇编，地址精确）：

```
0xfffffff00745a000: stp  x0, x1, [sp, #-16]!
0xfffffff00745a004: mrs  x1, esr_el1
0xfffffff00745a008: tbz  w1, #31, 0xfffffff00745a0b4
0xfffffff00745a00c: stp  x2, x3, [sp, #-16]!
0xfffffff00745a010: and  x1, x1, #0xfc000000
0xfffffff00745a014: mov  x2, #0x98000000
0xfffffff00745a018: cmp  x1, x2
0xfffffff00745a01c: b.eq 0xfffffff00745a068
0xfffffff00745a020: mov  x2, #0x94000000
0xfffffff00745a024: cmp  x1, x2
0xfffffff00745a028: b.ne 0xfffffff00745a0b0
0xfffffff00745a02c: mrs  x0, sp_el0
0xfffffff00745a030: mrs  x1, tpidr_el1
0xfffffff00745a034: ldr  x2, [x1, #344]
0xfffffff00745a038: sub  x3, x2, #0x4, lsl #12
0xfffffff00745a03c: cmp  x0, x2
0xfffffff00745a040: b.ge 0xfffffff00745a04c
0xfffffff00745a044: cmp  x0, x3
0xfffffff00745a048: b.gt 0xfffffff00745a0b0
0xfffffff00745a04c: ldr  x1, [x1, #456]
0xfffffff00745a050: ldr  x2, [x1, #24]
```

路径与写点：

```
vector 0x7459000 (b 0x745a000)
  -> 0x745a000 el1_sp0_synchronous_vector_long
  -> 0x745abe0 _sleh_synchronous          (lr = 0x745a5a4)
  -> 0x743c6f0 _pmap_enter_options_internal (lr = 0x743e9a8)
  -> 0x743e3c8 _pmap_enter_pte            (lr = 0x743d25c)
```

- 故障 VA 0xfffffff1c0000000 的 walk：L1 idx 0xc7 desc=0x380000018fa28003；L2 base 0x18fa28000
  idx 0x0 desc=0x180000018fd1a003（有效 L3 表）；**L3 base 0x18fd1a000 idx 0x0 entry=0**（未映射）。
- `_pmap_enter_pte` 入参：x0=0xfffffff007bb3638（pmap），x1=0xfffffff0b771a000，x2=0xfffffff9c783b238，
  x3=0x60000190b1c603（新 descriptor），x4=VA。
- **页表写点：0xfffffff00743e484 `str x19,[x22]`**（执行后 pc=0x743e488 时被 QMP pmemsave 抓到
  entry 0x0→0x60000190b1c603）；随后 0x743e4a0 `stur q0,[x22,#8]`（soft-PTE/属性）、
  0x743e4a8 `str x8,[x22,#24]`（x8=x19|0x3000）。
- **ERET 返回地址：0xfffffff0076f76c8（同一条被中断指令）**；重试后 `str w8,[x0]` 完成，
  pc 前进到 0x76f76cc，7G 继续到 launchd errno8 panic。

## 3. 最小 EL1t lazy-fault fixture（TCG）

文件：`/data2/xlt-work/t332/{start.S,main.c,link.ld,build.sh}`，构建：
`./build.sh ./lazy.elf`；EL1t 同步向量在 VBAR+0x000，handler 在 EL1h/SP_EL1 上把
`0x70000000` 的 2 MiB block 映射到 `0x40200000`，`tlbi vmalle1; eret` 重试；

- `lazy.elf` sha256 `6e268903227532dcdc9505354df828ae5d2778aff2766fee298d43b9093876f4`
- TCG 命令：`-M virt,gic-version=3 -cpu cortex-a76 -smp 1 -accel tcg,tb-size=256 -m 256M
  -kernel lazy.elf -serial stdio -display none -no-reboot`
- 输出 2/2 一致：231 B，sha256 `d528e50f19d69db22b199cef7a7bed96dafaa21c0dfdd0cc846f7d543848c9fe`

```
t332-el1t-fault-start
faulthandler: far=0x0000000070000000 elr=0x0000000040081140 off=0x0000000000001140 faults=0x0000000000000001 mapped=0x0000000000000001
store: va=0x0000000070000000 pa_val=0x0000000000000332
t332-el1t-fault-ok
```

即：EL1t 下 `str` 到未映射页 → 同步异常到 VBAR+0x000 → handler 建映射 → `eret` 回到
同一条 `str` → 重试成功、值落盘（`pa_val=0x332`）、只 fault 一次。

### handler 内再次 fault 对照（nested.elf）

在 `fault_handler_c` 里先对另一未映射页 `0x71000000` 写一次（此时在 EL1h，向量为 VBAR+0x200）：

- `nested.elf` sha256 `c1706c4184401d141e230b302083bad0730234c0fe769094caaa8349ac203cfa`
- 输出 2/2 一致：122 B，sha256 `89629db48f78846fd3222aef0c737f95673bb2eeffebe7b1967c06db25e73fee`

```
t332-el1t-fault-start
nested: esr=0x0000000096000046 far=0x0000000071000000 elr=0x0000000040080c7c off=0x0000000000000c7c
```

即 TCG 在 handler（EL1h）内 fault 时正常进入 EL1h 同步向量、ESR=0x96000046、FAR=0x71000000、
ELR 指向 handler 内的写指令，不会 panic/halt；与 EL1t 入口（VBAR+0x000）是不同向量槽。

## 4. 对 xlt 的含义

- 7G 的 `_skmem_sysctl_init+0x18` 在 TCG 上是页面未映射的普通 demand fault，**不是 IRQ 恢复丢 x0**：
  fault 时 EL1t、SP_EL0 是内核栈、FAR=x0（新分配对象）、handler 正常建 PTE 并 ERET 重试。
  xlt 在 `irq=2281` 附近把同一 `str` 报成 nested sync（`x0` 仍为合法堆指针）说明它的 EL1t
  异常入口/返回状态保存丢失，使第一次 fault 未被正常处理，而不是页表 walker 错。
- 期望 xlt 行为：保留 SPSR=0x60400204（EL1t）、ELR= fault 指令、在 VBAR+0x000 进 EL1t 同步向量、
  handler 用 SP_EL1 并在 `_pmap_enter_pte` 0x743e484 处写入 descriptor，ERET 回 0x76f76c8。
- fixture 可直接做 xlt 回归：`lazy.elf` 期望 `t332-el1t-fault-ok`，`nested.elf` 期望 nested 行不 panic。

## 5. 限制

- 内核侧两次捕获的 VA/ESR DFSC 因 pmap 状态不同分别为 level 3（0x47）与 level 2（0x46），均为
  translation fault；handler 路径和写点一致。
- 7G 下 gdbstub 单步很慢，写点用“pmap_enter_pte 断点 + pmemsave 监视目标 entry”定位，未逐条
  single-step 整个 pmap（会超时）；写点/descriptor 由 QMP 观测确认。
