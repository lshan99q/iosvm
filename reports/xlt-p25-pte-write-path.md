# xlt P2.5 — PID1 copyout 对 user VA 0x4000 的 PTE 写/读路径（t272）

> 结论：**读错表（walker 读错了根表的另外 2 KiB 半页）**。既不是 pmap_enter 写错表，也不是写丢失。
> `DEVELOPMENT_ARM64_BCM2837` 是 `__ARM64_PMAP_SUBPAGE_L1__` + 38-bit VA（T0SZ=26）几何：level-1 只有
> 8 个索引位，根表 256 项 = 2 KiB，硬件只要求 **2 KiB 对齐**，XNU 也确实把根表放在页内偏移 0x800 处
> （`TTBR0_EL1=0x1000190563800` → 根表 PA **0x190563800**）。旧 walker 用 4 KiB 粒度掩码
> `& 0x0000fffffffff000`，于是每次都去读同一物理页的**另外半页** 0x190563000（那里没有 PTE），
> 报 DFSC=5（level-1 translation fault），`ERET` 回 `__bcopyout` 的同一条 `stp x3,x4,[x1],#16`，
> 形成 17k 次 livelock。pmap_enter 一直在正确地往 0x190563800 写。
>
> 修复后同一次 7G 启动：`BSD root: md0` → `hakios: exec pid=1 /sbin/launchd` → panic(errno 8)，
> 0x4000 的 store fault 只发生 **1 次**（page-in 首触），livelock 消失。

## 1. 三个候选的裁决

| 候选 | 观测 | 裁决 |
| --- | --- | --- |
| 写错表（pmap_enter 的表 ≠ TTBR0 的表） | pmap_enter 的写入物理落点是 **0x190563800**（= TTBR0 base），值 `0xfffffff0cc563000`（指向 L2 表 0xcc563000 的表描述符） | 否 |
| 写丢失 / 别名（写了但 RAM 里看不到 / 落错 PA） | 同一 PA 的写入在 RAM 中可见；引擎数据通路写-读回环 1000×（PA 0x4020008）全部一致；重启后该 slot 仍保存着 L2 描述符 | 否 |
| 读错表（walker 读到别的表/别的半页） | 旧掩码 4 KiB → 0x190563000，该处 root[0]=0；正确基址 0x190563800 → root[0]=L2 描述符；TCG `ptw.c` 用 11 位掩码得到 0x190563800 | **是** |

## 2. 直接证据

### 2.1 TTBR0 与页表几何

故障日志（`/data3/xlt-logs/t272-probe2/qemu.err`）：

```
P2FAULT ec=25 pc=fffffff007464eb0 far=4000 fsc=5 el=1 sctlr=3454593d
        ttbr0=1000190563800 ttbr1=18fa19000 tcr=22a51a251a vbar=fffffff007459000
```

- `ttbr0=0x1000190563800`：ASID 0x100 在 bits 63:48（`TTBR_ASID_SHIFT=48`），基址 = 48 位
  `0x190563800` → **页内偏移 0x800**，不是 4 KiB 对齐。
- `tcr=0x22a51a251a`：T0SZ = bits[5:0] = 0x1a = 26 → VA 38 位（`osfmk/arm64/proc_reg.h:946` T0SZ_BOOT=26，
  BCM2837 用 `__ARM64_PMAP_SUBPAGE_L1__`，`pexpert/pexpert/arm64/BCM2837.h`）。
- 38 位 VA / 4 KiB granule / 根在 level 1 → `ARM_4K_TT_L1_INDEX_MASK = 0x0000003fc0000000`
  （`osfmk/arm64/proc_reg.h:1216`），VA[37:30] 只有 8 位 → 根表 256×8 = **2 KiB**，要求 2 KiB 对齐。
- XNU 侧：`struct pmap` 没有 `pm_tt[]`，根表基址是 `pmap_paddr_t ttep`（`osfmk/arm/pmap/pmap.h:337`，
  偏移 +8），由 `p->ttep = ml_static_vtop((vm_offset_t)p->tte);`（`osfmk/arm/pmap/pmap.c:2949`）设置，
  `pmap_switch_user_ttb()` 用 `set_mmu_ttb((pmap->ttep & TTBR_BADDR_MASK) | (hw_asid << TTBR_ASID_SHIFT))`
  （`osfmk/arm/pmap/pmap.c:7555,7577`）。所以 `pmap->ttep` 与 TTBR0 基址同源，**不存在 pm_tt[0] 可对照**。
- QEMU TCG 的 oracle：`target/arm/ptw.c:1747`
  `indexmask = MAKE_64BIT_MASK(0, inputsize - (stride * (4 - level)))`，38/9/ws level 1 → 11 位 →
  `descaddr = TTBR0 & ~0x7ff = 0x190563800`（`ptw.c:1745`）。

### 2.2 物理写入落点（pmap_enter 一侧）

同一份 `qemu.err` 的 `write_phys` 记录（t270 的 XLTPTE3 诊断）：

