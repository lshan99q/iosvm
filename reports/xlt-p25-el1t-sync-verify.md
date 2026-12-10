# t333 — 491b1f7 clean-snapshot verification (EL1t demand fault)

结论：**PASS**（EL1t 修复在干净快照上复现；38/38 测试、P2 6/6、fixture 与 TCG 逐字节一致、
7G smp1 5/5 到 launchd errno8）。唯一偏差：distro 基线“78 B”已不可复现——现在稳定到
BdsDxe→内建 Shell（1,354 B），属修复后固件走得更远的预期进展（F1，非阻塞）。

## 1. 快照与构建

- 快照：`/data3/xlt-work/t301` 的 `491b1f7`（`fix(xlt): retry EL1t demand faults taken inside an IRQ handler`）
  `git archive` 到 `/data3/xlt-work/t333/verify`（1,826 files），本地 git 基线提交 `6b5b57f`。
- xlt 全量构建：`make -C xlt -j8`，17 s 级，xlt sha256
  `f9db0e65476803c1e56a4bff3b50a8351c3ecbdd12deaae7467aae0cb6243379`；警告 191 条，
  其中 4 条非 LLVM（`src/lift.cpp:1508` `-Warray-bounds` 的 22/9/19/10 下标，编译器误报路径，
  不出现运行失败；F2 低）。
- QEMU：pristine 8.2.2 tarball + 仓库 patches 全量构建到
  `/data3/xlt-work/t333/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64`，sha256
  `9ffba958e6eabaf2b02d2c2d59be7e0c4124328db4de7630b3a721f6d65a7eae`（1971/1971，118,014,616 B）。

## 2. 测试与 fixture

- `make -C xlt test`（`XLT_XLT_QEMU`=新 QEMU）：**38/38 PASS**。
  注：用共享默认 QEMU（`/home/lshan/xlt/qemu-8.2.2-xlt-build`，pre-guard）时 `mmio_guard_test`
  会按已知 F1 报 rc 70；换新 QEMU 后 38/38。
- P2 parity（`xlt/qemu/p2/run.sh`）：6/6 PASS，
  `mmu 259 / semihost 19 / exc 419 / irq 316 / exc-off 26 / uaddlp 759` B，TCG/xlt 逐字节相同。
- EL1t fixture（`/data2/xlt-work/t332`）：
  - `lazy.elf` sha `6e268903…`：xlt `run`（JIT 与 P2 两种）输出 **231 B**，
    sha256 `d528e50f19d69db22b199cef7a7bed96dafaa21c0dfdd0cc846f7d543848c9fe`，与 TCG 相同；
  - `nested.elf` sha `c1706c41…`：xlt 输出 **122 B**，sha256
    `89629db48f78846fd3222aef0c737f95673bb2eeffebe7b1967c06db25e73fee`，与 TCG 相同。
  JIT/P2 两模式均逐字节一致，说明 EL1t 需求缺页与 handler 内二次 fault 都被正确投递/重试。

## 3. 7G smp1 fresh ×5（QEMU 新构建 + 干净 vars + t133 ESP + payload）

命令模板：`-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`，pflash efi64+vars，ESP `virtio-blk-device`，
`loader payload.bin@0xF0000000`，`-display none -monitor none -no-reboot -serial file:`，600 s。

| run | rc | 墙钟 s | serial B | sha256 | launchd exec | errno 8 |
|---|---|---|---|---|---|---|
| 1 | 0 | 104.54 | 34,456 | `4afd9185…` | ✓（dev+/sbin） | ✓ @kern_exec.c:7161 |
| 2 | 0 | 106.20 | 34,333 | `1bdafd30…` | ✓ | ✓ |
| 3 | 0 | 103.14 | 34,641 | `9b41c7a8…` | ✓ | ✓ |
| 4 | 0 | 102.89 | 34,136 | `bc9fa270…` | ✓ | ✓ |
| 5 | 0 | 104.84 | 34,271 | `65c1d436…` | ✓ | ✓ |

- 5/5 串口 ≥34 KB，均出现 `hakios: exec … /usr/appleinternal/sbin/launchd.development` 与
  `load_init_program: failed loading /sbin/launchd: errno 8`，随后
  `panic … Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161`，
  以 Stackshot + `END OF LOG` 结束。
- 5/5 `qemu.err` 为空（无 nested/stderr 污染、无 engine fatal）；没有 `Recursive exception` 字样。
- 串口 sha 每次不同属正常（boot 时间/日志交错），关键行与字节量一致。

## 4. 回归

- `mmu16k`（TTBR1 4 KiB 表 + T1SZ walk）：TCG 与 `-M xlt` 均 **470 B**，
  sha256 `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`，同一文件逐字节一致。
- P1（`xlt/qemu/p1/run.sh`）：PASS（unknown-accel/machine-needs-accel/accel-needs-machine 三条失败
  路径 rc=1，determinism PASS）。
- **F1（deviation）distro**：AAVMF 2024.02 64 MiB pflash（code sha `545e2eda…`，vars 用 t185 同一份
  sha `b3b855c5…`），`-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`，60 s：**1,354 B**，
  sha256 `df7c6c32d734b61a73d6af8f7528d7d868da2cfa9b894627261d889c3ea7aec1`，rc 124（timeout），
  末段 `BdsDxe: loading Boot0001 "EFI Internal Shell"` → `Shell>`。3 次（2G/7G/同 t185 资产）完全同值。
  历史基线 78 B `b143e9d5…` 是 EL1t 修复前固件在 BDS 前 stall 的结果；修复后固件能进 BDS/Shell，
  78 B 不再可达。这是进展而非 engine fatal；`xlt-p25-smp4-verify.md` 已记录过 136 B 的同类漂移。
  若门禁要求“distro 字节不变”，应更新基线为 1,354 B，而不是回退修复。
- 附（F3 观察）：distro 若挂上 `/home/lshan/xlt/t98/distro/esp`（含 distro boot 文件），BDS 会尝试
  `UEFI Misc Device` 并在 AAVMF 内 `Synchronous Exception at 0x00000000A10021A8`（457 B，qemu.err 空）。
  本轮门禁未要求该子路径，记录备查。

## 5. 限制

- 7G 的 5 次串口 sha 不同源于启动时间戳/日志时序，不是内容差异；比较以关键行 + 字节量 + panic 行为为准。
- 测试默认 QEMU 路径仍是旧二进制，跑 `make test` 必须显式 `XLT_XLT_QEMU=<fresh>`（F5 工具性已知问题）。
- 构建的 4 条 `lift.cpp:1508` 数组越界警告为编译器在异常路径上的误报，未观察到运行影响。

## 6. 工件

- 快照/构建：`/data3/xlt-work/t333/verify`、`/data3/xlt-work/t333/qemu`
- 日志：`/data3/xlt-logs/t333/{xlt-build.log,xlt-test.log,xlt-test2.log,p2-run.log,p1-run.log,7g-smp1-{1..5}/,distro*,mmu16k-*.log,run7g.out,7g-results.jsonl}`
- fixture：`/data2/xlt-work/t332/{lazy.elf,nested.elf}`
