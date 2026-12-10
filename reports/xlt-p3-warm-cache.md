# xlt P3 — 7G 热缓存启动测量（Stage 2A）

- 日期：2026-12-10
- 基线：`748b96c`（t380：冷启动 wall 121.3 s / pmap 39.0 s / opt_jit 53.3 s），QEMU
  `/data3/xlt-work/t378/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`，7G 配方见 §1
- 结论：**磁盘缓存把 opt_jit 从 52.8 s 降到 2.5 s，wall 119.7 → 42.6 s，pmap 39.1 → 16.5 s**；
  Stage 2A 目标 pmap < 15 s **差 1.5–2.0 s**，缺口全部落在 UEFI 固件段的执行时间（0–15.5 s），
  不再是编译。附带发现机器侧每轮 200 µs 空转睡眠 ≈ 8 s/boot，以及缓存 key 绑定整机 ELF
  build-id（任何 relink 全失效）。

## 1. 测量方法

- 驱动：`/data3/xlt-logs/t383/run7g.py <tag> <qemu> <img> <budget>`，7G smp1 命令与 t378 一致
  （`memory-backend-file,size=7516192768`、ESP `fat:rw:/data3/xlt-logs/t279/esp`、fresh
  `vars.fd`、`-global virtio-mmio.force-legacy=false`、`-no-reboot`），env：
  `XLT_CACHE_DIR=/data3/xlt-cache-t383 XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=2 XLT_HOST_PROF=1`；
  轮询 serial 记录 marker 时间，同时按 0.5 s 采样 `/proc/<pid>/task/*/stat` 统计宿主 CPU。
- 每次跑前 `cp --reflink=auto /data3/xlt-work/t272-fresh.img /tmp/t383-runN.img`，vars 每次 fresh。
- 缓存目录：`/data3/xlt-cache-t383`（`pack.bin` + `cache.lock`）。
- 注意：测量期间有队友的 7G 12G 实跑（`/data3/xlt-logs/t381`、`/data3/xlt-logs/t382`）并发，
  **引擎 CPU 时间稳定、wall 会抖动**（见 run2 与 run3 的 55.6 vs 44.1 s）。

## 2. 两次对照（同一二进制 A = 748b96c 构建）

| # | 缓存 | wall (s) | jumping | Darwin | **pmap** | launchd | errno8 | opt_jit (s) | disk_hits/writes | 引擎 CPU (s) |
|---|---|---|---|---|---|---|---|---|---|---|
| 1 | 空（冷） | **124.69** | 38.56 | 41.07 | **42.57** | 74.62 | 88.64 | 52.79 | 318 / 9,262 | 86.1 |
| 2 | 热 | 55.58 | 27.04 | 27.54 | 28.55 | 36.56 | 47.07 | 2.54 | 9,142 / 18 | 30.9 |
| 3 | 热 | **44.07** | 16.03 | 16.53 | **17.03** | 25.54 | 35.56 | 2.92 | 9,189 / 8 | 30.4 |

第 1 次（冷）：9,262 个块编译 + 写盘，`pack.bin` 87 MB，`opt_jit_ns=52.79 s`；
第 2 次（热）：9,142 次命中、仅 18 次补写，`opt_jit_ns=2.54 s`。

## 3. 复测（重链接后的二进制 B，外加 cache-off 对照）

重链接一次 QEMU 后缓存整体失效（见 §5），因此 run4 等价于“冷”，run5–7 才是热：

| # | 缓存 | wall | jumping | Darwin | **pmap** | launchd | errno8 | opt_jit (s) | disk_hits | 引擎 CPU |
|---|---|---|---|---|---|---|---|---|---|---|
| 4 | 空（relink 后） | 119.68 | 35.56 | 38.56 | 40.06 | 69.61 | 85.63 | 51.54 | 318 | 84.2 |
| 5 | 热 | 44.07 | 15.53 | 16.03 | **17.03** | 25.04 | 35.56 | 2.66 | 9,187 | 31.0 |
| 6 | 热 | **42.56** | 15.53 | 16.03 | **16.53** | 24.54 | 34.05 | 2.45 | 9,198 | 29.8 |
| 7 | 热 | 42.06 | 15.53 | 16.03 | **16.53** | 24.54 | 34.05 | — | 9,19x | — |
| 9 | `XLT_CACHE=off` | 119.67 | 35.06 | 37.56 | 39.06 | 66.60 | 82.12 | 52.77 | n/a | 84.3 |

- **写缓存开销 ≈ 0**：run4（冷+写缓存）119.68 s vs run9（不写缓存）119.67 s，`opt_jit` 51.54 vs 52.77 s。
- 热缓存三连（run5/6/7）pmap **17.03 / 16.53 / 16.53 s**，wall 44.1 / 42.6 / 42.1 s；
  引擎 CPU 30–31 s vs 冷 84 s（**2.8×**）。

