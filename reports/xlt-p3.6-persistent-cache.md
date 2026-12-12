# P3.6 — 持久化代码缓存 + 更便宜的 tier-1（t249）

- 日期：2026-12-08
- 基线：`2ea6fa6`（feat/xlt-translator）；隔离 worktree `/data2/xlt-work/t249`（detached）
- 提交序列：`958c838` → `075c8b1` → `f0e1883`（lshan99q 身份，未 push，共享树零改动）
- 交付物：`/data2/xlt-work/t249/export/{series/, p36-all.patch}` + 本报告 + 隔离 QEMU 构建（`/data3/xlt-work-t249/qemu`）
- 状态：line A（磁盘代码缓存）达成；line B（更便宜 tier-1）只落地了 `-disable-lsr` 一项；7G 端到端需 exp 在合入后的树上复核（原因见 §5）

## 1. 结论摘要

| 指标 | 改前 | 改后（f0e1883） | 变化 |
|---|---|---|---|
| bench.a64.elf cold 编译（opt+jit） | 565 ms（= 本系列 `-disable-lsr` 之前的 075c8b1） | **438.7 ms** | −22 % |
| bench.a64.elf **第二次启动**编译 | 438.7 ms | **6.2–6.4 ms** | −98.6 % |
| bench.a64.elf 执行（cache off vs on） | 2257.4 ms（insns 354,027,565） | 2136.4 / 1559.4 ms（insns 同） | 执行侧不变，差异全在编译 |
| mmu16k.elf wall（cold→warm） | 30.5 → 12.2 ms；opt+jit 17.1 → 1.8 ms | 同左 | 编译 −89 % |
| atpar.elf wall（cold→warm） | 34.6 → 4.8 ms；opt+jit 28.6 → 1.9 ms | 同左 | 编译 −93 % |
| 7G cold 7G 首启编译 opt_jit | （t245 32.7 s） | 68.6 s（本机，新 boot 路径，见 §5） | 不可直接比 |
| 7G **warm**（同 cache 目录二次启动，t=170 s 同刻对比） | 68.6 s | **2.36 s** | −96.5 % |
| 7G warm 磁盘命中 | 0 | 8,210 块（99.0 %） | — |
| 单测 | 32/32 | **32/32 × 3 模式**（default / XLT_JIT_MMU=0 / XLT_CACHE=off） | 无回退 |
| QEMU P1/P2 套件 | PASS | **P1 PASS；P2 默认与 opt-out 均 5/5 字节一致** | 无回退 |

一句话：**第二次启动的编译成本基本归零（bench 6.3 ms、7G 2.4 s），执行侧零回退（insns/cycle/输出 sha 完全一致），冷启动编译因为 `-disable-lsr` 还快了 22 %。**

## 2. Line A：内容寻址的磁盘代码缓存

### 2.1 结构

- 目录解析优先级：`$XLT_CACHE_DIR` → `$XDG_CACHE_HOME/xlt` → `~/.cache/xlt`；文件 `pack.bin`（append-only 记录流，顺序扫描重建内存索引）+ `cache.lock`（flock，多进程安全）。
- 每条记录 = 头部（key、tag、tier、code/cfi/data 三段长度、CRC32）+ 已重定位的 ELF 对象（.text/.rodata/.eh_frame）+ 边表元数据。
- 写入：编译成功即 `put`，256 条批量 flush，`atexit` final flush；进程异常终止最多丢最后一批。
- 读取：内存 L1/L2 miss → 按 key 查索引 → 校验 CRC32 → `LLJIT::addObjectFile` 直接装载 → 追加重定位补丁 → 直接把该块登记进 code cache（等价于一次编译完成）。
- 容量上限：`XLT_CACHE_MAX_MB`（默认 512 MiB），超限后只读不写，直到 `xlt cache clear`。
- CLI：`xlt cache info` / `xlt cache clear`；`XLT_CACHE=off|0|false` 关闭（此时完全不创建目录、不读不写）。

