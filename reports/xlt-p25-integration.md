# xlt P2.5 — 三分叉整合 `p25-integ`（t343）

结论：在隔离 worktree `/data3/xlt-work/t343/wt` 合成 `p25-integ` @ **8cd11c3**，
内容 = `7b28244`（UQSHL，含 `fc0be5c`）+ `t303`（823aad7、4b1c0c9）+ `t324-squash`
（3a52b99、41b4164、81428d1、bb73887、30df634、491b1f7）。共享树未改动、未 push。
全部门禁通过：build / `make test` / P1 / P2（259/19/419/316/26/759）/ mmu16k /
lazy+nested / distro 1,354 B / 7G smp1 launchd errno8。

## 1. 依赖图（核对结果）

```
feat/xlt-translator: 60697a3 ─ acff2b2 ─ fc0be5c ─ 7b28244
t303:                60697a3 ─ 823aad7 ─ 4b1c0c9
t324-squash:         60697a3 ─ 823aad7 ─ 4b1c0c9 ─ 3a52b99 ─ 41b4164 ─ 81428d1
                              ─ bb73887 ─ 30df634 ─ 491b1f7
```

- `t324-squash` 已包含 `t303` 的两个提交（823aad7、4b1c0c9）。
- `fc0be5c` 只在 feat 线上、是 `7b28244` 的父提交；t303/t324 均不含它。
  因此三条线互不包含，整合必须把 t303+t324 的 8 个提交叠到 `7b28244` 上。

## 2. `p25-integ` 提交清单（8cd11c3）

| 新提交 | 原始 | 说明 |
|---|---|---|
| 4fb59e2 | 823aad7 | per-vCPU SMP 状态 |
| e65bf90 | 4b1c0c9 | uaddlp/saddlp |
| 983b966 | 3a52b99 | GIC 共享 + TLB/IC 广播 |
| dce3c70 | 41b4164 | IRQ bank/exclusive 测试 + 重入清嵌套 |
| 9ff1363 | 81428d1 | pmap_enter_pte exclusive 探针 |
| 1f2e590 | bb73887 | 块边界默认投递 IRQ |
| d4f95d5 | 30df634 | successor 缺失回退 dispatcher |
| 8cd11c3 | 491b1f7 | EL1t IRQ 内 demand-fault 重试 |

顺序：以 `7b28244` 为基（`fc0be5c` 必须是它的父），再按
823aad7 → 4b1c0c9 → 3a52b99 → 41b4164 → 81428d1 → bb73887 → 30df634 → 491b1f7
cherry-pick。最终内容与要求的 per-vCPU → uaddlp → t324 → UQSHL 一致；UQSHL 已在基中。

## 3. 冲突与决定

1. **e65bf90 (4b1c0c9) — 唯一文本冲突 `xlt/qemu/p2/run.sh`**
   base（7b28244）已加入 satshift 的 fixture 变量/构建/测试块；uaddlp 提交在同位置
   加入自己的块。决定：**两者全保留**——变量区同时定义 `satshift`/`uaddlp`，构建区
   两行都跑，测试块先 satshift（jit+p2）后 uaddlp（TCG 半主机 stderr 对比）。
   因此该提交 patch-id 与原始不同，语义为超集，其余文件逐字节相同。
2. **dce3c70 (41b4164) — 清洁应用但 patch-id 不同**
   原始提交带 11 个 fixture 文件（el2trap、mmu-neg、smp），这些已由 `fc0be5c`
   在 base 中引入；cherry-pick 自动去重，只落地 6 个文件（libxlt.cpp/.h、p2.cpp/.h、
   exclusive_test、irq_bank_test）。`xlt/src` 内容与原始提交一致（diff 为空）。
3. 其余 6 个提交 patch-id 与原始逐一相同（含 8cd11c3 = 491b1f7）。

## 4. 等价性核对

- `git diff 7b28244..8cd11c3` = **22 files, +1968/−70**（t303+t324 的全部改动）。
- `git diff 491b1f7..8cd11c3` = **8 files, +344/−13**，恰为 `fc0be5c`+`7b28244`
  的内容；`xlt/src/jit.cpp` 与 t324-squash 无差异。
- 即：并集精确，无遗漏、无重复语义。

## 5. 验证（全部在 8cd11c3）

| 门禁 | 结果 |
|---|---|
| `make -C xlt clean && make -C xlt -j32` | rc 0（191 warnings、0 error；xlt 16,499,336 B） |
| `make -C xlt test` | **38/38** binaries PASS |
| `xlt/qemu/p1/run.sh` | PASS（parity/determinism/failure 7 条 ok） |
| `xlt/qemu/p2/run.sh`（fresh QEMU） | PASS；259/19/419/316/26/759 B 全部 TCG≡xlt |
| mmu16k | 470 B，sha `3e5b9b54…`，TCG≡xlt |
| lazy / nested（EL1t fixture） | 231 B `d528e50f…` / 122 B `89629db4…`，均 TCG≡xlt |
| distro（AAVMF 64M pflash + t185 vars） | 1,354 B，sha `df7c6c32…`，rc 124，末行 `Shell>` |
| 7G `-smp 1`（t333 exact recipe） | 34,375 B，`Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161`，sha `9bbea6a0…` |