## 4. 若第 2 次仍 > 15 s：拆账（run6，热缓存）

| 阶段 | 区间 (s) | 墙钟 | 该段进程 CPU | 说明 |
|---|---|---|---|---|
| 固件/loader | 0 → 15.53 | 15.53 | 11.3 | UEFI+payload，纯执行 |
| loader → kernel → pmap | 15.53 → 16.53 | 1.00 | 0.7 | 内核早期（`pmap_startup` 前） |
| pmap → launchd | 16.53 → 24.54 | 8.01 | 5.6 | 内核初始化 |
| launchd → errno8 panic | 24.54 → 34.05 | 9.51 | 7.3 | userland 启动到已知 panic |
| panic → 进程退出 | 34.05 → 42.56 | 8.51 | ~0 | `-no-reboot` 后停机/退出 |
| 合计 | | **42.56** | 29.8（引擎）+3.5（主线程） | 引擎空闲 12.7 s |

- `opt_jit` 2.45 s、`translate` 3.5 ms、`disk_hits` 9,198、`recompiles` 404、`promotes` 57。
- **pmap 16.5 s 里 15.5 s 是固件执行**；内核从入口到 pmap 只花 1.0 s。目标 15 s 还差 ~1.5 s，
  只能从固件执行速度里挤，缓存已无空间。
- 引擎空闲 12.7 s ≈ WFI 睡眠 8 s（机器每轮 `g_usleep(200)`，实测约 4 万轮）+ 主线程交接 ~4.5 s。
  冷启动同类空闲 35.4 s（wall 119.7 − 引擎 84.3），其中编译占 CPU 而不是空闲，空闲主要是
  WFI/主线程等待。

## 5. 缓存 key、失效与并发（代码审查 + 实测）

- key = SHA-256(`code_cache_version_tag()` ‖ pc ‖ tier ‖ 配置位 ‖ [非 mmu_on 时 ram_base/size] ‖
  客户代码页 SHA-256 ‖ 附加页摘要)（`xlt/src/jit.cpp:393-410`）。
  - **覆盖引擎版本**：`xlt-ocache-v1|llvm18.1.3|pic-small-6reg|eng=<ELF build-id>`；
  - **覆盖 guest 代码页**：逐页内容哈希 → SMC/IC IALLU 自动失效；
  - 配置位含 `jit_mmu / mmu_on / soft_tlb / chain_state / tlb_state / mmu_mode`。
- **实测失效放大**：`engine_identity()` 取 `/proc/self/exe` 的 ELF build-id
  （`xlt/src/code_cache.cpp:357-369`）。本次只改了机器侧 `hw/arm/xltm.c` 并重链接，缓存命中从
  **9,189 → 318**（run4），87 MB 全部作废。对开发/基准不友好；对 end user 无影响。
- 并发写：`flush()` 用 `cache.lock` 上的 `flock(LOCK_EX)`，`pack.bin` 以 `O_APPEND` 追加，
  每条记录带 CRC32，`open()` 时重建索引（`xlt/src/code_cache.cpp:522-700`）→ 多进程并发写安全；
  进程启动后才写入的条目对本进程不可见（无需可见）。
- stale 风险：版本/页哈希都在 key 里，未发现过期命中路径；`XLT_DUMP_IR`/`XLT_VERIFY_IR` 时
  自动禁用缓存（`jit.cpp:451-454`）。

## 6. 与 TCG 15.86 s 的差距

TCG 15.86 s 到 launchd；xlt 热缓存 24.5 s 到 launchd（pmap 16.5 + 8.0）。差距：
1. 固件段 15.5 s vs TCG 的固件段（约 5–6 s）——逐条执行 + 块调度开销，非编译；
2. 每轮 WFI 200 µs 的固定睡眠（≈8 s/boot）在 xlt 侧被放大，TCG 用真实 halt 唤醒；
3. 内核段 8 s vs TCG ~6 s（SoftTLB/翻译开销）。

## 7. Patch 建议（本次未提交代码）

1. **机器调度器睡眠**（`hw/arm/xltm.c:454` `g_usleep(200)`）：改为按下一个 timer 截止时间
   `qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)` 计算睡眠，或降到 20 µs。预计回收 5–8 s wall。
2. **缓存 tag 拆分**（`xlt/src/code_cache.cpp:357`）：默认用引擎版本常量，`XLT_CACHE_STRICT=1`
   时才叠整机 build-id；或在 build-id 变化时保留旧 tag 目录。避免“改一行机器代码全丢 87 MB”。
