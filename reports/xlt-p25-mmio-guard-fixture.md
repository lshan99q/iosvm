# xlt P2.5 — F1 的高半区 / bad-PA 回归 fixture（t291）

**结论：F1 现在有可执行回归资产了。** 一个 12 行的串口契约 + 一个 TCG-vs-xlt 逐字节比较的
测试，在**不动引擎**的前提下把“非法物理地址必须变成 guest 同步 abort”钉住：

* TCG oracle（`-M virt,gic-version=3`）11 个 case 全部按设计给出 `ok`/`fault`；
* 当前 xlt（e2dc314 + 宿主 12/08 19:21 的 `-M xlt` 构建）在 `M1-high-read` 处
  `xlt: guest MMIO read failed` + **rc 70**，stdout 是 oracle 的严格前缀 —— 正是 t290 判定的 F1；
* `XFAIL_MMIO_GUARD=1` 下测试 PASS（登记为已知失败），修复后去掉该变量即转正。

交付物在隔离 worktree `/data2/xlt-work/t291/tree`（基线 `e2dc314`，未推远端、未动共享树源码）：

| 文件 | 说明 |
| --- | --- |
| `xlt/tests/fixtures/p2/mmio_guard/{start.S,link.ld,mmio_guard.c,build.sh,README.md}` | fixture 与用例 |
| `xlt/tests/mmio_guard_test.cpp` | TCG oracle + xlt 对比 + XFAIL 登记 |
| `/data2/xlt-work/t291/p25-mmio-guard.patch` | 上述全部改动（含本报告） |

## 1. 用例与 oracle

每条 case 输出一行 `mmio-guard:<case>:<ok|fault|bad>`；`bad` 只在“访问完成但值不对”时出现
（静默 0 的典型表现），TCG 正常不会输出。`mmio-guard:done:ok` 收尾，随后 `hvc #0` +
`x0=PSCI_SYSTEM_OFF` 让两种加速器都 rc 0。

TCG（`-M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 256M`）实测输出：

```
mmio-guard:M4-ram:ok
G
mmio-guard:M3-pl011:ok
mmio-guard:M3-gicd:ok
mmio-guard:M3-gicr:ok
mmio-guard:M3-gicr-waker:ok
mmio-guard:M3-fwcfg:ok
G
mmio-guard:M3-pl011-mmu:ok
mmio-guard:M6-unmapped-read:fault
mmio-guard:M6-unmapped-write:fault
mmio-guard:M1-high-read:fault
mmio-guard:M1-high-write:fault
mmio-guard:done:ok
```

（`G` 是 PL011 写路径的回显，单独成行；测试按 `mmio-guard:` 前缀取 case，忽略它。）

| case | 场景 | MMU | 期望 | TCG 的异常（`-d int` 实测） |
| --- | --- | --- | --- | --- |
| `M4-ram` | `0x40200000` 写-读回环 | 关 | ok | — |
| `M3-pl011` | PL011 `FR` 读 + `DR` 写 | 关 | ok | — |
| `M3-gicd` | `GICD_IIDR`=`0x037a0008` | 关 | ok | — |
| `M3-gicr` / `M3-gicr-waker` | `GICR_TYPER[23:8]`=0 / `WAKER`=`0x6` | 关 | ok | — |
| `M3-fwcfg` | fw_cfg 签名 `0x554d4551` | 关 | ok | — |
| `M3-pl011-mmu` | 同上 PL011，identity map 下 | 开 | ok | — |
| `M6-unmapped-read` | `0x70000000` 未映射读 | 开 | fault | `ESR 0x96000006`，DFSC 0x06 = translation fault, level 2 |
| `M6-unmapped-write` | 同上写 | 开 | fault | `ESR 0x96000046`（DFSC 同上 + WnR） |
| `M1-high-read` | `0xfffffff000000000` 高半区非设备读 | 关 | fault | `ESR 0x96000000`，DFSC 0x00 = address size fault, level 0 |
| `M1-high-write` | `0xfffffffbcaba3a80`（t285 F1 原地址）写 | 关 | fault | `ESR 0x96000040`（DFSC 0x00 + WnR） |

也就是说，真机/TCG 的语义是：**MMU 关闭时地址直接当 PA，超出实现物理地址宽度的访问给
address-size fault 的同步 data abort**；guest 的 vector 能处理、能跳过。F1 的 `exit(70)` 是
引擎独有的行为，不是硬件语义。

