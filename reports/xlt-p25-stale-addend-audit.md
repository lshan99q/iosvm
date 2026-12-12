# t381 — 12G 致命零页：SoftTLB stale addend / walker 分歧审计

日期：2026-12-10 · 作者：code4 · 关联：t377（EC=0 诊断）、t375（dyld 窗口）、t270（TTBR0 2 KB 根表）
状态：**结论确定**（stale addend 排除）；后续控制流取证见 `reports/xlt-p25-lastbr-zero-page.md`。
诊断开关：`XLT_MMU_AUDIT=1`（本次新增，未提交）、`XLT_EXC_DUMP=1`。

## 1. 结论

在 12G `-smp 1` 的致命点上，**SoftTLB 里缓存的 PA 与强制重走的页表 PA 完全一致，物理内存就是 0**：

```
AUDIT pc=0x10091d000 insn=0x00000000 tlbhit=1 pa=0x1918a9000
      fresh=1 pa_fresh=0x1918a9000 fsc=0/0 ttbr0=0x3000190cf6800
      ttbr1=0x18fa19000 tcr=0x22a51a251a asid=0x3 gen=24 epoch=18 soft_asid=0x30000000000000/0
AUDIT-PHYS tlb  : 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
AUDIT-PHYS fresh: 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
```

- **排除**：SoftTLB stale addend（旧 TTBR0 物理基+旧 ASID 的 addend 命中）、ASID 槽位残留、ASIDE1/VAE1 漏刷在这一点造成错 PA。若这些成立，`pa` 会与 `pa_fresh` 不同（fresh 是 `translate(..., allow_tlb=false)` 的完整 4 级 walk）。
- **零页来自页表本身**：该 VA 的 PTE present、可执行（内核在 EL0 取指触发的是 ec=0x00 Undefined，而不是 ec=0x20 Instruction abort），PA 的 16 字节全 0。
- **取指环证明是顺序执行落入**：`AUDIT-FETCH` 的 32 条全部连续（0x10091cf94 → 0x10091cffc，函数序言 + 若干 store），下一条就是 0x10091d000 `word=0x00000000`，不是跳转/返回/eret 造成的跳飞。
- 同一 run 内核态也出现一次 ec=0x00 @ `0xfffffff0072cf140`（insn=0xe7deff，PA=0xf72cf140），同样是 tlb 与 fresh 一致——引擎侧取指/译码在该点没有分歧。

因此 t377 的“EL0 执行零页”不是 TLB/页表遍历的缓存 bug，而是 **guest 把 PC 顺序带进了一个 PTE 可执行但内容为零的页**。该页属于哪个模块、为什么 present 但为零，由后续 lastbr 报告追。

## 2. 方法

`xlt/src/p2.cpp` 加三组诊断（仅诊断，最终不提交）：

1. `take_exception()` 收到 `ec==0x00`（Undefined Instruction）时：打印寄存器快照，并对同一地址做
   - `tlb_lookup` 的命中结果 `tlbhit`/`pa`；
   - 强制 `translate(..., allow_tlb=false)` 的 `fresh`/`pa_fresh`；
   - `fsc`（synchronous fault status，两路）；
   - 以及 `ttbr0`/`ttbr1`/`tcr`/`asid`/`gen`/`epoch`/`soft_asid`（低/高半区 tag 中的 ASID 移位）。
2. `read_data()` 按 16 字节 dump 两路 PA 内容（`AUDIT-PHYS`）。
3. `fetch()` 维护 32 条取指环（pc、pa、word、ok），异常时打印（`AUDIT-FETCH`）。
4. `audit_walk_raw()`（二级验证用）：逐级打印 raw 表项、PA、valid/type/AF/AP/UXN——注意早期版本 shift 公式错，已在 21:35 修正为 `shift=12+9*(3-level)`、start level 宽度 `va_bits-shift`。

复现命令（12G smp1，debug 研发内核 + 12G 稀疏镜像 + system.apfs）：

```bash
L=/data3/xlt-logs/t381/run1
truncate -s 12G $L/ram12g.img
dd if=/home/lshan/DSH-desktop/iosvm-work/hakios-xnu-kernel/userland/system.apfs \
   of=$L/ram12g.img bs=1M seek=3008 conv=notrunc status=none
env XLT_EXC_DUMP=1 XLT_MMU_AUDIT=1 \
  bash xlt/qemu/p2/xlt12g-capture.sh --smp 1 --timeout 600 --label audit1 \
  --out $L --ram $L/ram12g.img --qemu /home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64
```

结果：serial 13,232 B、`initproc failed to start (subcode 0x4)`（SIGILL）、串口 sha256 见 run1 日志；
`AUDIT`/`AUDIT-PHYS`/`AUDIT-FETCH` 见 `/data3/xlt-logs/t381/run1/qemu.err`。

## 3. 代码路径审查（为什么“stale”本来也不该是首要嫌疑）

- SoftTLB 条目 = `{va_page, pa_page, 权限, generation, asid}`，tag = `va_page | (asid_for_va(va)<<52)`；
  fill 的 addend = `host->ram + pa_page - ram_base - va_page`，`gen = soft_tlb->tlb_epoch`。
  取指/读写只在 `tlb_lookup` 的 generation+asid+tag 全等时走 addend。
