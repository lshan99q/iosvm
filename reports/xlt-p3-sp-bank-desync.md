# t254 — C3（06b1155）回归根因：SP bank 不同步

结论：C1（SoftTLB 去重）与 Q/pair 向量合并不是元凶；回归来自 C3 的“SP 内联写”优化——它删掉了 `writeRegRef` 中对 `xlt_sp_write` 的调用，使 JIT 块内写 SP 时只更新 `regs->sp`（exit 才落盘），而 `sp_el0`/`sp_el1` bank 拷贝保持陈旧。P2/异常入口/返回的 `save_active_sp()`/`load_active_sp()` 会读取陈旧 bank 恢复 SP，导致内核栈被覆盖、ret/BLR 跳到垃圾地址（0x580、0x10624dd3 等），并触发 invalid kernel stack pointer / ml_get_interrupts_enabled 断言。

## 代码路径
- `xlt/src/lift.cpp` `setSPV()` → `storeSP()` 写的是块内 alloca（`a_sp`），C3 删除了每写调用 `xlt_sp_write`。
- `xlt_sp_write` → `p2_sp_write` → `P2Engine::Impl::sp_write()`：`regs->sp = value;` + 更新 `sp_el0`/`sp_el1`（`uses_sp_elx()` 选 bank）。
- 异常入口/返回：`p2.cpp` `save_active_sp()/load_active_sp()`（1177-1184、1526）→ 使用陈旧 bank → SP 错。

## 修复（已验证）
在 `emitFlushHotRegs()`（JIT 返回 dispatcher 的必经收尾，3 个 site 共用）里：若 `r.sp_written` 则调用 `xlt_sp_write(cur_sp)` 而不是裸 `CpuRegs.sp` store。

```cpp
auto emitFlushHotRegs = [&]() {
    if (r.sp_written && r.a_sp != nullptr) {
        Function *sf = declFn(r, "xlt_sp_write", r.B.getVoidTy(), {i64T(r)});
        r.B.CreateCall(sf, {cur_sp});
    }
    r.B.CreateAlignedStore(cur_sp, cpuField(r, (unsigned)offsetof(CpuRegs, sp)), Align(8));
    ... x0..x3 stores ...
};
```

成本：每块一次 helper 调用（仅 sp_written 块）。也可保留按写 helper（`XLT_SP_HELPER=1`）作为诊断 gate。

## 证据（/data3/xlt-logs/t254/）
| 变体 | 结果 |
|---|---|
| D3599 基线（06b1155，无修复） | 6 次：2×6006「block 0xfffffff0074615dc returned no successor」、3×~22.7k「Kernel instruction fetch abort at pc=lr=0x10624dd3/0x580」、1×21.5k machine_routines.c:2168 |
| `XLT_SP_HELPER=1`（恢复每写 helper） | 2/2 越过 launchd 进入用户态（memory: free 1763… 循环），0 panic，rc=124 超时 |
| 补丁版 `cf1b6aba…`（无 env gate） | 2/2 进入用户态，0 panic，900s 超时仍稳定运行（fixA/fixB，8,776 B+） |
| E53（53d4902+divfix，无 C3） | 1×27.5k skywalk 断言、1×6006 |
| F（C0+divfix b0c6486） | launchd 后挂起（9,766 B，rc=124） |

注：早期 fix1/fix2 实验用的是未重链的旧 QEMU 二进制（`libxlt.a` 未重建；`XLT_SP_HELPER=` 空值仍启用 gate），修复补丁以 `xlt/qemu/build-xlt.sh` 全量重建后为准（新二进制 sha `cf1b6aba…`）。

## 残余问题
- 无 gate 的旧二进制（fix2）在 userspace 运行一段后仍偶发 `machine_routines.c:2168 ml_get_interrupts_enabled() == FALSE`（21.5k）；修复版本轮 2/2 未复现，但需更多轮次确认。该断言与 SP bank 无关，属后续独立排查项（PSTATE/DAIF 或计时器路径）。
- `block 0xfffffff0074615dc returned no successor` 在修复后未再出现。

## 产物
- 修复树：`/data2/xlt-work/t258/D3599`（worktree 06b1155+divfix+补丁；未提交）
- 二进制：`/data3/xlt-work/t258-d3599/qemu-8.2.2-xlt-build/qemu-system-aarch64` sha256 `cf1b6aba…`
- 日志：`/data3/xlt-logs/t254/{fixA,fixB,fix1,fix2,sp1,sp2,e2,...}`

建议：把上述 3 行补丁作为 C3 的修复提交（`fix(xlt): sync SP bank on block exit`），随后 7G×3 + `make -C xlt test` 复验。
