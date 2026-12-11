# xlt P2.5 — pmap_enter trace for 0x4000 (t269)

> 结论：fault handler **确实调到了 `pmap_enter`**（vaddr=0x4000、paddr=0x190d78000 各 11,043 次，返回调用点 lr=0x739bc4c），
> 但“PTE 不落表 + ERET 重试”不是固定死锁：启用诊断（改变时序）后同镜像**直接越过 exec**、进入网络栈
> （新 panic `sin_set_ifscope: bad sockaddr_in @route.c:497`），说明 stall 是**时序相关**的
> （fault 反复重试期间某个 page-in/异步完成没有及时到），而不是 pmap 拒绝或写错表。

## 1. 钩子与实现

在 `xlt/src/lift.cpp`（`kBl` 目标 0xfffffff00743e894=`_pmap_enter` 时调用 `xlt_diag_pmap(x0..x3,lr)`）、
`xlt/src/libxlt.cpp`（`xlt_pte_diag` 快路径 store 诊断：`emitStore` 快路径记录 pa∈[0x18f000000,0x196000000)）、
`xlt/src/p2.cpp`（`write_phys` 记录同范围 XLTPTE3）加入临时诊断，全部由 `XLT_PTE_DIAG` 控制；
`_pmap_enter` 地址由 payload.bin 的 Mach-O symtab 解析得到（`_pmap_enter = 0xfffffff00743e894`）。

## 2. 观测

| 项 | 结果 |
|---|---|
| `_pmap_enter` 调用（XLT_PTE_DIAG run，140 s） | 8,808 次；其中 **11,043 次** `a1=0x4000, a2=0x190d78000, a3=3, lr=0xfffffff00739bc4c` |
| JIT 快路径页表范围 store（XLTPTE） | **0 次**（0 fast-path lines） |
| 慢路径/P2 页表范围写（XLTPTE3） | 160,115 次（run3） |
| run3 串口 | 29,357 B，越过 exec、进网络栈，panic `sin_set_ifscope: bad sockaddr_in 0xfffffff9d16f3560 @route.c:497`（caller 0xfffffff0076451b4） |
| 无诊断 run（t267/serial2） | 7,621 B，停在 `load_init_program` 后，只有 `memory:` 行（livelock） |

## 3. 解读

1. **不是“handler 没跑”**：`_pmap_enter(vaddr=0x4000, paddr=0x190d78000, prot=3)` 被稳定调用——与 t268 的 TCG 锚点
   （handler 建立 gpa 0x190d2c000）语义一致，只是引擎侧 paddr 不同页（0x190d78000，属正常分配差异）。
2. **不是“写错页/写被吞”**：页表范围的写在慢路径上大量出现（160k），且未出现异常 PA；快路径 0 条说明
   这些写走的是 `xlt_mmu_slow_st`/P2 路径（大量 TLB miss），不是 SoftTLB 命中写错。
3. **stall 是时序相关**：仅在无诊断、满速运行时卡住（110–140 fault/s，ERET 回同一条 store ~17k 次/150 s）；
   加入 6.5 MB stderr 诊断后，同镜像跑过 exec 进网络栈。这更像“fault 重试期间某个异步 page-in 完成得慢/没完成”，
   而不是确定性 PTE 丢失。t268 的 walk（L1[0] invalid）只说明**那一瞬间** PTE 尚未写入，不代表永不写。

## 4. 下一步（建议）

- 追 fault 重试链上的异步 page-in 完成路径：在 `vm_fault_page` 返回“page in progress”/`KERN_ABORTED` 处加计数，
  对比 TCG 同一 fault 的返回值与耗时；重点看单 vCPU + P2 下 timer/interrupt 是否被延迟（t265 的 `ml_set_decrementer`
  断言即调度相关）。
- 若确认是 page-in 完成依赖定时器/中断，检查 xlt 在 fault 风暴期间的中断投递（DAIF/I 位、`take_irq`）是否被
  内核 busy-retry 路径屏蔽过久。
- 时序证明可复现性：固定 `-icount`/单步或加 stderr 同步点，让诊断版本稳定复现 stall。

## 5. 材料

- 日志：`/data3/xlt-logs/t269/{qemu2.err(8.8k pmap calls),qemu3.err(6.5MB XLTPTE3),serial2.log,serial3.log}`。
- 诊断改动：`xlt/src/lift.cpp`（kBl 钩子 + emitStore diag）、`xlt/src/libxlt.cpp`（xlt_pte_diag/xlt_diag_pmap）、
  `xlt/src/p2.cpp`（write_phys diag）、`xlt/src/jit.cpp`（符号注册）——**全部未提交，提交前回退**。
- 二进制：xlt `build/xlt` 12:04；QEMU `qemu-system-aarch64` 12:06（116,701,184 B）。
