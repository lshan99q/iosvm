# xlt P2.5 — exec stall timing classification (t270)

> 判定：**IRQ-starved 排除**，**page-in-pending 排除**；最符合“**PTE 被写到另一张页表/被清掉**”。
> `_pmap_enter` 12,000 次全部返回 KERN_SUCCESS（0），对 `a1=0x4000` 的 paddr 始终是 0x190d60000，
> 但当前 TTBR0 指向的 L1 表中 slot（pa=0x190563000）只被写过 **2 次**：一次 val=0、一次 val=0xfffffff409326ff8（present）。
> 说明 12k 次 pmap_enter 绝大多数写的是**另一张表**（或表被切走），walker 用当前 TTBR0 自然一直 invalid。

## 1) pmap_enter 出口返回值

`XLT_PTE_DIAG=1` 下用 kRet 钩子（`pc∈[_pmap_enter, _pmap_enter+0x188)`）统计：
`XLTRETSUM zero=12000 one=0 other=0` —— 每次均返回 0（KERN_SUCCESS），无失败、无重试分歧。
`XLTPMAP a1=4000 a2=190d60000 a3=3 lr=0xfffffff00739bc4c`（789 次采样中 paddr 不变）→ 上游参数稳定。

## 2) PTE 是否真的落表

对当前 TTBR0 表（0x190563000）的写：`XLTPTE3 pa=190563000 size=8 val=0` 与 `val=fffffff409326ff8`（present）。
仅 2 次；而同一时段页表范围写有 7,000+ 条（`pa=19062b358` 1,564 次等，多为其它 VA 的 PTE）。
→ pmap_enter 0x4000 的 PTE 若写入成功，落点不在当前表的 slot 0；与 t268 的 walk 结果一致。

## 3) IRQ 计数

`XLT_IRQ_LIFE=1`：stall 期间 timer IRQ（id=27）持续投递，seq 7,936→8,704（~128/s），
`elr=0xfffffff007464eb0`、`pstate=0x204`（I 未屏蔽，D 已屏蔽，EL1t）→ **IRQ 有投递，不是 IRQ-starved**。

## 4) 旁证

- `-smp 2`：同样 stall（串口 8,446 B，循环 `memory: free 1763…`）→ 多 vCPU 不改变。
- `-icount auto`：QEMU 拒绝（`-icount is not allowed with hardware virtualization`）→ 本 accel 不可用。

## 5) 修复方向

- 在 pmap_enter 钩子里同时打印其 **目标表**（`pmap->pm_tt[0]` PA）与当前 `TTBR0_EL1`，确认二者是否一致；
  若不一致 → 问题是 **TTBR0 切换/上下文切换后 pmap_enter 仍写旧表**（或旧表未同步到新表）。
- 若一致但 slot 仍为 0：找谁在 `pmap_remove/update/page_protect` 之后把 slot 置 0（本 run 中该 slot 的 val=0 写入即可疑点）。

## 材料

`/data3/xlt-logs/t270/{diag2.log,diag2.err(8.1 MB, XLTPMAP/XLTRETSUM/XLTPTE3/P2IRQLIFE),smp2.log,icount.err}`；
QEMU 12:35 116,705,776 B（诊断：kRet pmap retval 钩子、IRQ 周期日志、`xlt_diag_ret` 注册）。
诊断改动未提交，提交前回退。
