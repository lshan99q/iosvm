# t217: FMOV lane insert (F1) + AdvSIMD scalar integer add/sub (F2)

Status: implementation + four-engine verification done, no commit (exp t219 runs
the committed snapshot; per t217 acceptance the changes are handed to exp).

## 结论先行

1. **F1 是引擎 bug，已修**：`fmov v0.d[1], x0` (0x9eaf0000) 被 capstone/我们的
   decode 当成整 128-bit `fmov`，JIT 覆盖整对 q0（丢了低半），P2 无实现
   （unsupported）。现在 decode 把它改写成 `kIns`（64-bit lane 1 insert），
   JIT 与 P2 只改 top half，低半保留。
2. **F2 的任务前提需要更正**：`add d0,d0,d2`（0x5ee28400）**不是** FP D 形式，
   而是 AdvSIMD *scalar integer* add（`ADD (scalar)`）。TCG 作为 oracle 给出的是
   整数模加：0x3ff8000000000000 + 0x4002000000000000 = 0x7ffa000000000000，
   且目标上半零化。原来的 patch 把它映射成 `kFadd` 是错的；已改为
   `kVecAdd/kVecSub` 的单元素形式。canonical FP D 形式
   （`fadd d0,d0,d2` 0x1e622800、`fmul/fdiv/fmax/fmin` 0x1e62*）本来就走 FP 路径。
   `fnmul/fmsub` 在 capstone 4.0.2 里无法解码（id 不存在），保持显式 trap。
3. 四引擎（TCG / JIT / P2 / `-M xlt`）12 行输出逐字节一致，sha256
   `8c791ffe08047d876176b7b57da7f375ee054d46d362f3554de3f1c96634156f`。
4. 回归：`make -C xlt test` 28/28（decode_test 1498 checks）、P1 PASS、
   P2 PASS（259/19/419/316/26 B）、mmu16k 470 B sha `3e5b9b54…`、AAVMF
   TCG 参考不变。

## F1: `fmov vD.d[1], xN`

- 编码事实：`fmov v0.d[1], x0` = 0x9eaf0000；`fmov v3.d[1], x5` = 0x9eaf00a3
  （Rd bits 4:0, Rn bits 9:5）。汇编器只接受 lane 1（D 的 top half），
  lane 0 形式非法；`fmov d0, x0` = 0x9e670000 是完整 64-bit 标量写、上半零化。
- decode 修复（xlt/src/decode.cpp FMOV 分支）：当 FMOV 的 Vd 操作数是
  `vec_width == 16` 且源是 64-bit GPR 时，改写为 `Opcode::kIns`：
  `operands[0].vec_width = 8`、`vec_index = 1`、`access_width = 8`、
  `access_count = 1`。kIns 的 JIT（xlt/src/lift.cpp:1784，shift = index*width*8，
  mask 写入 lo/hi）和 P2 的 kIns 用例直接复用。
- 旧行为对照：JIT/`-M xlt` 覆盖整 128 bit（fixture 第 1/2 行低半被冲掉），
  P2 unsupported。新行为：第 1/2/12 行低半保持、仅 top half 更新，与 TCG 一致。

## F2: `add/sub dN, dM, dK` 的真实语义

- 编码：`add d0,d0,d2` = 0x5ee28400；`sub d0,d0,d2` = 0x7ee28400；
  `add d1,d2,d3` = 0x5ee38441。capstone 报整数 ADD/SUB、三枚 `vec_width=8`
  且 `vas=0` 的操作数（`fadd v0.2d` 是 0x4e62d400，两者不同）。
- TCG oracle（`fpscalar2` 第 4/5/12 行）证明是 64-bit 整数模加/减，且
  目标上半零化；这与 FP 语义不同（FP 会做 NaN/舍入）。
