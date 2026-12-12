# xlt P2.5 — walker 表 vs pmap_enter 表（t271，部分结论）

> 结论（部分）：**walker 侧 TTBR0 处理正确**（ASID 掩码 `& 0x0000fffffffff000`，两处取表点都做了），
> 因此“walker 看的表”就是 `TTBR0_EL1` 的值；与 pmap_enter 目标表不一致的原因只剩两种：
> (a) TTBR0_EL1 本身陈旧/被切换成另一张表（kernel 当前 pmap ≠ pmap_enter 的 pmap）；
> (b) pmap_enter 把 PTE 写进了别的 pmap 的页表（t270 已见 0x4000 的 slot 只在 0x190563000 被写 2 次，
>     而 12k 次 pmap_enter 大多写 0x19062b358 等表）。
> 本次未实现 `pmap->pm_tt[0]` 打印（预算耗尽），未完成 (a)/(b) 的区分，故任务标 failed。

## 已核对的代码

- `xlt/src/p2.cpp:1019` `uint64_t table = (use_ttbr1 ? ttbr1 : ttbr0) & 0x0000fffffffff000ULL;`
- `xlt/src/p2.cpp:1125` 同义掩码（`table &= 0x0000fffffffff000ULL;`）
- `p2.cpp:1829-1833` `msr ttbr0_el1` 写入路径：`ttbr0 = value;`（原值保存，包括 ASID）。
- 因此 walker 基址 PA = 0x190563000（对应 TTBR0_EL1=0x1000190563800），与 t270 的 walk 日志一致。

## 下一步（未执行，留给后续任务）

1. 在 `_pmap_enter` 出口钩子里读 `pmap->pm_tt[0]`（arm pmap 结构偏移需从 XNU 源码确认，如 `pmap->pm_tt[0]` 位于 pmap 起始后 0x40 附近），打印目标表基址 PA 与写入 slot 的 PA/值，与当前 `TTBR0_EL1 & 0x0000fffffffff000` 逐次对照。
2. 若不等 → 查 `arm64_thread_exception_return`/`pmap_switch` 路径：TTBR0 是否本应指向 pmap_enter 的表（说明 pmap_enter 用了错误的 pmap 指针）；
3. 若相等 → 在 slot PA 上加写监视，抓把 present 清 0 的 PC（pmap_remove/page_protect/pmap_update）。

## 材料

- 代码：`xlt/src/p2.cpp:1019,1125,1829-1833`。
- 相关日志：`/data3/xlt-logs/t270/diag2.err`（XLTPMAP a1=4000 a2=190d60000、XLTPTE3 pa=190563000 val=0/present、P2IRQLIFE）。