`M3-*` 与 `M4` 的作用是反向守卫：修复必须只拦“PA 非法”，不能把设备窗口或 RAM 误判成非法。

### 可选扩展 case

`MMIO_GUARD_EXTENDED=1` 追加 `M3-gicr1`（CPU1 再分布器 `0x080c0008`，需 `-smp 2`）。
当前探针实测：

```
probe:gicr-typer=0x0000000001000011
probe:gicr-waker=0x0000000000000006
probe:gicr1-typer=<xlt 到这里 exit 70>
xlt: guest MMIO read failed
```

这条 case 钉的是 t290 的 P0-4（见 §4），默认不编进 oracle ELF，避免在引擎还没支持多
CPU 再分布器时污染主对比。

## 2. 当前 xlt 的表现（修复前）

`XLT_P2_FORCE=1 qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 256M -kernel mmio_guard.elf`：

```
mmio-guard:M4-ram:ok
G
mmio-guard:M3-pl011:ok
...
mmio-guard:M3-pl011-mmu:ok
mmio-guard:M6-unmapped-read:fault
mmio-guard:M6-unmapped-write:fault
[stderr] xlt: guest MMIO read failed
rc=70
```

* **前面的 9 个 case 与 TCG 完全一致**：MMU 关/开下的设备窗口、RAM、未映射页 walker 路径
  （`deliver_fault`）都是好的；F1 的问题只在“translate 成功但 PA 非法”的宿主桥上。
* 失败点是 **`M1-high-read`（读）**，不是写：确认 t290 表 A 的判断——`address_space_rw`
  的读分支同样返回 `MEMTX_DECODE_ERROR`，引擎同样 `exit(70)`。此前一手现场（t285）只看到了
  写，这里是读的第一次一手复现。
* 单独验证写：把 fixture 的 `M1-high-read` 去掉重编，xlt 同样在
  `M1-high-write` 处 `xlt: guest MMIO write failed` + rc 70。
* 不加 `XLT_P2_FORCE`（默认 JIT/MMU 路径）也是同一现象，说明 F1 不依赖 flat 强制开关。
* 退出码是 70（`xltm_write_mem`/`xltm_read_mem` 的 `exit(70)`），stdout 恰好是 oracle 的前缀，
  所以测试能把它与“真正的输出错位”区分开。

## 3. 测试（`xlt/tests/mmio_guard_test.cpp`）

```sh
# 默认：F1 未修复 → 红，并明确提示登记方式
cd xlt && make test                     # 1 of 28 failed（只有 mmio_guard_test）

# 登记已知失败：绿
XFAIL_MMIO_GUARD=1 make test            # 28/28 pass

# 单独跑
XFAIL_MMIO_GUARD=1 bash tests/run_tests.sh mmio_guard
```

行为细节：

* 缺 QEMU 时打印 `SKIP` 并 rc 0（fixture 测试依赖宿主两个 QEMU 构建，不能进纯单测 CI）；
  缺 ELF 时自动调 `build.sh` 生成。
* 先校验 TCG 输出是否等于 §1 的期望序列（防止 fixture 自己漂移），再逐字节比 xlt。
* XFAIL 只在“**已知 F1 特征**”下生效：rc≠0、stderr 含 `guest MMIO ... failed`、stdout 是
  oracle 的严格前缀；其它任何不一致仍然 FAIL，不会被 XFAIL 吞掉。
* 若开着 `XFAIL_MMIO_GUARD` 却通过，打印 `XPASS — remove XFAIL_MMIO_GUARD`（提示删除登记）。

实测四种分支：

| 场景 | 结果 |
| --- | --- |
| 真实 xlt，无 XFAIL | `FAIL — known F1 gap reproduced (rc=70, ...)`，exit 1 |
| 真实 xlt，`XFAIL_MMIO_GUARD=1` | `XFAIL (registered) — xlt stopped at the high-half case (rc=70)`，exit 0 |
| 假 xlt（wrapper，把 `-M xlt` 转给 TCG） | `pass — xlt matches the TCG oracle (11 cases)`，exit 0 |
| TCG/ELF 缺失 | `SKIP`，exit 0 |

## 4. 给 code5：修复的验收条件与审计修正

**修复后 fixture 必须变成：** xlt 的退出码 0 且 stdout 与 §1 的 13 行逐字节相同。
具体就是两件事：