- `TTBR0_EL1` 写（`p2.cpp:2552` 起）：`base_changed = ((ttbr0 ^ value) & 0x0000fffffffff000) != 0`；
  基址变 → `invalidate_tlb_half(false, /*all_asids=*/true, 0)`；ASID-only 变 → 只 `publish_tlb_epoch()`。
  `invalidate_tlb_half`（`p2.cpp:1291`）清 tag 低/高半区，不清 used 位、不 bump epoch（清空后上一条 stale 不会复活）。
- TLBI：`vae1` 按 VA+ASID 选择性清；`aside1` 清该 ASID；`vmalle1` 全清；命中计数 `tlb_fills/tlb_flushes/
  tlb_selective` 在 `--stats` 里。
- 这解释了为什么 run1 的 `tlbhit` 与 fresh 一致：既然没有 base/ASID 复用导致误命中，addend 不可能指错 PA。
- **潜在隐患（非本 bug，但值得修）**：`base_changed` 用 4 KiB 掩码。若两次 TTBR0 的根表基址落在**同一个 4 KiB 页内**
  （2 KB 根表几何下完全可能，例如 `0x…6800` ↔ `0x…6000`，两个 2 KB 对齐基址），本次写不会被判定为 base 变化，
  只 bump epoch（SoftTLB tag 不带 TTBR 基址），旧根表条目理论上可被误命中。建议把判定改为
  `root_table_base(...)` 对齐后的比较，或任何 TTBR0 写入都 flush low half（相对 boot 成本可忽略）。
  这条与 t270 的 2 KB 根表是同一几何来源，属于下一个防御性修复候选。

## 4. 数据摘要（run1，`/data3/xlt-logs/t381/run1`）

| 观测 | 值 |
|---|---|
| 致命 EL0 PC | `0x10091d000`（页对齐，insn=0x00000000） |
| `tlbhit` / `pa` | `1` / `0x1918a9000` |
| `fresh` / `pa_fresh` | `1` / `0x1918a9000`（一致） |
| `fsc` | `0/0`（两路均无 fault；PTE 有效可执行） |
| `ttbr0`（低半区 ASID 槽位） | `0x3000190cf6800`（ASID 0x300, base 0x190cf6800，2 KB 对齐） |
| 物理 16 B（两路） | 全 0 |
| 取指环 | 0x10091cf94…0x10091cffc 连续 32 条，随后 0x10091d000=0 |
| 同 run 内核 ec=0x00 | `0xfffffff0072cf140` insn=0xe7deff PA=0xf72cf140（tlb=fresh） |

## 5. 下一步

1. **控制流取证**（captain 新指令，进行中）：`XLT_LASTBR` 环形缓冲（64 条，from/to/type/x0/x1/x8/x9/x30）
   在零页取指时打印，判定“顺序落入”之前最后一条分支是否被算错（br/ret/eret/svc/IRQ 返回）。
   结果写 `reports/xlt-p25-lastbr-zero-page.md`。
2. 若 lastbr 也证明分支正确，则问题在 guest/内核侧：为什么它会顺序执行到 `0x10091d000`（该页属于哪个模块、
   为什么 present 全 0），交给 TCG 同点对照（t382）。
3. 防御性小修（可独立提交）：TTBR0 base 变化判定按根表对齐；诊断开关默认关闭、不提交。

## 6. 追加 run3/run4 数据（同日 21:40–21:50，同配方）

run3（`/data3/xlt-logs/t381/run3`）：致命点变成**非页对齐**零字取指：

```
AUDIT pc=0x10173973c insn=0x00000000 tlbhit=1 pa=0x1918a173c
      fresh=1 pa_fresh=0x1918a173c fsc=0/0 ttbr0=0x3000190cf2800 asid=0x3 gen=23 epoch=17
```

run4（`/data3/xlt-logs/t381/run4`）：另一种形态，EL0 在 dyld 区连续吃 8 次
`ec=0x20/0x24 iss=7` 的 demand page fault（0x100c83c00、0x100c7308c、0x100c73c04、0x100c74670、
0x100cc313c、0x100c7219c、0x100c7845c、0x100cbf554），第 9 次 `pc=0x100c7cf94` 取到零字：

```
WALK-L3 idx=0x7c pa=0x1921053e0 raw=0x200001918b4ec3  (valid, AF=1, AP=1, UXN=0)
AUDIT pc=0x100c7cf94 insn=0x00000000 tlbhit=1 pa=0x1918b4f94 fresh=1 pa_fresh=0x1918b4f94 fsc=0/0
```

用 RAM 基址 `0x180000000` 回读镜像：`ram12g4.img[0x1918b4000..0x1918b7000]` **整段 20 KB 全 0**
（内存后端文件偏移 = PA − 0x180000000，注意不是 PA 本身）。即该映射的物理页属于一段全零区域，
不是单页页表缺失。

run6（`/data3/xlt-logs/t381/run6`）没有走到零页，而是回到 t372 的 294-ENOMEM 形态：
`ec=0x20 pc=0x10014f5f8` 之后 `ec=0x24 pc=0x100127eac far=0x8 x0=0xc`（把 ENOMEM 当指针用）。

→ 结论不变：**零页点上 TLB 与 fresh walk 一致，排除 stale addend/ASID 复用**；零页来自页表指向的
物理页本身全零，且多为“顺序/短跳转”落入。究竟是哪条分支、寄存器是否被算错，由 `XLT_LASTBR` 取证
（见 lastbr 报告）。诊断开关默认关闭，不提交。