3. **热缓存残留重编译**：404 recompiles / 57 promotes 仍耗 2.45 s `opt_jit`；其中 ~350 次
   源于页摘要/epoch 变化后的重编译。建议把 recompile 结果也写缓存（当前 `put` 只在冷编译路径），
   或对 `recompiles` 打点定位（`XLT_CACHE_STATS` 已有计数）。
4. **pmap < 15 s 的下一步**：不在缓存，而在固件执行速度——优先做 block 粒度统计
   （每块 guest insns/host ns）找固件热点，再考虑 tier-0 → O2 的阈值或常见模式模板化。

## 8. 复现

```bash
mkdir -p /data3/xlt-logs/t383
cp --reflink=auto /data3/xlt-work/t272-fresh.img /tmp/t383-run.img
python3 /data3/xlt-logs/t383/run7g.py t383-run-cold <qemu> /tmp/t383-run.img 250   # 第 1 次
cp --reflink=auto /data3/xlt-work/t272-fresh.img /tmp/t383-run2.img
python3 /data3/xlt-logs/t383/run7g.py t383-run-warm <qemu> /tmp/t383-run2.img 250   # 第 2 次
```

原始数据：`/data3/xlt-logs/t383/t383-run*/{result.json,serial.log,stats.log,qemu.err}`。

## 9. 附录：三项修复后的复测（t384）

基线 `123e0ac`，改动三条提交：

| 提交 | 内容 |
|---|---|
| `10d8bbd` | `perf(xlt): sleep until the nearest timer deadline in the main loop`：空闲 `g_usleep(200)` → 默认 20 µs，`XLT_IDLE_US` 可调（1..200），`xlt/qemu/patches/0004` |
| `5391d80` | `perf(xlt): keep the code cache warm across QEMU relinks`：`engine_identity()` 默认返回空（tag 用 `abi=1` 常量），`XLT_CACHE_STRICT=1` 才叠 build-id |
| `eb386ac` | `perf(xlt): cache non-promotion recompiles`：磁盘恢复的对象放进独立 `pinned_rt`（上限 8,192），epoch 回收不删除；`loaded_syms` 用 `kPinnedEpoch` 保留 |

**冷启动（新缓存目录，populate）**：wall 127.68 s、pmap 40.56 s、写入 10,105 条 / 85 MB、
`opt_jit` 68.7 s；本次 guest 比 t383 走得更远（serial 34,529 B，到 kernel panic 的 stackshot），
与 t383 冷启动（119.7 s，7.3 KB）不可直接比。

**热缓存三次**（同一二进制；第二次在**重链接之后**，用于验证 tag 修复）：

| # | 条件 | wall | jumping | **pmap** | launchd | errno8 | disk_hits | opt_jit | d_opt_ms |
|---|---|---|---|---|---|---|---|---|---|
| r3 | 热（重链前） | **28.05** | 14.53 | **15.03** | 18.54 | 21.04 | 9,060 | 1.93 s | 1,926.8 |
| r4 | 热（**重链后**） | 29.05 | 15.03 | 15.53 | 19.54 | 21.54 | — | — | 2,689.9 |
| r5 | 热（主机负载 31） | 45.68 | 19.58 | 20.59 | 29.13 | 33.64 | — | — | — |
| 基线 | t383 热（748b96c） | 42.56 | 15.53 | 16.53 | 24.54 | 34.05 | 9,198 | 2.45 s | 2,451.7 |

- **重链接后仍热**：r4 与 r3 同时段（disk_hits 9,092 / 写入 29），证明 `XLT_CACHE_STRICT` 缺省时
  重链不再丢缓存（t383 时重链后命中掉到 318）。
- **pmap 15.03 s**（t383 16.53 s，−1.5 s），距 <15 s 目标差 **0.03 s**；r4 的 0.5 s 差异与 r5 的
  20.6 s 都出现在主机 `load average 31` 的争用窗口，属噪声。
- **wall 42.56 → 28.05 s（−34%）**：固件段 15.53 → 14.53 s（WFI 睡眠修复），pmap→errno8 也整体前移。
- 缓存命中后的 `d_opt_ms` 仍 1.9–2.7 s（9,060 次 `load_object`），pin 只覆盖 8,192 个块且 4 次
  epoch flush 后仍有未 pin 的对象；同样受主机负载影响。

**回归**：`make -C xlt test` **38/38 PASS**；P1 PASS；**P2 `p2-mmu` 失败为既有问题**——用 t378 基线
二进制（不含本任务改动）复现同一条 `xlt: FIRST-EXC ... far=70000000` 与
`run.sh: p2-mmu under xlt wrote to stderr`，与本任务三条提交无关，建议单独立项（P2 harness 把任何
stderr 当失败，而引擎自 t295 起在首次异常时打印 FIRST-EXC 诊断）。