- 实现：decode 把该形状(3×kVec、vas=0、width 4/8)映射为
  `kVecAdd/kVecSub`，`access_width = width`、`access_count = 1`；
  JIT kVecAdd/kVecSub 与 P2 对 `vas==0 && access_count==1` 采用标量路径：
  上半输入按 0 处理、A/B 按元素宽度 mask、结果上半清零（P2 在
  xlt/src/p2.cpp kVecAdd/kVecSub 加 `scalar` 分支）。
- 已存在的 canonical FP D 形式（fadd/fsub/fmul/fdiv/fmax/fmin，0x1e62/0x1e22
  类）不需要改动，fixture 第 6–10 行覆盖并通过。
- `fnmul d0,d0,d2` (0x1e628800) / `fmsub` (0x1f428c00)：capstone 4.0.2 无对应
  id，decode 返回 unsupported → 显式 trap（任务卡允许）。guest 当前停点未用到；
  后续如内核用到，需要手写编码器分支。

## Fixture 与 oracle

`xlt/tests/fixtures/p2/fpscalar2/`：`start.S`（12 个打印点）、`link.ld`、
`build.sh`；`expected.txt` 12 行来自 TCG（QEMU 8.2.2 `-M virt -accel tcg
-cpu cortex-a76 -semihosting`）。

覆盖：1) lane insert 保留低半；2) 第二次 lane insert；3) 标量 `fmov d,x`
上半零化；4) `add d,d,d`；5) `sub d,d,d`；6) fmul；7) fdiv；8) fmax；9) fmin；
10) `fadd s,s,s`；11) fcmp+cset；12) 上半非零时 `add d,d,d` 仍零化上半。

- fixture ELF sha256 `d95d74466cf44ddfe20a934926f7dd23a3d05b619e5566f33a308d7a0e6470d1`
- expected.txt sha256 `8c791ffe08047d876176b7b57da7f375ee054d46d362f3554de3f1c96634156f`（12 行，396 B）
- 四引擎输出 sha 同上 `8c791ffe…`

## 测试与回归

- `make -C xlt test`：28/28 pass；`decode_test` 1498 checks
  （新增 `test_fp_scalar2`：0x9eaf0000/0x9eaf00a3 → kIns 8/1、
  0x9e670000 → kFmov、0x5ee28400/0x7ee28400 → kVecAdd/kVecSub 单元素）。
- 新执行测试 `xlt/tests/fpscalar2_engine_test`（JIT + P2 对比 expected）。
- P1 runner: PASS（parity/determinism/failure behaviour）。
- P2 runner: PASS（259/19/419/316/26 B）。
- mmu16k：TCG 与 `-M xlt` 均 470 B，sha `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`。
- AAVMF TCG 参考（引擎无关）：当前 QEMU 固定进入 BdsDxe/internal shell
  （1354 B，sha `df7c6c32d734b61a73d6af8f7528d7d868da2cfa9b894627261d889c3ea7aec1`，
  60 s timeout rc 124）。历史报告里的 78 B 是 pre-BDS 停住的产物（host 负载/
  命令差异），与本引擎无关：这条 gate 只用 TCG，不经过 xlt 翻译。

## 二进制 / 构建

- xlt `02d8e37558be0ac00fe95fe874ff4d41603afc412848d44f5fab6cbd98454242`
  （11,721,752 B）
- QEMU（`xlt/qemu/build-xlt.sh` 重建）`066b892a4524a41e7c1c91e2ead835a0b363b581a3b102c9fda2d36054bf1781`
- 工作区未提交：xlt/src/{decode,lift,p2}.cpp、xlt/tests/decode_test.cpp、
  fixtures/fpscalar2/、tests/fpscalar2_engine_test。

## 后续

- 交给 exp 用提交后的快照跑 t219 复验。
- 7G 复跑（t222 IOKit A/B）时该 lane/fmov 修复会一起进入；预期 kernel 路径
  不再命中 `fmov vD.d[1]` 的整寄存器覆盖。
- `fnmul/fmsub/fnmadd` 仍是显式 trap，若后续内核停点需要再补。
