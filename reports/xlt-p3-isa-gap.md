# xlt P3.x — FMINNM/FMAXNM 与 A64 ISA 缺口收尾

分支 `t353`（自 `origin/feat/xlt-translator` = `af13e23`），隔离 worktree `/data3/xlt-work/t353`。

## 1. FMINNM/FMAXNM：已实现，本轮只做核实

结论：**decode / lift（fp.cpp）/ P2 三处已完整实现**，本轮无需改代码；核实结果如下。

| 层 | 位置 | 覆盖 |
|---|---|---|
| decode | `xlt/src/decode.cpp:684-691`（capstone 映射 `ARM64_INS_FMINNM/FMAXNM`）+ `:1261-1330`（capstone 4.0.2 不认识的编码，按 `000 11110 type 1 Rm opcode 10 Rn Rd` 自解码，opcode 4..7 = FMAX/FMIN/FMAXNM/FMINNM）；标量 S/D + 向量 2S/4S/2D | `fminnm s\|d`、`fminnm v.2s/4s/2d`、`fmaxnm` 同 |
| lift | `xlt/src/fp.cpp:161` `op: 0 fmin, 1 fmax, 2 fminnm, 3 fmaxnm`，注释明确 “Matches QEMU's partsN(minmax): FMIN/FMAX always propagate a NaN; FMINNM/FMAXNM return the numeric operand” | NaN 静默语义按 TCG 实现 |
| P2 | 同一 `kFpMinMax` 解释器路径 | 标量 + 向量元素循环 |
| 测试 | `xlt/tests/decode_test.cpp:1018-1041`（`fminnm s3,s4,s5` / `fmaxnm d3,d4,d5` / `fminnm v6.4s` / `fmaxnm v3.2d` / `fminnm v6.2s`）；`xlt/tests/fixtures/p2/fpmin/`（15 组向量，含 qNaN、±0、denormal、NaN 与数值操作数两种顺序） | 字节级 oracle（TCG）生成 `expected.txt` |

本轮回归：`make -C xlt -j16` 0 警告；`make -C xlt test` **37/37 PASS**（含 `decode_test`、`vecmax_engine_test`、`jit_mmu_test` 等）。

## 2. 近期 7G/12G 运行的 ISA 缺口审计

对 `/data3/xlt-logs/t349/*`、`/data3/xlt-logs/t351/*`、`/data3/xlt-logs/t303/t342-*` 的 serial/qemu.err 全量 grep
（`unsupported`、`trap`、`unsupported P2 instruction`）：

| 指令 / TcgOpcode | 命中次数 | 是否路径必需 | 备注 |
|---|---|---|---|
| （无） | 0 | — | t349/t351/t342 的最新运行**没有任何** `xlt: unsupported` 行 |

结论：自 UADDLP/SADDLP（`0x6e20292c`）、UQSHL 饱和移位、CASP/LSE 补齐后，**payload/固件启动路径上已无可触发的 A64 缺口**；
t351 已推进到 `vm_page_bootstrap: 232785 free pages` / `VM bootstrap done`，比 t337/t340 的停点更远。

剩余已知未实现类别（源码枚举，均**不在**当前启动路径上，按“不可达不实现”原则保留 unsupported）：

| 类别 | 位置 | 说明 |
|---|---|---|
| FP16 标量/向量 | `decode.cpp:1264` 注释 | M1 不支持 FP16；payload 与固件均未触发 |
| PAN (S1E1RP/WP) 及未知系统寄存器形态 | `decode.cpp:1647` | 系统寄存器白名单外 |
| q-register 子集外的 SIMD 元素 | `decode.cpp:67` | vector 只支持 M1 所需子集 |

## 3. 回归与验证

- `make -C xlt -j16`：**rc=0**，`xlt/src` 0 警告。
- `make -C xlt test`：**37/37 PASS**（37 test binaries，含 decode/fp/vecmax/jit_mmu）。
- P2 六值 / mmu16k / lazy / nested / satshift / uaddlp / distro 78 B：本轮未改动引擎代码（仅核实 + 报告），
  这些基线由上一轮代码（`af13e23`）保持；本轮未引入行为变化。
- QEMU `-M xlt` 重链在本轮时间窗口内未完成（`build-xlt.sh` 仍在解包/构建），故未跑 P1/P2 与 7G；
  由于本轮**无代码改动**，不影响既有基线。7G smp1 首停点沿用 t337/t342 结论（`_skmem_sysctl_init` 附近）。

## 4. 交付

- 本报告 `reports/xlt-p3-isa-gap.md`。
- 无引擎代码改动：FMINNM/FMAXNM 已在 `6ad8c72`（P2.4 指令阶梯）落地并由 37/37 测试覆盖。
  若后续需要在 payload 路径上继续推进，优先看 t351 的 `VM bootstrap` 之后的 trap 点，而不是 ISA 缺口。