### 2.2 key 与失效规则

key = SHA-256(engine build-id, guest VA, tier, 配置位（jit_mmu / mmu_mode / softtlb / tlb_state / chain_state 指针无关位）, 页数, 各 guest 页内容摘要)；tag = `xlt-ocache-v1|llvm18.1.3|pic-small-6reg|eng=<build-id>[|tag=$XLT_CACHE_TAG][|opt=$XLT_OPT]`。

- **引擎版本**：`eng=` 用 `/proc/self/exe` 的 NT_GNU_BUILD_ID（`elf_build_id()` 解析 PT_NOTE，hex），任何重编译都会换 tag；旧 tag 记录被忽略并按新 tag 重写（append-only，不就地修改）。
- **guest 代码变化**：内容页摘要进 key → 镜像/kext/ramdisk 一变即 miss。
- **SMC（自修改代码）**：命中慢路径写 `code_epoch++`；缓存 key 不含 epoch（否则永不复用），但加载后按当前 `epoch` 重新登记，旧 epoch 的活跃块照常回收。
- **IC IALLU / IVAU、TLBI、DC**：走既有 epoch / chain_gen 失效路径；重定位补丁在 `chain_gen` 变化时统一重放。
- 已知边界：缓存条目本身不会因 guest 修改代码页而失效，而是由 epoch 机制在运行时剔除；因此**跨启动**复用依赖镜像不变（这正是设计意图）。

### 2.3 关键实现点

- `958c838` 把 JIT 输出改成位置无关可重定位对象（single LLJIT + 每块独立 object，边槽用 internal `.data` GlobalVariable，`JitChainState` 2.5 MiB → 512 KiB，`pending_patch_edge` 单指针），这是缓存能"存已编译块 + 重定位"的前置条件。
- `075c8b1` 加入 `xlt/src/code_cache.{h,cpp}`（约 1.1 k 行）、`Jit::disk_cache_*` 统计、tag/engine identity、README 文档章节 "Translation cache on disk"。
- 缓存优先于编译：cold 启动中先查盘、miss 才编译；hot 层对象（tier-2）同样落盘，warm 启动时直接装载，因此 warm 的 `promotes` 从 1,248 降到 54（7G）/ 0（bench）。

## 3. 测量

### 3.1 bench.a64.elf（XLT_CACHE_STATS=1，同一二进制，cache 目录 `/data3/xlt-cache-bench`）

```
cold run1 rc=0 wall=2136.4ms opt+jit=438.7ms translate=18.9ms regions=25 disk_hits=0  writes=37 promotes=12 sink=0x0000006a1365d0c6
warm run1 rc=0 wall=1584.4ms opt+jit=6.4ms   translate=0.0ms  regions=25 disk_hits=25 writes=0  promotes=0  sink=0x0000006a1365d0c6
warm run2 rc=0 wall=1578.0ms opt+jit=6.2ms   ... 同上
warm run3 rc=0 wall=1559.4ms opt+jit=6.3ms   ... 同上
XLT_CACHE=off: wall=2257.4ms opt+jit=442.9ms regions=25 insns=354027565 dispatches=325883 sink=0x0000006a1365d0c6
```
- 执行侧（354,027,565 条 insn、输出 sink、dispatches）在 cache on/off 下完全一致 → 缓存不改语义。
- warm 的 `opt+jit` 只剩 25 次 `addObjectFile` 装载开销（≈0.25 ms/块）。

### 3.2 fixture parity 与冷/热对比（cold / warm / cache-off 六路径同 sha256）