1. `M1-high-read` / `M1-high-write` 从 `exit(70)` 变成 guest 同步 data abort（fixture 的
   vector 会捕获并把 `ELR+4` 后 `eret`，所以只要 abort 到达 guest 就会打出 `fault`）。
   异常类型不必逐位复制 TCG 的 DFSC（address-size fault 0x00 只是 QEMU 的选择），但必须是
   **同步**异常且在 faulting 指令上（`ELR` 指向该指令），否则 guest 无法跳过。
2. `M3-*`、`M4-ram` 保持 `ok`（守卫不能误伤设备/RAM）；`M6-*` 保持 `fault`（walker 的
   `deliver_fault` 路径本来就对，别把守卫插到 walker 前面）。

**审计遗漏 / 需要修正的点（t290 之后的新证据）：**

* **P0-4 修正**：t290 草稿说“p2 完全没有 GICR”不准确。`xlt/src/p2.cpp:582` 已经建模
  `[0x080a0000, 0x080c0000)`（CPU0 的 128 KiB，含 `GICR_CTLR/WAKER/IGROUPR0/IENABLER0/
  ISENABLER/ISPENDR/IACTIVER/SGI_base`）。真实缺口是 **cpu≥1 的再分布器**
  （`0x080C0000 + 0x20000*n`）：既没有 p2 模型，`hw/arm/xltm.c` 也没有宿主 region，而 DTB
  （`xlt/qemu/patches/0002-hw-arm-add-xlt-machine.patch:492-493`）已经把
  `0x080a0000 + 0x20000 × ncpu` 广告给 guest。探针实测：`0x080c0008` 读 →
  `xlt: guest MMIO read failed` + rc 70。SMP 唤醒会在 GICR 的 WAKER/SGI_base 上踩这个坑。
  修法二选一：p2 按 `ncpu` 复制再分布器窗口（推荐，和现有 GIC 模型同一套寄存器），或让
  xltm 机器建对应 region。
* **读也 fatal**：`address_space_rw` 的读分支同样返回错误（t290 §T1 的推断，现在有 fixture
  一手复现）。P0-2“read_phys/write_phys 可失败并上抛 abort”必须两面都改，只改写会留下
  `M1-high-read` 红。
* **F1 的第一现场是读还是写**取决于 EDK2 当次执行路径；本 fixture 固定先读后写，让两种
  形态都有覆盖。

## 5. 复现

```sh
# 建 worktree（只读基线，可随时删）
git worktree add --detach /data2/xlt-work/t291/tree e2dc314

# 构建 fixture + 测试
cd /data2/xlt-work/t291/tree/xlt
make -j"$(nproc)" tests/../build/tests/mmio_guard_test   # 或 make test
XFAIL_MMIO_GUARD=1 bash tests/run_tests.sh mmio_guard     # PASS（登记）
bash tests/run_tests.sh mmio_guard                        # FAIL（F1 未修）

# 手工看两边 stdout
xlt/tests/fixtures/p2/mmio_guard/build.sh
/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 -M virt,gic-version=3 -accel tcg \
  -cpu cortex-a76 -smp 1 -m 256M -kernel xlt/build/fixtures/p2/mmio_guard.elf \
  -display none -serial stdio -monitor none -no-reboot -net none
XLT_P2_FORCE=1 /home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64 -M xlt -accel xlt \
  -cpu cortex-a76 -smp 1 -m 256M -kernel xlt/build/fixtures/p2/mmio_guard.elf \
  -display none -serial stdio -monitor none -no-reboot
```

QEMU 路径可用 `XLT_TCG_QEMU` / `XLT_XLT_QEMU` 覆盖（默认值与 `xlt/qemu/p2/run.sh` 一致）。

## 6. 回退与边界

* 未修改引擎（`xlt/src/*`）、未改 Makefile/`run_tests.sh`（测试二进制由既有的
  `tests/*_test.cpp` 通配自动纳入）、未提交、未推远端。
* 共享树 `/home/lshan/iosvm&o` 只多了一份本报告的副本（`reports/xlt-p25-mmio-guard-fixture.md`，
  未跟踪），源码与其它人的改动未触碰。
* 删除方式：`git worktree remove /data2/xlt-work/t291/tree --force`（保留 worktree 也可）。
* 临时探针与日志在 `/data3/xlt-logs/t291/`、`/data2/xlt-work/t291/probe/`。
