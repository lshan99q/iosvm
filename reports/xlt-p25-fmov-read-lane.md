# xlt P2.5 — `fmov xN, vD.d[1]` lane-1 读形式（t233）

## 结论

decode 只处理了 lane-1 **写**（`fmov vD.d[1], xN` → `kIns`），**读**方向
`fmov xN, vD.d[1]`（`0x9eae0000`）落进通用 `kFmov` 回退：capstone 把向量源报成
`vector_index=1`、`vas=0`（没有 arrangement），于是 `vec_width=0`，`readFp`/
`read_fp` 只取低半 lane 0，xlt 输出的是 lane 0 而不是 lane 1。TCG 对同一
fixture 给出 `lo=0x1234 / hi=0x5678`，xlt 给出 `hi=0x1234`（t219 F1 的现场）。

A64 只有 64-bit 的 lane-1 读形式（`llvm-mc` 拒绝 `fmov wN, vS.s[1]`，见下），
所以修复只需覆盖 `xN, vD.d[1]`。

## 修复（commit `26c42c3`，6 files +39/−2）

- `xlt/src/decode.cpp`：在 `kFmov` 规范化块里识别读方向（`op0` 是 32/64-bit
  GPR、`op1` 是 `vec_index==1` 的向量），改写为显式单元素 extract：
  `vec_width = 8`（或 32-bit 变体 4）、`vec_index = 1`、`access_width/count = 8/1`。
- `xlt/src/lift.cpp` `readFp`：`vec_index > 0` 时取 `getVhi`（lane 1 恒在
  高半），再按 32-bit 掩码；`vec_index == 0` 保持原行为。
- `xlt/src/p2.cpp` `read_fp`：同样在 `vec_index > 0` 时读 `regs->v[].hi`。
- `xlt/tests/decode_test.cpp`：新增 `0x9eae0009`（`fmov x9, v0.d[1]`）断言
  ——`kFmov`、GPR 64、`vec_width=8/vec_index=1`、`access_width=8/count=1`。
- `xlt/tests/fixtures/p2/fpscalar2/start.S`：新增第 13 组，与第 1 组的
  lane-1 写配对：写 `v0.d[1]` 后 `fmov x5, v0.d[1]; fmov d0, x5` 打印抽取值。

## 验证（全部在 `822fb55` 之上）

| 项 | 结果 |
|---|---|
| fpscalar2（13 行）TCG = JIT = P2 = `-M xlt` | sha256 `1ab43050bbd2ec818af970418ce3303fdefa4b80952238e2f15c09239703f280`（429 B） |
| fpscalar2 ELF | `c54f51aac1970e27ee8cbee6261fd3bde15e7b6be9e1094827e47cbd4ad17499`（67,312 B） |
| `make -C xlt test` | PASS，29/29（decode_test 1,502 checks） |
| P1 runner | PASS（determinism + failure paths） |
| P2 runner | PASS — 259/19/419/316/26 B |
| mmu16k TCG/JIT/P2 | 470 B，sha256 `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198` |
| distro AAVMF 60 s | rc 124，78 B，sha256 `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` |
| xlt binary | `53cc806196dd61a5dc7634316017e36bbd3ec28936df61290c212cc7a8ff10e8`（12,689,608 B） |

- TCG oracle：`qemu-system-aarch64 -M virt -accel tcg -cpu cortex-a76
  -semihosting-config enable=on,target=native -m 256 -kernel fpscalar2.elf`。
- `-M xlt` 走同一 libxlt JIT；验证前重新编了 `xlt/build/qemu/obj/*.o` +
  `libxlt.a` 并 `ninja qemu-system-aarch64`，否则 QEMU 内嵌旧 decode 会继续读
  lane 0（第一次跑正是这个现象，重链后一致）。
- 提交/推送：`26c42c3` (`822fb55..26c42c3`)，ls-remote 一致；未触碰 P3 文件。
