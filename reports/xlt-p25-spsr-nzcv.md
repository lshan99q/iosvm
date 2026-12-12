# P0：`MSR SPSR_EL1` 丢失 NZCV（syscall carry）修复

- 提交：`64cf29a fix(xlt): preserve NZCV when writing SPSR_EL1`（lshan99q，feat/xlt-translator，父 `8334cd6`）
- 任务：t372；范围：`xlt/src/p2.cpp`、`xlt/qemu/p2/run.sh`、`xlt/tests/fixtures/p2/svccarry/`
- 结论：**引擎的 `MSR SPSR_EL1` 把 NZCV 掩掉了，ERET 后 PSTATE.C 恒为 0；一次修 mask 覆盖解释器与 JIT 两条路径。** 新 fixture 在 TCG / `-M xlt` / CLI(jit,p2) 四路逐字节一致；未修复引擎可稳定复现 C=0。

## 1. 根因

`xlt/src/p2.cpp`（`p2_sysreg_write`）读 `MSR SPSR_EL1`（op0=3,op1=0,CRn=4,CRm=0,op2=0 → 0xc200）：

```cpp
uint64_t kPstateMask = 0x005003cf;      // 注释写着 "including NZCV"，实际不含 0xf0000000
...
case 0xc200:
    spsr = value & kPstateMask;         // ← NZCV 在这一步丢失
```

而返回路径是对称的：

- `pack_spsr()` → `(regs->nzcv & 0xf0000000) | (pstate & kPstateMask)`（异常入口把 NZCV 打包进 SPSR）；
- `eret()` → `regs->nzcv = saved & 0xf0000000`（ERET 用 SPSR 的 NZCV 恢复 PSTATE）。

即：异常入口/出口都按 NZCV 处理，唯独 guest 自己 `MSR SPSR_EL1` 写值被 mask 截断，C 永远回 0。JIT 的 MSR 与解释器共用 `p2_sysreg_write`，一处修全覆盖。

XNU 调用链（arm64 syscall 错误返回）：

- `osfmk/arm64/proc_reg.h:491` `#define PSR64_CF 0x20000000`；
- syscall error 时 `ss64->cpsr |= PSR64_CF`，随后 `osfmk/arm64/locore.s:1011` `msr SPSR_EL1, x2` + `eret`；
- 引擎把 C 清 0 → EL0（dyld `geterrno`）把失败当成功：12G 上 294(ENOMEM) 被当 ok，不调 536，最终 SIGSEGV。

## 2. 修复

```cpp
case 0xc200:
    /* SPSR carries NZCV: XNU's syscall-error path sets PSR64_CF in the
     * saved SPSR and expects ERET to restore it into PSTATE.C. */
    spsr = value & (static_cast<uint64_t>(kPstateMask) | 0xf0000000ULL);
```

只放行 NZCV 四位，其余 PSTATE 位仍按原 mask 过滤；不改变异常入口/出口逻辑。

## 3. 最小 fixture：`xlt/tests/fixtures/p2/svccarry/`

EL0 代码（`.usertext` @ 0x40200000；TCG/xlt 同一 ELF）：

```
40200000: svc  #0          ; case 1: EL1 handler 把 SPSR_EL1 写成 C=1 (0x20000000)
40200004: b.lo case1_fail  ; ← ERET 回到这里的 PC，C 必须为 1
40200008: orr  x2, xzr, #1
4020000c: svc  #0          ; case 2: handler 写 C=0（负例）
40200010: b.hs case2_fail  ; ← C 必须为 0
40200014: orr  x2, x2, #2
40200018: mov  x0, x2
4020001c: svc  #1          ; 回 EL1 报告并 PSCI off
```