```
mmu16k: cold wall=30.5ms opt+jit=17.1ms writes=11  | warm wall=11.7–12.2ms opt+jit=1.8–1.9ms disk_hits=11 writes=0
atpar : cold wall=34.6ms opt+jit=28.6ms writes=11  | warm wall=4.8–5.0ms   opt+jit=1.9ms     disk_hits=11 writes=0
```
- `mmu16k.elf`：470 B，`3e5b9b540138eb89…`（cold、warm、off 三路一致）
- `atpar.elf`：832 B，`5fe2f402afad1e5e…`（同上）

### 3.3 7G（本机实测，`/data3/xlt-logs/t249/`）

cold（cache 空）：`rc=70`，wall **270.9 s**，guest insns 2,266,090,556；`misses=8,244 promotes=1,248 opt_jit_ns=68.64 s translate_ns=3.18 s disk_writes=9,492`，pack 79.6 MB；serial 停在 `load_init_program: load launchd.development` 后的内存压力循环（见 §5）。

warm（同 `XLT_CACHE_DIR`，fresh vars）：t=80 s 就到达同一条 launchd 行（cold 约 t≈150 s），t=290 s 被手工终止时 `disk_hits=8,210 disk_writes=90 promotes=54 opt_jit_ns=4.08 s translate_ns=34 ms`；同刻对比 **t=170 s：warm opt_jit 2.36 s vs cold 68.58 s**，warm 已退休 2.166 B 条 guest insn vs cold 1.922 B（+244 M ≈ 70 s 执行量，正好等于被消掉的 ~69 s 编译）。

结论：7G 上缓存把编译从 68.6 s 压到 ~2–4 s（≈95 %），并把同等 wall 时间的 guest 进度提前约 70 s。**注意**：两次运行都停在同一 7G 内存压力循环里，wall 主要由该循环决定，不能作为性能 gate（见 §5）。

## 4. Line B：更便宜的 tier-1

- **采纳：`-disable-lsr`**（`f0e1883`）。hot 层 45 ms 里有相当部分是 LLVM LoopStrengthReduce 在生成的目标上做无收益的重写。`jit.cpp:Jit::init()` 中 `cl::ParseCommandLineOptions(2, {"xlt","-disable-lsr"}, "", nullptr, nullptr, false)`（不开全局 cl 选项注册，避免与 QEMU/其他库冲突）。
  - bench hot 编译 38 ms → 27 ms/块（−29 %），总 `opt+jit` 565 → 435–439 ms；
  - 执行侧不变：indcall 10.66/10.79 M cycles（关）vs 10.76/11.24 M（开），sink 与 insns 完全一致。
- **否决：`XLT_REGALLOC=fast`**（FastRegAlloc）：编译 382–400 ms，但执行慢 ~50 %（wall 3223–3383 ms），净亏。
- **否决：`XLT_REGALLOC=basic`**：直接静默崩溃。
- **否决：精简 pass 列表**（cold 走 mem2reg-only、去 InstCombine/ADCE）：A/B 矩阵（C/D/E/F 四组 × bench/mmu16k/atpar）显示收益全在 `-disable-lsr`，精简本身无可测收益，故回退，保持原 FAM。
- **未做**：hot 完全改用 FastISel / 线性扫描 RA。t246 已证 Cold-only 在热循环慢 1.5×–4.0×，且 t247 判定 hot share 26 % 才是平衡点；在没有新的"层内便宜 RA"方案前不做，避免重蹈 t247 的翻车。

## 5. 已知问题 / 需要 exp 复核的点