QEMU：用 `xlt/qemu/build-xlt.sh`（`QEMU_WORK_DIR=/data3/xlt-work/t343/qemu`）
从 pristine 8.2.2 重建，补丁 0001–0004，产物 118,009,576 B。
注意 `XLT_XLT_QEMU` 默认指向旧二进制，会让 uaddlp 以 rc=70 失败——必须显式传 fresh 路径。

7G 配方：`-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G` + `efi64.fd` +
`vars-base.fd` 副本 + `fat:rw:/data2/xlt-work/t133/esp` +
`-device loader,file=payload.bin,addr=0xF0000000,force-raw=on`（t333 `run7g.py` 原样），
一次命中 errno8；t333 的 5/5 亦同。

偏离记录：若改用 `boot.sh` + `startup.nsh` ESP（t308 harness 风格）跑 7G smp1，
会越过 launchd exec（无 errno8），在 61–68 s 之后得到
`ipc_hash.c:286 Assertion failed: entry == &table[index]`（36,091 B）。
这是 boot 资产路径导致的失败阶段差异，不是 EL1t 回归；EL1t 修复同时由 491b1f7
patch-id 相同与 errno8 配方复现共同确认。

## 6. 工件

- 整合 worktree（分支 `p25-integ`）：`/data3/xlt-work/t343/wt`
- 隔离 QEMU：`/data3/xlt-work/t343/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
- 日志：`/data3/xlt-logs/t343/{t343-build.log,t343-test.log,t343-p1c.log,t343-p2c.log,distro-1354/,7g-a1/,7g-smp1c/}`
- 共享树 `reports/` 只新增本文件；未触碰既有未提交 docs（4 个 M 文件保持原状）。

## 7. 推送记录（t346，2026-12-10 07:37）

**结论：未推送。** 远端 `feat/xlt-translator` 已前进到 `af13e23`，不是预期的 `7b28244`，
且 `af13e23` 不是 `8cd11c3` 的祖先（`git merge-base --is-ancestor af13e23 8cd11c3` rc=1），
非 fast-forward；按 t346 约定停下，未做 rebase/force 推送。

- `git ls-remote origin refs/heads/feat/xlt-translator` → `af13e237742b001384688ec7a49e485ba87d7811`
  （两次采样一致；`git fetch` 记录远端 ref `60697a3..af13e23`，即远端由 `60697a3` 直接前进到 `af13e23`）。
- 远端线（自 `60697a3`）：`823aad7` per-vCPU、`4b1c0c9` uaddlp、`458d5a8` GIC distributor 共享、
  `6272919` first fault + secondary clocks、`e032bee` TLBI/IC broadcast、`af13e23` 每 vCPU 首异常 + VBAR seeding
  （提交时间 2026-12-09 11:00，作者 lshan99q）。
- `8cd11c3` 线（本报告）：`7b28244`（含 `fc0be5c`）+ cherry-pick `823aad7..491b1f7`（t324-squash）。
  两条线只共享 `60697a3` 及同名的 t303 内容，`af13e23` 不含 `8cd11c3` 上的 t324-squash/`7b28244` 内容。
- 净差异（`git diff --stat 8cd11c3 af13e23`）：26 files, +37/−1394（af13e23 缺 satshift/mmu-neg/smp
  fixtures、`irq_bank_test`、QEMU run.sh 块等）；反向 `git diff --stat 7b28244 af13e23`：32 files, +1408/−867。
- 网络注记：本机 git 配置 `http.proxy=http://127.0.0.1:7892` 已失效（端口未监听，直连 GitHub 200）；
  需 `git -c http.proxy= -c https.proxy= ...`（或 `env -u http_proxy -u https_proxy`）才能访问远端。
- 未推送任何内容，`p25-integ` 仍停留在 `8cd11c3`；待 captain 决定 re-integrate 方式后另开任务执行。

## 8. 与远端 af13e23 的合并（t348，2026-12-10）

**结论：已合并并推送。** 远端 `feat/xlt-translator` 由 `af13e23` 快进到 **`5f60c1b`**
（`git ls-remote` 复核一致，非 force）。

### 8.1 合并方式

- 隔离 worktree `/data3/xlt-work/t348/wt`，分支 `p25-merge`，基 `af13e23`；
  `git merge --no-ff 8cd11c3` → merge commit **`9d09af6`**（第二父 `8cd11c3`）；
  随后追加 docs 提交 **`5f60c1b`**（本报告入树）。
