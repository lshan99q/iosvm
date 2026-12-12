# xlt P2.4 长跑确认：仅是慢，不是卡死 —— 1500 s 7G DEBUG+ESP+payload（t152）

状态：完成（report-only，未改仓库代码）。
日期：2026-12-06 02:03–02:18 +08:00（单跑，host load 1.2–2.7）。
结论：**“只是慢”成立**。xlt 在 541.1 s 打出 `jumping to f745d4a8`，flush 循环约 565 s 开始、~835 s 结束，839.9 s 已进入 kernel 并执行到 `ingcache_zone+0x24`，随后停在不支持的 SIMD 逻辑指令 `orr v0.16b, v0.16b, v1.16b`（rc=70），串口停在 26,628 B；未到 `pmap_startup` / Darwin banner / panic。

## 1. 构建与单跑条件

| 项 | 值 |
|---|---|
| HEAD | `7b9e2d408249808254a6814f6908f189d59aa122`（worktree 含 code t147 采样等未提交修改） |
| xlt 构建 | `make -C xlt clean && make -C xlt -j16`，rc=0，13.03 s；binary `xlt/build/xlt` 10,924,776 B，sha256 `0ed2b7a2583e22fbfafc7064d3422d100e904a39fa26cbe89a3afdfdc0a40139` |
| QEMU 构建 | `QEMU_WORK_DIR=/data2/xlt-work/t152/qemu bash xlt/qemu/build-xlt.sh`，rc=0，134.16 s；binary 112,522,256 B，sha256 `46a0ba2ac46f420edde7750ba1022bbed450054490a8ba2f4d8d097144be1afe`；`-M xlt` + `-accel xlt` 均可见 |
| 固件/VARS | `QEMU_EFI_64M.fd` sha256 `2b7fa1f7…`；fresh `QEMU_VARS_64M.fd` 拷贝 sha256 `1b48a285…` |
| ESP | `/data2/xlt-work/t152/esp`（从 t133 esp 复制，vvfat rw）；`BOOTAA64.EFI` sha256 `90635665…` |
| payload | `payload.bin` 19,969,368 B sha256 `74a987b8…`，`-device loader,addr=0xF0000000,force-raw=on` |
| 机器 | `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none`，`-serial file:`，timeout 1500 |
| 心跳 | `XLT_HB=10`（仅环境变量，默认关） |

命令见 `/data3/xlt-logs/t152/command-long1500.txt`；元数据 `/data3/xlt-logs/t152/run-meta.txt`。

## 2. 时间线（timeline 20 ms 轮询 + XLTHB）

| 事件 | 串口字节 | 墙钟（s） |
|---|---|---|
| 启动 | 0 | 0 |
| `jumping to f745d4a8`（行 246） | 26,628 | **541.1** |
| flush 循环前段（pc 0xa1005490） | 26,628 | 560.0 |
| flush 循环中（pc 0xa1005508） | 26,628 | 570.0 |
| flush 循环中（pc 0xa1005510，最后心跳） | 26,628 | 830.0 |
| kernel 内停止（`ingcache_zone+0x24`） | 26,628 | **839.88**（rc=70，839.98 退出） |

- 串口最终 26,628 B，sha256 `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`（与 t132/t142 相同前缀，无 Darwin）。
- 未出现 `pmap_startup`（约 26,656 B 相位）、`Darwin Kernel Version`、panic/Stackshot。
- 最终 rc=**70**（engine 主动退出，不是 124 超时）。

## 3. 吞吐与“慢”的量化

心跳 insns 速率（P2 退休指令）：
- 570 s：499,849,104；830 s：697,703,602 → (697.70−499.85)/260 s ≈ **0.761 M insn/s**（host load 2–3，单跑）。
- 循环期间 pc 始终在 0xa1005504/0a1005508/0a1005510，说明 xlt 确实在推进该 `dc civac` 循环，而不是停住。

