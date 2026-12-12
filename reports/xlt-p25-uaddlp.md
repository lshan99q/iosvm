# xlt P2.5 — UADDLP/SADDLP（pairwise add long）实现（t303）

基线 `870d680`（feat/xlt-translator，F1+F2+SMP+code cache 已合）。隔离 worktree
`/data3/xlt-work/t303`。本次只加 SIMD 指令：不改访存/MMU/调度路径。

## 0. 结论

1. `uaddlp`/`saddlp` 已实现，JIT 与 P2 两条执行路径都覆盖；复用既有 `kVecAdalp`
   的 shape/校验与 `xlt_vec_adalp` 的 pairwise 求和，新增 `vec_op` bit 1 表示
   “不回加、直接覆盖目标”（`saddlp=2`、`uaddlp=3`；`sadalp=0`、`uadalp=1` 不变）。
2. **7G `-smp 1` 越过 `0xffffff00759aeac`**（原 `uaddlp v12.8h` 停点）并走到基线里程碑：
   `hakios: exec pid=1 path=/sbin/launchd` → `failed loading /sbin/launchd: errno 8`
   → `panic(cpu 0 ... errno 8 @kern_exec.c:7161)`；serial 34,950 B、wall 130.0 s、
   `unsupported P2 instruction` 出现 0 次。
3. 测试：`make -C xlt test` 37/37 PASS（含新 `uaddlp_engine_test` 与 23 行 TCG oracle；
   `decode_test` 新增 8 组编码检查；P1 PASS、P2 PASS（新增 `p2-uaddlp` 759 B 与 TCG 逐字节一致）、
   `mmio_guard_test` PASS，无回退。
4. `-smp 4` 一份确认：不再因 uaddlp 停，走到 `BSD root: md0`；其后 rc=70/stderr 为空是
   既有的多核路径问题（t301 范围），与本次指令无关。
5. 已在 `823aad7`（per-vCPU 翻译器状态）上 rebase 复验：37/37、P1/P2 全绿，
   `-smp 1` 仍到 errno 8（serial 34,734 B、sha `6de1d37b…`、wall 115 s）。

## 1. 背景

code4 的 7G `-smp 1` debug 固件停在：

```
xlt: unsupported P2 instruction 0x6e20292c = uaddlp v12.8h, v9.16b at fffffff00759aeac
```

serial 32,778 B，位于 kernel `_copy_in_cksum` 路径。仓库只有 `uaddlv/sadalp/uadalp`
（`decode.cpp:494-499`），确实缺 `uaddlp/saddlp`。

## 2. 实现

| 文件 | 改动 |
|---|---|
| `xlt/src/decode.cpp` | `ARM64_INS_SADDLP/UADDLP` → `Opcode::kVecAdalp`；同一 shape 校验（源 arrangement → 目标 2×宽度、8/16 字节、Q=0/1）；`vec_op = (unsigned?1:0) | (pair?2:0)`；mnemonic 输出小写 `saddlp/uaddlp`；非法 arrangement 走既有 `unsupported` 分支 |
| `xlt/src/vec.cpp` | `xlt_vec_adalp`：`op & 2` 时先把目标清 0（覆盖语义），`op & 1` 选 unsigned；pair 和按目标宽度截断（ADDLP/ADALP 无饱和形式） |
| `xlt/src/vec.h` | 更新 `xlt_vec_adalp` 的 op 契约注释（bit0=unsigned，bit1=pair-only） |
| JIT（`xlt/src/lift.cpp`） | 无需新代码：`kVecAdalp` 分支把 `vec_op/width/count` 与 vd/vn 传给 `xlt_vec_adalp`，pair-only 时 vd 入参被忽略 |
| P2（`xlt/src/p2.cpp`） | 同上，复用 `kVecAdalp` case |
| `xlt/tests/decode_test.cpp` | 新增 `test_pair_addl()`：8 组编码 + kernel 停点字 `0x6e20292c`（v12.8h, v9.16b） |
| `xlt/tests/fixtures/p2/uaddlp/` | `start.S`（23 个打印点）、`link.ld`、`build.sh`、`expected.txt`（TCG oracle） |
| `xlt/tests/uaddlp_engine_test` | JIT 与 P2 两条路径分别跑 fixture，与 oracle sha256 比对 |
| `xlt/qemu/p2/run.sh` | 新增 `p2-uaddlp`：`-M xlt` 与 TCG 输出逐字节比对 |

实现要点：

- **非饱和**：pair 和 = sign/zero-extend(e0) + sign/zero-extend(e1)，写回目标元素宽度并截断；
  这对 `.4s`/`.2d` 的 `0x7fffffff+0x7fffffff`、`0xffffffff+0xffffffff` 很关键（TCG 也不饱和）。
- **覆盖目标**：ADDLP 不读旧 vd（与 ADALP 的累加不同）；fixture 第 9 组先用 `movi v0.16b,#0xad`
  污染目标，再验证结果与干净目标一致。
- **Q=0**：目标高半清零（沿用 `lanes*seb == 8` 的既有处理）。
- **别名**：vd==vn 时先取源再写目标（`xlt_vec_adalp` 内部按值传递），fixture 第 14 组验证。