```
:26794  XLTPTE3 pa=190563800 size=8 val=fffffff0cc563000   ← 根表[0] = L2 表描述符
:177082 XLTPTE3 pa=190563800 size=8 val=0                  ← execve 新 pmap 的根表清零
:186540 P2FAULT ... pc=fffffff007464eb0 far=4000 fsc=5 ... ttbr0=1000190563800
```

- 写入的 PA 就是 TTBR0 给出的根表 PA（0x190563800），值带 bit1:0=11 的 table 描述符，指向 0xcc563000。
- 177082 的 0 是 execve 新建 pmap 时的正常清零（随后由 page-in 重新填），不是覆盖丢失。
- 0x190563000（旧 walker 读的半页）在整份日志里作为根表槽没有被写入过有效描述符。

### 2.3 读写路径一致性

- 引擎 MMU 数据通路：`xlt/tests/translate_root_test.cpp::test_phys_write_read_roundtrip`
  对同一 PA（`data_pa+8`，经 2 KiB 根表映射）做 1000 次 `mmu_write`→`mmu_read` 回环并核对 host RAM
  字节，全部一致（4026 项断言通过）。排除 RAM 访问路径的写丢失/别名。
- 真实启动中写入可见（2.2），且故障侧 TTBR0 指向同一 PA，说明引擎读写的是同一块物理内存。

### 2.4 修复前后

| | 修复前（t270 diag2） | 修复后（t272 probe2 / final） |
| --- | --- | --- |
| 0x4000 store fault | 17k 次，`ERET` 回同一条 `stp` | 1 次（page-in 首触），随后映射成功 |
| walker 读根表 PA | 0x190563000（错半页） | 0x190563800（= TTBR0 base） |
| 启动进度 | stall 在 BSD root 之后 | `BSD root: md0` → `exec pid=1 /sbin/launchd` → panic(errno 8) |

最终干净验证（`/data3/xlt-logs/t272-final`，全新 RAM、startup.nsh、无任何 XLT_* 环境变量、修复后二进制）：

```
BSD root: md0
hakios: exec pid=1 /sbin/launchd
panic(cpu 0 caller 0xfffffff007831858): Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161
** Stackshot Succeeded ** ... == END OF LOG ==
```

同一二进制在修复前从未到达 `exec pid=1`（17k livelock）；修复后无诊断环境也能稳定走完 PID1 execve 路径，
0x4000 的 page-in 首触 fault 只发生一次（probe2 计数 = 1）。

故障指令身份（用被启动内核自身的符号表 `hakios-kernel` 核对）：

- `0xfffffff007464eb0` = `__bcopyout + 0x1c`，反汇编正是 `stp x3,x4,[x1],#16`（16 字节 copyout 循环），
  `far=0x4000` = 用户目标地址 → 与 t270 的 “PID1 execve copyout 溢出到 user VA 0x4000” 一致。
- `0xfffffff00743e894` = `_pmap_enter_options_addr`（= t270 更名后的锚点；仓库内 `qemu/kernel.syms` 与
  实际启动内核不同源，不可用于符号判定）。

## 3. 根因与修复

`xlt/src/p2.cpp` 的 walker 在两处取根表时把 TTBR 掩到 4 KiB 粒度：

```cpp
// 修复前（dump_walk 与 translate 各一处）
uint64_t table = ttbr0 & 0x0000fffffffff000ULL;
```

改为按「根表大小」对齐（等价于 TCG 的 `indexmask`，同时先把 TTBR 收敛到 48 位有效基址、清掉 ASID）：

```cpp
static uint64_t root_table_base(unsigned va_bits, int first)
{
    const unsigned bits = va_bits - 9u * static_cast<unsigned>(4 - first);
    const uint64_t base_mask = 0x0000ffffffffffffULL;
    if (bits >= 48u)
        return base_mask;
    return base_mask & ~((1ULL << bits) - 1ULL);
}
```

- 38 位 VA、根在 level 1：bits = 11 → 2 KiB 对齐（本 bug）；
- 39 位：bits = 12（4 KiB）；40 位：bits = 4；42 位：bits = 6；48 位：bits = 12；level 2/3 根同样成立。
- 两处都替换：`xlt/src/p2.cpp:1019`（dump_walk）与 `xlt/src/p2.cpp:1145`（translate 根）。

回归测试 `xlt/tests/translate_root_test.cpp`（新增）：

- `test_two_kib_root_at_page_offset_0x800`：根表在 0x40000800、decoy 在 0x40000000；修复前失败
  （`2KiB-root: VA 0x4000 was not translated`），修复后通过；
- `test_two_kib_root_ignores_decoy_half`：把 decoy 半页做成「有效但指向错误 L3」，确认不会误用；
- `test_ttbr0_with_asid_high_bits`：TTBR0 = `0xff00000000...` 形式的 ASID 高位 + 2 KiB 根；
- `test_four_kib_aligned_root_regression` + `test_phys_write_read_roundtrip`（1000× 写读回环）。
- `make -C xlt test` → `xlt tests: pass (33 test binary(ies))`；`translate_root_test` 4026 项断言。

## 4. 如何复现

