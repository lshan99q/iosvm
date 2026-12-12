# XLT_WSTORE 扩展：PA 级写落地归属 + 设备 DMA 归属 + 16K 页填充图

- 日期：2026-12-12
- 仓库：`lshan99q/iosvm`，分支 `feat/xlt-translator`
- commit：`5d45d6b` (`feat(xlt): attribute RAM writes to PA, writer class and device DMA`)
- worktree：`/data2/xlt-work/excl-a`（私用）；QEMU 私用工作区 `/data2/xlt-work/qemu-va`
- 二进制：`/data2/xlt-work/qemu-va/qemu-8.2.2-xlt-build/qemu-system-aarch64`
  - md5 `2d82fbd222ada3b0e51e9e9a37652c36`
  - sha256 `92a6b0092daef73ec0c62d05e0256ac5eba6e6cd37dd78130874420d94078fad`

## 1. 旧实现的问题

旧环只挂在 `P2Engine::write_phys()`（解释器/MMU slow path），而 JIT 的 fast-path 是在生成的
代码里直接 `store` 到 host RAM 指针，只有跨页/MMU 关闭时才走 `p2_mmu_slow_st`。实测
DMA 填页的样本 ring_hits=0：**任何 JIT fast path 的 store 与设备 DMA 都不可见**，因此
"这块 4K 有数据/是 0" 无法归因。旧环也只有 `{pa,val,pc,size}`，没有 writer 类别和时间戳。

## 2. 新设计（`xlt/src/wstore.h/.cpp`）

`xlt::WStoreLog` 单例：

- 环：256 条 `WStoreRec{pa,val,pc,size,vt,writer,aux}`；`aux` 仅 DMA 记录使用（文件 offset）。
- 页槽：16 KiB 粒度精确哈希表 `page[pa]` 与 4 KiB 粒度 `block[pa]`，记录 count、last writer 类别、last val/size/pc/vt/aux。
- writer 类别：`guest-store`（解释器及默认）、`jit-fast`（生成代码 fast path）、`jit-slow`（`p2_mmu_slow_st` / MMU slow）、`device-dma`（QEMU 设备）。
- 虚拟时间戳：进程内 steady clock（ns），仅用于排序/对照，不与 guest 时间对应。
- 环境变量：
  - `XLT_WSTORE=1`：打开环与页槽（默认关闭，零开销）。
  - `XLT_WSTORE_PA=<hex>`：只记录该 PA 所在的 16 KiB 页（可带 `0x`，低 14 位被掩掉）；隐含打开 tracer。环和页槽都只保留该页，避免刷屏。
  - `XLT_DMA_LOG=1`：设备 DMA 记录（并与 `XLT_WSTORE` 联动：只要 DMA log 开就记录 DMA，即使没有 `XLT_WSTORE`）。
- JIT 侧：`Region::wstore_on` 在编译期决定是否在每条 RAM store 后 emit `xlt_wstore_fast(host_ptr,size,val)`（`xlt/src/lift.cpp` 的 emitStore/emitStorePair/DC ZVA 四个位置），生成代码不查表，tracer 关闭时生产路径保持裸 store。`xlt_wstore_fast` 用 host 指针反查 RAM 区间得到 PA（`p2.cpp::P2Engine::wstore_fast`），并按 size 截断 value。
- 出错 dump：`wstore_dump_page()` 输出（示例）：
  ```
  xlt: WTRACE error_page=0x... pc=... reason=...
  xlt:   block[0] pa=0x... nz_words=512/512 last_writer=jit-fast last_val=... last_pc=... last_size=8 last_vt=... last_aux=...
  xlt:   block[1] ... last_writer=none ...
  xlt:   wring[-1] ...
  xlt:   wring_hits=...
  ```
  `nz_words` 是 4 KiB 块内非零 8 字节字数（512 max）。`last_writer=none` ⇒ 自块创建以来没有任何途经写过（文件 offset/长度截断或 IO 路径漏写）；`last_writer=device-dma` 且 `nz_words=0` ⇒ 设备写了零/写错 offset。

## 3. 设备 DMA 归属（patch `0005-xlt-dma-wstore.patch`）

- 12G 镜像数据经 `virtio-blk-device` 的 FAT ESP 进入 guest；virtual queue 的 read 完成由 QEMU 直接 DMA 写 guest RAM，绕过 translator store 路径。
- patch 在 `hw/block/virtio-blk.c` 的 `virtio_blk_handle_request()` 中 `VIRTIO_BLK_T_IN` 分支记录每个 iovec 段：目标 host 地址（guest RAM 的 PA）+ 长度 + 源文件 offset（`req->sector_num * 512` 起、按段累加）。
- 引擎侧 `xlt_wstore_dma_seg(file_off, gpa, len)` 只在 `XLT_DMA_LOG=1` 时记录；没有 trace 时每次读只有一个可预测分支（静态判断），不改变行为。
- 说明：设备读实际上是 "从文件到 RAM" 的 DMA；patch 记录的是 read 完成后的内存语义（PA=目标、file offset=块设备 offset），因此与 guest store 在同一 PA 视图下可对照。
- 已知边界：若一个 iovec 跨 4 KiB 块，`note_dma` 按起始 PA 归档（环中保留 len），块槽归到起始块；本用例 virtio-blk 的 read iovec 与块边界对齐，不受影响。

## 4. 测试

`xlt/tests/wstore_test.cpp`（59 checks）：环顺序与 newest 语义、writer 类别、16K/4K 槽计数与 last writer、`XLT_WSTORE_PA` 过滤（含无 `0x` 前缀与掩码）、DMA 记录（aux=file offset、零长度丢弃）、`nonzero_words` bitmap 计数、writer scope 嵌套与关闭时不记录。

`make -C xlt test` → 42/42 test binaries pass（含 wstore_test）。

## 5. 使用（code6 实验）

```sh
# 只 dump 0x40004000 所在 16K 页，且开 DMA 归属
XLT_WSTORE=1 XLT_WSTORE_PA=40004000 XLT_DMA_LOG=1 \
  qemu-system-aarch64 -M xlt ... 2>&1 | grep -E 'WTRACE|block\[|wring'
```

- 失败判据：故障 16K 页里 3 个块有数据、1 个块全 0 时，看该块 `last_writer`：
  - `none` → 从未被写：virtio-blk 对该块没有 DMA 覆盖（offset/长度/文件截断/负载问题）。
  - `device-dma` 且 `nz_words=0` → 设备写入零或写错 offset。
  - `jit-fast/jit-slow` 且 `nz_words=0` → guest 自己写零。
- 环中 `wring` 给出该页（或全环）最近 16 条写入的顺序、pc 与类别，用于判断"先 DMA 后覆盖"还是"从未写"。

## 6. 环境注意

- `qemu-8.2.2-xlt-build` 的 build.ninja 里 -I/-L 指向配置时的源码树；拿别人的 build 目录重建会链接到旧 libxlt（本次曾遇到）。需要重建时用私用 `QEMU_WORK_DIR`（如 `/data2/xlt-work/qemu-va`）重新 configure。
- 本 worktree 的 origin/feat 引用曾陈旧：`git fetch origin feat/xlt-translator` 后 reset 到 `a55615b` 再 cherry-pick/合入，或直接 reset 到远端 sha `5d45d6b`。
