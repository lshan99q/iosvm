# `mmio_guard` — F1（高半区 bad-PA / 宿主 MMIO 无 abort 兜底）回归 fixture

这个 fixture 把 t290 审计（`reports/xlt-p25-mmio-audit.md`）里 F1 的契约钉成可执行断言：
**引擎对 guest 的非法物理地址访存，必须像真硬件一样给 guest 一个同步异常，不能把
`address_space_rw` 的失败变成宿主进程 `exit(70)`，也不能静默返回 0。**

## 背景（F1）

`-M xlt` 在 EDK2 启动早期执行一条 MMU 关闭状态下的写：

```
addr=0xfffffffbcaba3a80  pc=0xfffffff0072c907c  (str x3,x4,[x1],#0x10)
```

引擎的 flat 路径把 guest VA 直接当 PA 交给宿主 `address_space_rw`，QEMU 对未分配地址返回
`MEMTX_DECODE_ERROR`，于是：

```
xlt: guest MMIO write failed
```

整个 VM 进程以 70 退出。真机/TCG 给的是同步 abort（address-size fault 或 external abort），
guest 的 vector 可以处理。

## 用例

每例向串口输出一行 `mmio-guard:<case>:<ok|fault|bad>`：

| case | 场景 | MMU | 期望 |
| --- | --- | --- | --- |
| `M4-ram` | `0x40200000` 写-读回环 | 关 | `ok` |
| `M3-pl011` | PL011 `FR` 读 + `DR` 写（`G` 单独成行） | 关 | `ok` |
| `M3-gicd` | `GICD_IIDR` = `0x037a0008` | 关 | `ok` |
| `M3-gicr` | `GICR_TYPER[23:8]` = 0（CPU0） | 关 | `ok` |
| `M3-gicr-waker` | `GICR_WAKER` = `0x6` | 关 | `ok` |
| `M3-fwcfg` | fw_cfg 签名 = `0x554d4551`（`QEMU`） | 关 | `ok` |
| `M3-pl011-mmu` | 同上 PL011，但 MMU 已开（identity map） | 开 | `ok` |
| `M6-unmapped-read` | `0x70000000` 未映射页读 | 开 | `fault` |
| `M6-unmapped-write` | `0x70000000` 未映射页写 | 开 | `fault` |
| `M1-high-read` | `0xfffffff000000000` 高半区非设备读 | 关 | `fault` |
| `M1-high-write` | `0xfffffffbcaba3a80`（F1 原地址）写 | 关 | `fault` |

`fault` 由 fixture 的 vector 捕获：handler 记录 `ESR_EL1/FAR_EL1/ELR_EL1`，把 `ELR_EL1 + 4`
写回后 `eret`，所以一个 ELF 能跑完所有 case。`bad` 表示访问“完成”了但读回值不对（引擎静默 0
的典型表现），TCG 正常不会出现。

`mmio-guard:done:ok` 收尾，然后 `hvc #0` + `x0 = PSCI_SYSTEM_OFF (0x84000008)` 让 TCG 与 `-M xlt`
都干净退出（rc 0）。

### 扩展用例（默认不编进 oracle ELF）

`MMIO_GUARD_EXTENDED=1` 追加 `M3-gicr1`：CPU1 的 `GICR_TYPER`（`0x080c0008`）。
p2 的 GIC 模型只覆盖 `[0x080a0000, 0x080c0000)`，xlt 机器的 DTB 却广告了
`0x080a0000 + 0x20000 × ncpu`，第二个再分布器既无模型也无宿主 region → 目前是
`xlt: guest MMIO read failed` + `exit(70)`（t290 审计 P0-4，SMP 唤醒的硬阻塞）。
这个 case 需要 `-smp 2` 才有意义；在 code5 补上多 CPU 再分布器之前它保持红。

### 探针模式

`MMIO_GUARD_PROBE=1` 只打印原始寄存器值（`probe:gicd-iidr=...` 等），用于重建 oracle 常量。

## 构建与运行

```sh
# 构建（默认 repo/build/fixtures/p2/mmio_guard.elf）
xlt/tests/fixtures/p2/mmio_guard/build.sh

# TCG oracle
qemu-system-aarch64 -M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 256M \
    -kernel xlt/build/fixtures/p2/mmio_guard.elf -display none -serial stdio \
    -monitor none -no-reboot -net none

# -M xlt（当前实现：跑到 M1-high-read 就 exit 70）
XLT_P2_FORCE=1 qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 256M \
    -kernel xlt/build/fixtures/p2/mmio_guard.elf -display none -serial stdio \
    -monitor none -no-reboot
```

TCG 的 stdout 就是 oracle；`xlt/tests/mmio_guard_test.cpp` 逐字节比较两者。

测试默认优先使用本树构建的加速器（`<repo>/build/qemu/qemu-8.2.2-xlt-build/`），
再退回 `XLT_XLT_QEMU`/安装路径；F1 守护缺席的旧二进制会用同一个
`guest MMIO ... failed` 症状冒充回归，所以失败信息会打印实际使用的二进制并提示重建。

## 设计注意

* `VBAR_EL1` 必须在**任何**可能 fault 的访存之前设置：M1 用例跑在 `mmu_on()` 之前。
* MMU 开后的映射：`L1[VA[38:30]]` → L2，`L2[VA[29:21]]` 是 2 MiB 块。`0x40000000`
  在 `L1[1]`，`0x08000000/0x09000000` 在 `L1[0]`，`0x70000000` 与 `0x40000000` 共用
  `L1[1]`，因此 M6 复用的是 `l2_ram[0x180]` 这个“空”项（level-2 translation fault）。
* PL011 在 MMU 开时按 device block 映射（`MAIR` attr1 = nGnRnE），否则 TCG 下串口会停摆。
* M1 用例放在最后：TCG 对 MMU 关的高地址访存给同步 external/address-size abort，之后
  再跑 MMU-on 代码时串口会停摆（TCG 行为怪癖），所以让 M1 收尾。
