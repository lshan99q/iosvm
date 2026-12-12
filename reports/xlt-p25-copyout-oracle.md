# xlt P2.5 — copyout fault oracle (t268)

> 结论：`__bcopyout+0x1c` 对 user VA 0x4000 的 fault 在 TCG 上**同样发生**（dst 相同、参数相同），
> 但 TCG 的 fault 处理路径**成功建立了 0x4000 的映射**，重试即成功；xlt 的同一路径**始终没有写入 PTE**，
> 于是 ERET 重试 → 再次 fault 的 livelock。上游用户地址计算不是原因，`copyio_recover_table` 语义也不是原因。

## 1. 取证方法

- gdb-multiarch 15.1（已安装），QEMU TCG 7G 冻结启动（`-S`）后 attach：
  ```
  /usr/bin/qemu-system-aarch64 -M virt,gic-version=3 -accel tcg,thread=multi \
    -cpu cortex-a76 -smp 1 -m 7G -net none -S \
    -gdb tcp::PORT -monitor unix:/tmp/sock,server,nowait \
    -drive if=pflash,format=raw,readonly=on,file=/data3/xlt-work/p2-fixtures/boot/images/efi64.fd \
    -drive if=pflash,format=raw,file=<vars copy> \
    -drive file=fat:rw:/data2/xlt-work/t133/esp,format=raw,if=none,id=esp0 \
    -device virtio-blk-device,drive=esp0 \
    -device loader,file=.../payload.bin,addr=0xF0000000,force-raw=on \
    -display none -no-reboot -serial file:tcg.serial.log
  ```
- `hbreak *0xfffffff007464eb0`（`__bcopyout+0x1c`，`stp x3,x4,[x1],#0x10`）；命中后读寄存器、
  `monitor gva2gpa 0x4000`；随后在 0x7464eb4（store 后一条）设断，确认 store 是否直接完成。
- xlt 侧数据来自 t267 的 XLT_ERET_DIAG/XLT_P2_EXC/XLT_WALK_DIAG 诊断（未提交，`xlt/src/p2.cpp`）。

## 2. 寄存器对照（同一点 0x7464eb0）

| 寄存器 | TCG（本次 oracle） | xlt（t267 诊断） |
|---|---|---|
| pc | 0xfffffff007464eb0 | 0xfffffff007464eb0 |
| x0 (src) | 0xfffffff00710f6a5 | 0xfffffff00710f6a5 |
| x1 (dst) | **0x4000** | **0x4000** |
| x2 (len) | 0x1c | 0x1c |
| x3 | 0x7070612f7273752f（"/usr/appa"） | 同值 |
| x4 | 0x6e7265746e69656c（"leniter"） | 同值 |
| x8 | 0x400000 | 0x400000 |
| x9 | 0xfffffff8ff7c0000 | 0xfffffff8ff7c0000 |
| x29/sp | 0xfffffffbc3bafc10 | 0xfffffff9e7063c10（RAM 布局不同，合法差异） |
| x30 | 0xfffffff00744ecf0 | 0xfffffff00744ecf0 |
| 源字符串 | "/usr/appleinternal/sbin/launchd.development"（x0+0x1c 到 0x710f6c1） | 同 |

→ **dst 0x4000 是内核有意为之**（同一调用、同一参数、同一字符串），不是 xlt 独有的上游错值。

## 3. TCG：fault 发生，且 handler 建好了映射

- 在 0x7464eb0 命中时 `monitor gva2gpa 0x4000` → **`Unmapped`**（尚未映射）。
- 随后在 0x7464eb4（store 之后）命中：`x1=0x4010`（已被 stp 后写推进），
  `monitor gva2gpa 0x4000` → **`gpa: 0x190d2c000`**。
- 两条断点之间只隔一条 `stp`，映射却在中间出现 → 唯一解释：stp 触发 fault，内核异常处理
  建立了 0x4000 的映射，再重试时 store 成功（所以 0x7464eb4 被命中、x1 已推进）。
- 之后 TCG 串口继续出现 `hakios: exec pid=1 path=/usr/appleinternal/sbin/launchd.development` 与
  `/sbin/launchd`，最后因 ESP 无 launchd 以 errno 8（ENOEXEC）走 stackshot——与 t267 观察一致。

## 4. xlt：同一 fault，handler 没有建立映射

- 同一时刻 xlt 的 fault 元组：`ESR=0x96000045`（EC=0x25 same-EL DABT、WnR=1、DFSC=5 level-1 translation），
  `FAR=0x4000`，`ELR=0x7464eb0`；与 TCG 硬件语义一致。
- 内核 ERET 回同一条 store（`arm64_thread_exception_return` 0x745a994，SPSR=0x204 EL1t），
  150 s 约 17,000 次——即“handler 处理过、但认为可以重试”。
- 每次 fault 的 `XLT_WALK_DIAG`：当前 TTBR0=`0x1000190563800`（表基 0x190563000），
  `L1[0]=0xfffffff0b6962800`（bit0=0，invalid）；对照 VA 0x57000 的 L1→L2→L3 链完整。
  → **PTE 始终没有被写入**，不是“负项/旧 TLB 命中”。
- TTBR0 交替（0x1000190563800 ↔ 0x18fa18000）、TLBI 全刷（P2 `invalidate_tlb()`、JIT `xlt_tlbi()`）均已核实正常。

## 5. 判定

1. **不是上游用户地址错误**：TCG 在同一 store 上 x1=0x4000，x0/x2/x30 与 xlt 完全一致；0x4000 随后被内核正常映射。
2. **不是 `copyio_recover_table` 语义**：表项覆盖 0x72c9xxx（copyin/out 包装层），不含 0x7464eb0；
   TCG 走的不是这张表的跳转，而是普通 fault → 建映射 → 重试成功。xlt 复现的是这条普通路径，只是建映射没生效。
3. **分歧点在“fault → 映射安装”的内核路径**：xlt 上 handler 运行后 0x4000 的 PTE 仍不存在（L1[0] invalid），
   所以重试必然再次 fault，形成 110–140/s 的 livelock。TCG 同一路径在两条断点间就装好了映射（gpa 0x190d2c000）。

## 6. 下一步（建议）

- 在 xlt 上对一次 fault 做定点追踪：在 `pmap_enter_options` / `vm_fault_page`（t267 采样热点）入口与返回处
  打 lift 钩子，记录 (pmap, vaddr=0x4000, paddr, 返回值, 目标 PTE 的 PA)，对照 TCG 的 `gpa 0x190d2c000`。
  预期能定位到“PTE store 写到了错页”或“pmap_enter 被某检查拒绝”二者之一。
- 若 PTE store 走 JIT 的 SoftTLB 且目标页表页映射陈旧，则属于 P3 范围内应修的 SoftTLB/PMAP 一致性问题；
  若 pmap_enter 被拒绝，则查 pmap 锁/嵌套状态在 xlt 下的差异。

## 7. 复现材料

- 日志：`/data3/xlt-logs/t268/`（`gdb1..gdb6.log`、`tcg3..tcg6.serial.log`、`qemu*.pid`）。
- 关键：`gdb5.log`/`gdb6.log` 含 x1=0x4000、`gva2gpa` 前后对照；`tcg3.serial.log` 含 TCG 到 `hakios: exec` + stackshot。
