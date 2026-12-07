# ENGINE_LOST_PC：调度器丢掉 guest 线程时保留现场（P2.5 / t256）

日期：2026-12-08 · 任务：t256 · 基线：`67505ad`（t259 SP bank 修复之后）

## 问题

JIT/legacy 调度循环里，block 返回 `next == 0` 时原代码只做：

```c
if (next == 0) {
    *error = "block at " + hex(pc) + " returned no successor";
    return -1;                  // 调用者变成裸退出
}
```

调用方（QEMU accel / CLI）把 -1 当成引擎内部错误直接结束，guest 现场（pc、目标寄存器、
x0–x30、sp、nzcv、最近执行过哪些 block）全部丢失。t253 7G 内核跑到
`block at 0xfffffff0074615dc returned no successor` 时就是这样，只能靠串口反推。
`XLT_STOP_PC` 命中同样直接 `break`，没有留下被停住时的状态。

## 设计

- `LibXlt::Impl::LostPc`：事件计数、最后 pc/next、最近 8 条 block 转移环。
  每执行块后 `note(pc, next)`（JIT 与 legacy 两条循环都记）。
- `Impl::report_lost_pc(reason, pc, next, regs)`：向 stderr 打
  `XLT ENGINE_LOST_PC reason=… pc=… next=… sp=… nzcv=…`、x0–x30（每行 4 个）、
  以及 `hist[i] pc=… successor=…`；`stats.lost_pc_events++`（`xlt/src/xlt.h` 的 Stats 新增字段）。
- `next == 0`：改为调用诊断出口后把 guest 干净停机（`halted=1`、
  `exit_code = kDiagHaltExitCode`(70)），不再返回 -1。JIT 循环同时把
  `diag_halted` 置位，让 XLTCACHE 末行照常输出。
- `XLT_STOP_PC` 命中：同一出口，`reason=stop_pc`（halt/中断请求仍走原 break，不刷屏）。
- 不改变正常路径、不改变块翻译/执行语义：改动集中在调度器出口与一个统计字段。

## 验证

```
make -C xlt -j8                     # xlt/build/xlt f3f2fd0c…
make -C xlt test                    # 32/32 PASS（新增 lostpc_engine_test）
xlt/qemu/p1/run.sh                  # PASS
xlt/qemu/p2/run.sh                  # PASS
```

新 fixture `xlt/tests/fixtures/p2/lostpc/`：`_start` 清 x30 后 `ret`，块返回
successor 0。`xlt/tests/lostpc_engine_test` 断言：

1. 退出码 70（诊断停机），stderr 含
   `XLT ENGINE_LOST_PC reason=lost_successor`、`pc=0000000040080000 next=0`、
   `x30=0000000000000000`；
2. `XLT_STOP_PC=0x40080000` 时同一出口，`reason=stop_pc`，退出码 70。

修复前该 fixture 只会得到 `xlt: block at … returned no successor` 与 -1 退出，
没有寄存器/历史；修复后 7G 类故障下一次即可直接看到丢掉线程时的完整现场。

## 后续

该诊断只是安全网，不能治愈块返回 0 的根因（分块/直跳/退出码未归零等）。
7G 再次出现时先看 `XLT ENGINE_LOST_PC hist[]` 的最后几条转移定位产生 0 的块。
