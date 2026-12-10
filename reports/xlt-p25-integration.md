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
