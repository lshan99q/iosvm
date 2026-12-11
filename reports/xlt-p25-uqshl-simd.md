# xlt P2.5 — NEON 饱和移位指令族（UQSHL/SQSHL/SQSHLU/UQRSHL/SQRSHL）

日期：2026-12-10
任务：t339（12G smp1 冒烟停在 `_adler32_arm_neon+0x370` 的 `uqshl v30.4s, v30.4s, #6`）

## 结论

`uqshl v30.4s, v30.4s, #6`（词 `6f2677de`）在 `0xfffffff00759aeec` 报
`unsupported P2 instruction`。本次补齐 NEON 饱和移位立即数族并顺带核对寄存器族：

- 立即数：`uqshl`（vec_op 16）、`sqshl`（17）、`sqshlu`（18）；A64 没有 `uqshlu`（已确认 capstone 无该 id）。
- 寄存器：`uqshl`（3）、`sqshl`（2）、`uqrshl`（5）、`sqrshl`（4），复用既有 `kshiftReg` 通道；
  `ushl`/`sshl` 语义保持不变。
- 解码：`uqshl/sqshl` 的操作数 2 不是立即数时降级为寄存器形式；其余按 imm 形式处理。
- 语义要点：左移不做 rounding（rounding 只用于右移）；无符号路径用零扩展（不是 sign-extend），
  比较 `(x >> (bits-shift)) != 0` 判定溢出后饱和；有符号用 `(hi>>shift)/(lo>>shift)` 夹取；
  `sqshlu` 输入有符号、输出无符号（`[0, 2^bits-1]`）。

## 改动

| 文件 | 内容 |
| --- | --- |
| `xlt/src/xlt_insn.h` | 无（`kVecShiftImm`/`kVecShiftReg` 与 `vec_op` 通道已存在） |
| `xlt/src/decode.cpp` | `map_opcode` 增加 UQSHL/SQSHL/SQSHLU/UQRSHL/SQRSHL；`kVecShiftImm` 非立即数降级；新的 vec_op 分发 |
| `xlt/src/vec.cpp` | `xlt_vec_shift_imm` op 16–18；`xlt_vec_shift_reg` 重写 op 0–5（sat/clamp + 右移 rounding） |
| `xlt/tests/decode_test.cpp` | `test_vector_saturating_shift` 覆盖 7 种编码（含内核 `6f2677de`） |
| `xlt/tests/fixtures/p2/satshift/*` | 新 fixture：17 组 4s/8h/16b 边界（0x7fffffff/0x80000000/0x00ff/0xffff/0x8000、shift 0/1/6/7/31、寄存器移位 ±） |
| `xlt/qemu/p2/run.sh` | satshift 纳入 P2 gate：JIT 与 `XLT_P2_FORCE=1` 均与 TCG reference 逐字节一致 |

## 验证

| 项 | 结果 |
| --- | --- |
| TCG reference（`-M virt -accel tcg -semihosting`） | 17 行，`sha256=1d4a12fc…` |
| JIT | 与 TCG 同 sha（`xlt/build/xlt` `70e7cce9…`） |
| P2（`XLT_P2_FORCE=1`） | 与 TCG 同 sha |
| fixture ELF | `sha256=f69bccca…` |
| `make -C xlt test` | 34/34 PASS（decode_test 1516 checks） |
| `bash xlt/qemu/p2/run.sh` | PASS（P2.1/P2.2/P2.3 + satshift jit/p2） |
| 7G smp1（150 s） | 通过 adler32，到达 exec 阶段，停在 launchd 缺失（见下） |
| 12G smp1（130 s） | 同上：`hakios: exec pid=1 path=/sbin/launchd` → `failed loading … errno 8` → `panic @kern_exec.c:7161`，与 TCG 同镜像行为一致 |

QEMU（含新 libxlt）：`/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64`，`sha256=ae37dd91…`。

## 下一停点 / 审计

12G/7G 现在都走到 `load_init_program → execve` 完成，停在镜像自身缺 `/sbin/launchd`（ENOENT），
这属于 ESP 内容不足，不是引擎缺陷；TCG 用同一镜像同样停在 `kern_exec.c:7161`。

`_adler32_arm_neon` 扫描（`/tmp/kops`，覆盖 0x1000 字节）只剩一条未支持指令：

- `0x6e20292c` at `0xfffffff00759aed0` = `uaddlp v12.8h, v9.16b`（UADDLP，pairwise add long，未实现）
- 其余 56 条唯一指令均已支持（ushll/uaddw/umull/mla/addp/cnt 等）

`uaddlp` 只有真实 launchd 数据进入 adler32 校验时才会触发，是下一个已知缺口，本次不实现。

## 复现

```sh
xlt/tests/fixtures/p2/satshift/build.sh
xlt/build/xlt run xlt/build/fixtures/p2/satshift.elf          # JIT
XLT_P2_FORCE=1 xlt/build/xlt run xlt/build/fixtures/p2/satshift.elf   # P2
# TCG reference: qemu-system-aarch64 -M virt -accel tcg -semihosting -cpu cortex-a76 \
#   -smp 1 -m 256M -kernel satshift.elf -display none -monitor none -no-reboot  (rc=1, stderr=reference)
```