- EL1 向量 `sync_lower_el` 保存 x0–x30，`svc_handler_c(esr, elr, guest_x0)` 按 `ESR.EC==0x15 && ISS==0` 写 SPSR（第 1 次 `0x20000000`，第 2 次 `0`）后 `eret`；
- `ISS==1` 打印 `case1/case2/svcs` 与 `xlt-p0-ok|fail`，然后 `PSCI SYSTEM_OFF`；
- MMU：identity 映射 EL1 block（0x40000000）、UART 设备块、L3 两个用户页（code RO / stack RW），TCR.T0SZ=25，SCTLR.M|C|I；EL0 从 0x40200000 进入。

证据（ELR/PC）：`svc` 在 `0x40200000`，ERET 后 ELR/PC = `0x40200004`，该处 `b.lo` 直接依赖 C；第 2 次 ERET 回 `0x40200010` 的 `b.hs`。

输出（109 B，四路一致）：

```
svccarry-start
svccarry: case1=0x0000000000000001 case2=0x0000000000000001 svcs=0x0000000000000002
xlt-p0-ok
```

未修复引擎（同一 ELF，仅回退 mask）：

```
svccarry-start
svccarry: case1=0x0000000000000000 case2=0x0000000000000000 svcs=0x0000000000000001
xlt-p0-fail
```

（case1 的 `b.lo` 走失败分支，`svc #1` 只发生一次 → 稳定的“前/后”对照。）

## 4. 验证

| 项 | 命令 | 结果 |
|---|---|---|
| fixture 双引擎 | TCG `-M virt` vs `-M xlt` | 109 B，`cmp` 一致，`xlt-p0-ok` |
| CLI 双模式 | `xlt/build/xlt run svccarry.elf`（jit/p2） | 与 TCG 逐字节一致 |
| 未修复复现 | 回退 mask 后同 ELF | `case1=0 case2=0 svcs=1`，`xlt-p0-fail` |
| 引擎单测 | `make -C xlt test` | 39/39 PASS，rc=0 |
| P2 六值回归 | `bash xlt/qemu/p2/run.sh` | PASS；`p2-mmu 259 / semihost 19 / exc 419 / irq 316 / exc-off 26 / uaddlp 759` B + `p2-svccarry 109` B，7/7 一致 |
| P1 回归 | `bash xlt/qemu/p1/run.sh` | PASS（parity/determinism/failure） |
| mmu16k | TCG vs xlt | 470 B，sha256 `3e5b9b54…` 一致 |

说明：共享构建目录 `qemu-8.2.2-xlt-build` 链接的是主树 `/home/lshan/iosvm&o/xlt/build/qemu/libxlt.a`；验证前已把 worktree 的新 `libxlt.a` 覆盖过去并 `ninja qemu-system-aarch64` 重链（19:20）。此前 `run.sh` 在 p2-mmu 报告 stderr 属旧库残留（该分支已有的 `xlt: FIRST-EXC` 诊断仅 `XLT_EXC_LOG` 开启时打印），重链后干净。

## 5. 12G 侧预期（交给 exp 验证）

修复后 `geterrno` 应看到 `cpsr.C=1` 并返回 294，dyld 不再把 ENOMEM 当成功；预期 12G 越过当前 `ipc_hash`/dyld 分叉点，行为与同配方 TCG 对齐。验证命令：

```bash
# 12G smp1，独立稀疏镜像，勿与其它 run 并发
truncate -s 12G /data3/xlt-logs/<run>/ram12g.img
qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 12G \
  -object memory-backend-file,id=ram,size=12G,mem-path=/data3/xlt-logs/<run>/ram12g.img,share=on \
  -kernel <payload.bin> -drive file=fat:rw:<esp>,if=none,id=esp0,format=raw \
  -device virtio-blk-pci,drive=esp0 -serial file:<run>/serial.log -display none -no-reboot
```

## 6. 复现（fixture）

```bash
cd <tree>
bash xlt/tests/fixtures/p2/svccarry/build.sh build/fixtures/p2/svccarry.elf
bash xlt/qemu/p2/run.sh          # 含 p2-svccarry 的 TCG/-M xlt/CLI 三路对比
```