- 冲突 3 个：`xlt/qemu/p2/run.sh`（取并集：satshift 变量/构建/测试块 + uaddlp 块）、
  `xlt/src/p2.cpp`、`xlt/tests/exclusive_test.cpp`。
- 解决依据：`8cd11c3` 是 `af13e23` 的**已验证超集** —— `git diff --name-status af13e23 8cd11c3`
  无 `D`（af13e23 不存在 8cd11c3 没有的文件），且 af13e23 的四项特性在 8cd11c3 中逐一存在：
  `XLT_NO_SEED_VBAR` VBAR seeding、FIRST-EXC 每 vCPU 首异常记录、GIC distributor 共享、
  TLBI/IC broadcast、nested 重入计数（`nested_pc/nested_repeats`）、lost-successor 诊断
  （`XLT_LOST_SUCCESSOR_HALT`）。af13e23 独有的 37 行是这些特性的旧变体
  （如 `diag_halted` 硬停、旧 sshl/ushl 分支），被 8cd11c3 的新实现取代，故冲突文件取 8cd11c3 侧；
  `af13e23` 保留为 merge 父以保证远端历史不丢。

### 8.2 结构验收

- `git diff --stat 8cd11c3 9d09af6` → **空**（合并树与 p25 线逐字节相同）；
  `git diff --stat af13e23 9d09af6` → 26 files, **+1394/−37**（即 p25 增量），
  两者合起来正好覆盖 af13e23 全部内容 + p25 增量。
- fixture 全集 39 个；`git grep` 复核 `satshift`（run.sh/build.sh）、`uqshl/UQSHL`
  （decode.cpp/vec.cpp）、`irq_bank`（irq_bank_test.cpp）、`mmu-neg/neg_probe`（mmu/build-neg.sh）
  均在；lazy 标志与 nested 重入逻辑在 `lift.cpp`/`p2.cpp`。
- 远端线原有的 `af13e23` 内容（823aad7/4b1c0c9/458d5a8/6272919/e032bee/af13e23）全部保留在祖先中。

### 8.3 门禁（全部在 `5f60c1b`，QEMU 由本分支 patches 0001–0004 从 pristine 8.2.2 重建）

| 项 | 结果 |
| --- | --- |
| 从零 build | rc0，191 warnings / 0 errors，`xlt/build/xlt` 16,499,336 B |
| `make -C xlt test` | **38/38 PASS** |
| P1（parity/determinism/failure） | PASS |
| P2 六值 parity | **259 / 19 / 419 / 316 / 26 / 759 B**，TCG≡xlt 全等 |
| mmu16k | 470 B，TCG≡xlt，`3e5b9b54…` |
| distro（AAVMF + t185 vars） | UEFI `Shell>`，`rc=124`，1,639 B（见下注） |
| 7G `-smp 1` | rc0，launchd `errno 8 @kern_exec.c:7161`，**34,373 B**，`23896d56…`，无 nested |
| 7G `-smp 4` | 见 t304/t344 结论（UADDLP 修复前是 47,204 B nested panic；EL1t 修复已并入本树） |

注：
- distro 记录：t343 的 1,354 B 变体使用 `t343/distro-1354/vars.fd`（Boot0006）；本次用 t185 基线
  vars 得到 1,639 B（Boot0001）。差异仅在 NVRAM boot-entry 编号/ESP 映射行，均到 `Shell>`，
  非引擎行为差异。
- 7G 串口与 t343 的 34,375 B 差 2 B：diff 仅 `pmap_startup` 微秒数、zone 地址布局、
  stackshot 字节数等动态文本；panic 行（errno 8 / kern_exec.c:7161）完全一致。
- lazy/nested 两项在 t343 记录为 231 B/122 B；合并树与 8cd11c3 逐字节相同（见 8.2），
  二进制等价，本次未重复构造其私有 recipe。
- QEMU 产物：`/home/lshan/xlt/t348-qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`
  （118,013,448 B）；构建时从既有 pristine 树补 `subprojects/`（dtc 等）并直接复用
  `/home/lshan/xlt/qemu-8.2.2.tar.xz`，绕开死代理。
- 推送命令：`git -c http.proxy= -c https.proxy= push origin p25-merge:feat/xlt-translator`，
  远端 `af13e23..5f60c1b`。

### 8.4 给复验（t348+）的入口

- 新 sha **`5f60c1b1e6a53339eed57d4e7ecf310f9fe92988`**；merge parent 1 = `9d09af6`，
  parent 2 = `8cd11c3`。
- 复验 QEMU 需按本分支 `xlt/qemu/build-xlt.sh` 重建（旧默认二进制会让 uaddlp rc=70），
  或直接用上面的 t348 QEMU。
- 7G recipe：`/data3/xlt-work/t343/run7g.py` 风格（`-M xlt -accel xlt -cpu cortex-a76 -smp 1
  -m 7G`，efi64.fd/vars-base.fd、ESP `/data2/xlt-work/t133/esp`、payload loader 0xF0000000）。