```sh
# 1) 干净 RAM：内存后端必须是新建的全零 sparse 文件，绝不复用上次 XNU 启动写脏的 ram.img
truncate -s 7516192768 /data3/xlt-work/t272-final.img

# 2) 确定性进入 XNULOADER：ESP 副本根目录加 startup.nsh
#    （7G 时 BDS 有时选不中 Boot0001，会落到 EFI Internal Shell；startup.nsh 让两种情况都能起）
mkdir -p /data3/xlt-logs/t272-esp
cp -r /home/lshan/xlt/p2-fixtures/boot/esp/. /data3/xlt-logs/t272-esp/
printf '@echo -off\r\nfs0:\r\n\\EFI\\BOOT\\BOOTAA64.EFI\r\n' > /data3/xlt-logs/t272-esp/startup.nsh

# 3) 7G 启动（脚本见 /data3/xlt-logs/t272-final/command.sh）
bash /data3/xlt-logs/t272-final/run.sh
grep -a "BSD root\|hakios: exec pid=1\|panic(" /data3/xlt-logs/t272-final/serial.log
```

关键参数：`-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`，`-drive file=fat:rw:<esp>,if=none,id=esp0`
+ `-device virtio-blk-device,drive=esp0,bus=virtio-mmio-bus.0`，pflash `efi64.fd`(ro) + `vars-base.fd` 副本，
`-device loader,file=payload.bin,addr=0xF0000000,force-raw=on`，
`-object memory-backend-file,id=ram,size=7516192768,mem-path=<fresh>.img,share=on`，
`-machine memory-backend=ram`，`-display none`，`-no-reboot`。约 3–4 分钟到 `BSD root`。

### 7G 启动 flaky 的真正原因（顺带结论）

- 复用写脏的 `ram.img` → XNULOADER 在 `0x477149d4` 崩：`ldr x1,[x0]`，`x0 = *(0x47724930) = 0`
  （可选协议指针未初始化），EDK2 打 `Synchronous Exception at 0x00000000477149D4`；
  用新建全零 RAM 后同一二进制稳定过 XNULOADER。
- BDS 有时进 `EFI Internal Shell`（Boot0006）而不是 Boot0001：与 RAM 脏/干净无关，startup.nsh 已兜住。
- 因此“多次失败重跑”不是必需；**换干净 RAM + startup.nsh** 后每次都能到内核。

## 5. 诊断代码回退状态

- 本次新增的临时探针（`xlt_p2_diag_entry` / `xlt_p2_diag_ret`、`XLTPOST` / `XLTMAP2` / `XLTRD`）
  **已全部回退**（`xlt/src/p2.cpp`、`p2.h`、`lift.cpp`、`libxlt.h`、`jit.cpp`）。
- 工作树保留的可提交改动只有：`xlt/src/p2.cpp`（`root_table_base` 修复）和
  `xlt/tests/translate_root_test.cpp`（新增回归）。
- t269/t270 的临时诊断也已按 captain 指示**全部回退**（`jit.cpp` 的 3 个 add_symbol、`libxlt.cpp/.h` 的
  `xlt_diag_pmap`/`xlt_diag_ret`/`xlt_pte_diag`、`lift.cpp` 的 kBl/kRet 钩子与 `pte_diag` 开关、`p2.cpp` 的
  `XLTPTE3`/`P2WALK`/`XLT_TTBR_DIAG`/`XLT_ERET_DIAG`/`P2IRQLIFE` 周期日志、`irq_count()` 等），这 6 个文件
  已回到 HEAD（2ea6fa6）原样；`p2.cpp` 只剩 `root_table_base()` 与 `translate` 的一行调用。
- 本任务最终 diff 仅 2 个文件：`xlt/src/p2.cpp`（+20/−1）与新增 `xlt/tests/translate_root_test.cpp`。
- 干净重编译（引擎 + QEMU，`xlt_pte_diag`/`xlt_diag_pmap`/`xlt_diag_ret` 符号已不存在）后
  `make -C xlt test` → **pass (33 test binary(ies))**，含新回归（4026 断言）。
- 仅本任务的补丁：`/data2/xlt-work/t272/p37-root-align.patch`
  （sha256 `7a34c83f6c6e16ccca979460e84997ba961c5f2c967441adf755dcb3f062acb9`，321 行，2 个文件：
  `xlt/src/p2.cpp` + `xlt/tests/translate_root_test.cpp`，不含报告）。
- 附带事实：`pm_tt[0]` 在 xnu-8796 不存在（`ttep` 在 +8）；`_pmap_enter` = 0xfffffff007435580，
  `_pmap_enter_options_addr` = 0xfffffff00743e894（诊断锚点无误），`__bcopyout` = 0xfffffff007464e94。

## 6. 遗留 / 下一步

- 修复后 7G 启动已越过 PID1 execve，停在
  `panic(cpu 0 caller 0xfffffff007831858): Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161`
  （ENOEXEC，`/usr/appleinternal/sbin/launchd.development` 之后回退 `/sbin/launchd` 仍失败）——新问题，与本 bug 无关。
- account for zero: 需检查 payload/userland 里 launchd 的 Mach-O 可执行性 / dyld 路径（下一任务）。