1. **7G 行为漂移**：t245 基线（2ea6fa6 系）在 `pmap_startup` 42.6 s 处触发 `vm_kern.c:1259 Assertion failed: pe_result == KERN_SUCCESS` 并结束；本次构建的两个运行都没在该点 panic，而是继续走到 swap 失败 + launchd 尝试 + 内存压力循环，270 s 后被 wrapper 以 `rc=70` 结束/被手工终止。这可能是 7G 触发条件的时序敏感（7G 启动本身 flaky），也可能是 PIC 对象/装载时序改变了 guest 观测到的时序；**结论未定**，需 exp 在合入树（2ea6fa6 + p36-all.patch）上跑 2–3 次确认是"更好"还是"更坏"。
2. **cold 7G 编译 68.6 s > t245 的 32.7 s**：主因是 boot 走得更远（多编译 3,500 个块：8,244 vs 4,757），**每块成本没变**（cold ≈4.9 ms/块、hot ≈27 ms/块，与 t245 的 5 ms/45 ms 同量级或更好）。因此"编译变慢"不是 per-block 回退。
3. **chain_misses / chain_gen 上升**（warm 末端 chain_misses 27.7 M、chain_gen 153 k vs t245 155 k / 23.6 k）：原因是 guest 在用户态/内核态之间频繁切换（`active_epoch_mode` 每次切换把所有链槽作废），属于新 boot 路径，不是链式逻辑回退；microbench 上链式命中率不变。
4. **缓存未做压缩/去重**：7G 单次 79.6 MB，多次不同镜像会线性增长；`XLT_CACHE_MAX_MB` 只能"停写"，没有 LRU 淘汰。后续可加。
5. **`-disable-lsr` 是全局 cl 选项**：同时影响 hot/cold 两层（这正是想要的），但如果将来 cold 想保留 LSR（对 MMU 密集代码可能有利），需要改成 per-tier TargetMachine/PassBuilder 选项。

## 6. 验证清单

- 重建：`make -C xlt clean && make -C xlt -j16` → rc=0，**xlt/src 零 warning**；`xlt/build/xlt` 与 `libxlt.a` 均为 PIC 产物。
- 单测：`make -C xlt test` → **32/32 PASS**，在 default、`XLT_JIT_MMU=0`、`XLT_CACHE=off` 三种模式下各跑一遍（含 `jit_mmu_test` 全量）。
- QEMU 集成（隔离构建 `/data3/xlt-work-t249/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`，1971/1971 objects，QEMU 8.2.2）：
  - `xlt/qemu/p2/run.sh`：**PASS**，5/5 fixture 与 TCG 字节一致（259/19/419/316/26 B），默认与 `XLT_JIT_MMU=0` 两次；
  - `xlt/qemu/p1/run.sh`：**PASS**（parity/determinism/failure behaviour）。
- 补丁可 apply：按 0001→0002→0003 顺序 `git am` 到 pristine `2ea6fa6` 导出（`/data3/xlt-verify-t249`，base `c69b969`）零冲突；`p36-all.patch` 2,367 行、14 文件 +1563/−186、sha256 `7222551d37d651a6d394af0ec55756cbb2e28fd8cb2a77b5ed7aadce2146253c`。
- 补丁文件：
  - `0001-refactor-xlt-emit-position-independent-relocatable-J.patch`（731 行，sha256 `779ca2bd…`）
  - `0002-feat-xlt-add-persistent-content-addressed-on-disk-EL.patch`（1,795 行，sha256 `aafa0bca…`）
  - `0003-perf-xlt-disable-loop-strength-reduction-in-JIT-code.patch`（44 行，sha256 `468b522a…`）

## 7. 复现命令

```bash
# 构建
cd /data2/xlt-work/t249 && make -C xlt -j16
# 单测（三模式）
make -C xlt test; XLT_JIT_MMU=0 make -C xlt test; XLT_CACHE=off make -C xlt test
# bench 冷/热
bash /data3/xlt-bench.sh ./xlt/build/xlt /data3/xlt-cache-bench 3 ./xlt/build/bench/bench.a64.elf
# cache CLI
XLT_CACHE_DIR=/data3/xlt-cache-bench ./xlt/build/xlt cache info|clear
# 7G（cold 先跑一次产出 cache，再 warm 跑同一命令、换 fresh vars）
bash /data3/xlt-logs/t249/cmd-cold.txt   # 首次
bash /data3/xlt-logs/t249/cmd-warm.txt   # 复用 /data3/xlt-cache-t249
```