## 3. 测试与结果

### 3.1 单元/引擎测试

- `decode_test`：35/35 binaries PASS；新增 8 组编码（含 `.8b→.4h`、`.4h→.2s`、`.2s→.1d` 的 Q=0 形式）。
- `uaddlp_engine_test`：JIT `xlt run uaddlp.elf` 与 P2 `XLT_P2_AFTER_PC=0x40080000 xlt run` 的输出
  sha256 均等于 oracle `3313d214e6a6…`。
- TCG oracle：23 行、759 B，覆盖 6 种 arrangement × signed/unsigned、Q=0、目标污染、
  0x7f/0x80/0xff 边界、`0xffff/0xffffffff` 大数对、vd==vn 别名。

### 3.2 QEMU 套件

| 套件 | 结果 |
|---|---|
| `xlt/qemu/p1/run.sh` | PASS（16 项，含 accel-needs-machine rc=1） |
| `xlt/qemu/p2/run.sh` | PASS：p2-mmu 470 B、p2-semihost 19 B、p2-exc 419 B、p2-irq 316 B、p2-exc-off 26 B、p2-uaddlp **759 B** 全部 TCG/xlt 逐字节一致 |
| `mmio_guard_test` | PASS（对 fresh QEMU 二进制） |
| `make -C xlt test` | 35/35 PASS（默认 `XLT_JIT_MMU=1`） |

## 4. 7G 验证

`-smp 1`（fresh vars、fresh 7G image `/data3/xlt-work/t272-fresh.img`、`XLT_CACHE=off`）：

| 观测 | 值 |
|---|---|
| wall | 130.01 s |
| serial | 34,950 B，sha256 `c4ff9f703530106fce665ba56d2b5a37261870683a094263c447011c445a395d` |
| rc | 0 |
| 关键行 | `hakios: exec pid=1 path=/sbin/launchd`（行 139）→ `load_init_program: failed loading /sbin/launchd: errno 8`（141）→ `panic(cpu 0 ... errno 8 @kern_exec.c:7161)`（142） |
| `unsupported P2 instruction` | **0**（qemu.err 0 字节） |

`-smp 4` 确认（`/data3/xlt-work/t272-fresh2.img`，300 s 预算）：

- serial 8,513 B，走到 `BSD root: md0, major 1, minor 0`（t≈80 s）；
- `unsupported P2 instruction`/`uaddlp` 0 次；
- run 以 rc=70、stderr 为空结束，serial 末尾 `NeNesN`——属既有 SMP/串口问题（t301），
  不是本指令缺口。

rebase 复验（`823aad7` + 本提交，`/data3/xlt-work/t272-fresh.img`，300 s 预算）：

| 观测 | 值 |
|---|---|
| wall | 115.01 s |
| serial | 34,734 B，sha256 `6de1d37b8f0a1f51e36b03694276c4a4256daa64d63de14672526c1a0aa28b96` |
| rc | 0 |
| 关键行 | 行 139 `hakios: exec pid=1 path=/sbin/launchd` → 行 141 `errno 8` → 行 142 panic `@kern_exec.c:7161` |
| `unsupported P2 instruction` | **0** |

日志：`/data3/xlt-logs/t303/smp1-uaddlp/`、`/data3/xlt-logs/t303/smp4-uaddlp/`、
`/data3/xlt-logs/t303/smp1-rebased/`；runner `/data3/xlt-logs/t303/run7g.py`。

## 5. 复现

```bash
cd /data3/xlt-work/t303
make -C xlt -j16 test                     # 35/35，含 uaddlp_engine_test
xlt/build/xlt run xlt/build/fixtures/p2/uaddlp.elf
XLT_P2_AFTER_PC=0x40080000 xlt/build/xlt run xlt/build/fixtures/p2/uaddlp.elf
XLT_XLT_QEMU=$PWD/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 bash xlt/qemu/p2/run.sh
python3 /data3/xlt-logs/t303/run7g.py smp1 /data3/xlt-work/t303/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 /data3/xlt-work/t272-fresh.img 1 420
```

产物 sha256：

- `xlt/build/xlt` `139ba33977b8e39d90f71e8e5d2a6bc1dc438377d44f07bd06a191b526d3e305`
- `uaddlp.elf` `887e31141fd9c44cf33bd30379f1b6aac0b9f88ac1c73ade45e4c0ca2c1f695e`
- `qemu-system-aarch64` `17871eb03b68ace5a791f09e2b8b1f192a6e88a3896d73b482bb4179020c4519`
- `expected.txt` `3313d214e6a694b1fab3f16d47774b10cc8a9d92bc4264dadf1e2739263d2ef2`

## 6. 已知限制

- 非法 arrangement（如源不是 8/16 字节、目标宽度不是 2×源）走 `unsupported`，不静默错译。
- `uaddlp/saddlp` 与 `uadalp/sadalp` 共享 `kVecAdalp` 的 IR 形状（JIT 侧多传一个旧 vd，pair-only 时不用）；
  指令语义由 `vec_op` 区分，trace 里 mnemonic 仍显示具体名字。
- `-smp 4` 的后续问题（rc=70 / 串口尾字节）不在本任务范围，见 t301/t298。