flush 循环判据（t150 oracle）：40,797,695 次迭代、x8=0x40、x9 0xF4000040→0x18FA18000、循环体 4 insns。
- xlt 循环开始约 565 s（560 s 还在 0xa1005490 前置 setup），最后心跳 830 s 仍在循环，kernel 停止发生在 839.9 s → 循环耗时约 **265–275 s**（≈148–154k iter/s）。
- 与 TCG 对比：TCG flush 4.21 s → xlt 约 **63–65×** 慢。
- 按期望 40,797,695 次迭代计，265–275 s 量级完全一致；xlt 没有逻辑死循环。

关键 milestone 对比（TCG t148）：

| milestone | TCG（t148） | xlt（t152） | 倍率 |
|---|---|---|---|
| `jumping` / kernel 入口可达 | 6.07 s | 541.1 s（jump 打印） | ≈89× |
| flush 循环（40.8M iter） | 4.21 s | ≈265–275 s | ≈63–65× |
| kernel 内（本跑到 `ingcache_zone`） | 6.07 s（入口）→7.04 s pmap | 839.9 s | ≈138× |
| pmap_startup / Darwin / panic | 7.04 / 6.94 / 8.23 s | 未到（先停） | — |

## 4. 停点：kernel 内第一个新 gap

- xlt stderr：`xlt: unsupported P2 instruction 4ea11c00 at fffffff0074655e4`。
- PC `0xFFFFFFF0074655E4` = kernel `__TEXT` base `0xFFFFFFF007004000` + **0x4615E4**；符号表最近符号 `ingcache_zone` + **0x24**（kernel Mach-O __TEXT_EXEC）。
- 指令 `0x4EA11C00` = **`orr v0.16b, v0.16b, v1.16b`**（SIMD 逻辑/ORR vector），xlt 当前未实现。
- 串口仍 26,628 B：kernel 尚未打印 Darwin banner（loader banner 已打印），因此停在 kernel 早期初始化，不是 panic。

## 5. 结论与建议

1. **慢已确认**：xlt 走完了 40.8M 次 `dc civac` 循环（≈4.5 min），按预期速率推进；不是 flush 循环卡死/逻辑错误。
2. 若按 TCG 时间线，xlt 已进入 kernel，但受限于解释器吞吐（0.76 M insn/s），到 kernel 入口耗时 ≈840 s；pmap/Darwin/panic 尚未到达。
3. 当前新 blocker 是 SIMD `ORR (vector)`（`4ea11c00`，kernel `ingcache_zone+0x24`），不是时间不够；继续加时也会停在这里。
4. 若要跑到 `pmap_startup`，需先实现该 SIMD 逻辑指令；时间预算上，即便指令补齐，按 0.76 M insn/s 和 TCG 的 kernel 指令量估计，pmap/Darwin 还需可观时间（不适合短超时验证）。

## 6. 工件

| 文件 | 说明 |
|---|---|
| `/data3/xlt-logs/t152/serial-long1500.log` | 26,628 B，sha256 `cf8a777b…` |
| `/data3/xlt-logs/t152/err-long1500.log` | XLTHB/XLTPCDUMP + 停点 stderr |
| `/data3/xlt-logs/t152/timeline-long1500.tsv` | 20 ms 串口字节/时间 |
| `/data3/xlt-logs/t152/load-long1500.tsv` | 60 s host load |
| `/data3/xlt-logs/t152/rc-long1500.txt` | `rc=70 elapsed=839.975s serial=26628B` |
| `/data3/xlt-logs/t152/command-long1500.txt` | 完整 QEMU 命令行 |
| `/data2/xlt-work/t152/run_long.py` | 本次 runner（XLT_HB=10、timeline、load） |
| `/data2/xlt-work/t152/{esp,vars-long1500.fd,qemu/…}` | ESP/vars/构建产物 |

门禁：`provenance-check` clean（637 tracked）；`check-links` 57/415（main 基线）。未修改仓库文件，仅新增本报告。
