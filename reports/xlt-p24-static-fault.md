# P2.4 t195 — kernel static-region fault：结论与证据

## 结论（先行）

`Unexpected fault in kernel static region` **不是** stage-1 权限/属性建模缺失，也不是
guest 页表/指针被仿真器写坏。它是 **P2 解释器 PSTATE.V 计算错误** 引发的努力方向问题：

- guest 页表里 `__DATA_CONST` 的 4 KiB 叶描述符确实是只读（AF=1、AP[2]=1），
  `machine_lockdown` 早于 `bsd_init` 已经把它锁成 RO；FAR 命中 RO 页是**正确**的故障；
- 内核 `sysctl_register_oid_locked()` 在排序插入 `_sysctl__vfs_generic_wranchor`
  （oid_number = INT_MIN = OID_MUTABLE_ANCHOR）时，用 `cmp wINT_MIN, wPositive; b.lt`
  判断顺序。P2 把 **32 位减法溢出标志 V 算成了 0**（把符号扩展值当成大正数做 int128 比较，
  以及 ADD 溢出公式写成了 SUB 的公式），于是 `b.lt` 不成立、anchor 被排到链表末尾；
- 后续 hfs 注册走到 “anchor 不是首节点” 的非 parent_rw 分支，按 OID_AUTO 追加到
  `wranchor->oid_link.next`（= FAR `0xfffffff0071cc638`），向已锁 RO 的 __DATA_CONST
  写 8 字节 → 同步数据中止 → 内核 panic。

修复：`xlt/src/p2.cpp` 的 `add_flags()` 用正确的有符号扩展与 ADD/SUB 溢出公式。JIT 路径
（LLVM flags）本来就是对的；只有 P2 受影响，所以 `-M xlt`（libxlt P2）最先爆炸。
修复后最小复现与 17 行 flags fixture 在 TCG / JIT / P2 三引擎一致；7G 长跑见 §7G。

## 现场（7G，t192 序列号 52,291 B）

```
panic(cpu 0 caller 0xfffffff007af7224): Unexpected fault in kernel static region
 at pc 0xfffffff0078582fc, lr 0xfffffff0078580f0
 x8 : 0xfffffff007b367b0  x9 : 0  x10: 0xfffffff0071cc638  x11: 0
 x0 : 0xfffffff007b367a0  x1 : 0xfffffff007b367a0
 pc : 0xfffffff0078582fc  esr: 0x9600004f  far: 0xfffffff0071cc638
```

- `pc` = `_sysctl_register_oid_locked+0x18c`，`lr` = `_sysctl_register_oid+0x54`，
  调用链 `_hfs_sysctl_register+0x20 ← _hfs_init+0x98 ← _vfsinit+0x4b0 ← _bsd_init+0x4c0`；
- ESR = 0x9600004f：EC=0x25（same-EL data abort）、WnR=1、DFSC=0x0F（level-3 permission fault）；
- FAR = x10 = `_sysctl__vfs_generic_wranchor + 8`，指向其 `oid_link.next`；
- x0/x1 = `_sysctl__vfs_generic_always_do_fullfsync`（新节点，位于可写 __DATA），
  x8 = 新节点 `oid_number` 所在地址。

符号/段：`__DATA_CONST` vm `0xfffffff0071a0000`，size 0xec000，initprot=1；
`__const` 覆盖 `0xfffffff0071a1000..0xfffffff007255f48`；
`_sysctl__vfs_generic_children` = `0xfffffff0071cc5d8`（链表头，也在 __DATA_CONST），
`_sysctl__vfs_generic_wranchor` = `0xfffffff0071cc630`，
`_sysctl__vfs_generic_children_mutable` = `0xfffffff007f1a288`（可写 __DATA）。

## 页表证据：RO 映射是 guest 自己建的

7G 运行中在故障点 dump 了 V A 的页表链（临时诊断，已移除）：

```
WALK va=fffffff0071cc638 ttbr=000000018fa19000 va_bits=38 first=1
WALK lvl=1 idx=192 desc=200000018fa1a003
WALK lvl=2 idx=56  desc=000000018fa21003
WALK lvl=3 idx=460 desc=00600000f71cc683 af=1 ap_ro=1 ap_user=0 attr=0 sh=2 xn=1 pxn=1
```

- 4 KiB granule、38-bit VA（TCR 0x22a51a251a：T0SZ=T1SZ=26，TG1=0）；
- 叶描述符：有效、AF=1（不是 access-flag 缺失）、AP[2]=1（RO）、AP[1]=0、
  attr=0、SH=2。工程内 MAIR_EL1 由 `0x00ff044f_bb000000 | 0x4400 | ...` 构造，
  attr0=0xFF = Normal write-back（从内核 `msr mair_el1` 现场反推），所以不是 Device 误标；
- 结论：该页在故障时确实只读，P2 投递 permission fault（0x0F）在架构上是正确的。
  同样的“同指针、同权限”下 TCG 不 panic，说明问题在更早的寄存器/状态分歧。

## 内核语义与分歧点

`_sysctl_register_oid_locked`（VA `0xfffffff007858150`）反汇编关键路径：

```
0x85817c  ldr  x10, [x0]          ; parent = new->oid_parent
0x858180  ldr  x11, [x10]         ; first = SLIST_FIRST(parent)
0x858190  cmp  w8, w9             ; w8=first->oid_number, w9=INT_MIN
0x858194  b.ne 0x8581b8           ; 不是 anchor → parent_rw = NULL
0x858198  ldr  x9, [x11, #0x18]   ; 是 anchor → parent_rw = oid_arg1
...
0x858224  mov  w12, #100          ; OID_AUTO 路径
...
0x8582ec  str  w12, [x0, #0x10]   ; 新节点 oid_number = 100
0x8582f0  str  w12, [x8]
0x8582f4  ldr  x11, [x10]
0x8582f8  str  x11, [x1, #8]
0x8582fc  str  x1,  [x10]         ; ← 故障：prevp 指向 wranchor.next
```

XNU 源（kern_newsysctl.c）：`p = SLIST_FIRST(parent); if (p && p->oid_number ==
OID_MUTABLE_ANCHOR) parent_rw = p->oid_arg1;`，排序插入按 `oid_number` 升序；
anchor 的 number 是 INT_MIN（0x80000000），必须排在首位，之后的 insert 才走可写的
`parent_rw`。现场 x10 = `wranchor+8` 证明 anchor 被排到了链表**末尾**，于是按 OID_AUTO
追加到了 const 链表尾部，撞上 RO 页。

## 根因：P2 的 PSTATE.V

`xlt/src/p2.cpp::add_flags()` 旧实现：

```cpp
int128_t sa = static_cast<int128_t>(sext(a, bits));   // sext 返回 uint64_t
int128_t sb = static_cast<int128_t>(sext(b, bits)) + ...;
const bool v = (sa >= 0) != (sb >= 0) && (sres >= 0) != (sa >= 0);
```

两个错误：

1. `sext()` 返回 `uint64_t`（0xFFFFFFFF80000000 形式），直接转 `int128_t` 会被当成
   大正数，符号位丢失 → 所有减法溢出 V 恒为 0（kernel 的 LT 就挂在这里）；
2. ADD 溢出公式误用了 SUB 的形式：ADD 应在“两操作数同号、结果异号”时置 V，
   旧代码要求“两操作数异号”，所以 `ADDS` 的 V 也基本恒 0。

修复（见 `xlt/src/p2.cpp`）：

```cpp
const int128_t sa = static_cast<int64_t>(sext(a, bits));
const int128_t sb = static_cast<int64_t>(sext(b, bits)) + static_cast<int128_t>(carry);
const int128_t sres = static_cast<int64_t>(sext(*result, bits));
const bool v = sub ? ((sa >= 0) != (sb >= 0) && (sres >= 0) != (sa >= 0))
                   : ((sa >= 0) == (sb >= 0) && (sres >= 0) != (sa >= 0));
```

JIT（`xlt/src/lift.cpp::addSubFlags`）用 LLVM 的有符号运算判溢出，不受影响；
这也解释了为什么 `xlt run`（JIT）一直正确、`-M xlt`（P2）先炸。

## 最小复现与回归

1) 最小 ELF（`/tmp/flagtest/t5.S`）：

```
mov w12, #0x80000000
mov w13, #0x64
cmp w12, w13
b.lt taken
```

修复前：TCG=`lt-taken`，JIT=`lt-taken`，P2=`lt-not-taken`；
修复后三引擎均为 `lt-taken`。

2) 正式 fixture `xlt/tests/fixtures/p2/flags/`（17 行，PL011 输出，TCG 生成 expected.txt）：

- 32-bit：INT_MIN 对 100 的 lt/ge/gt/le、INT_MIN 对 -1、INT_MIN 对自身、
  0x7fffffff 对 -1（无溢出）；
- 64-bit：INT64_MIN 对 1/0（64 位 LT，溢出 V）；
- 溢出：`ADDS` 的 V（32 位和 64 位 max+1）、`SUBS` 的 V（32/64 位 min-1）；
- 分支形态：真正的 `cmp; b.lt` 两个方向。

结果（修复后）：TCG / JIT / P2 17 行完全一致；
expected.txt sha256 `f6b2845124e09f1f79b50451746d6e996b17aedf7264cd184bfd5f1db19b8a01`；
flags.elf sha256 `78cc2746d9a6b20119d3e167bc597b558aff7e965d7ad71cef0d76d249086fd7`（79,152 B）。
`xlt/tests/flags_engine_test` 固定 JIT/P2 输出；`make -C xlt test` 23/23。

## TCG 同输入对照（决定性）

用同一 payload/pflash/varstore 在 TCG 上跑同一 7G 启动（`/data3/xlt-logs/t195/serial-tcg.log`）：
内核版本、驱动列表、MAC Framework 完全一致，**顺利通过 vfsinit 的 sysctl 注册**，
一直走到 `load_init_program: exec /sbin/launchd` 才因 errno 8（缺少根文件系统）panic。
即：同一 guest 代码在 TCG 上不会触发 static-region 写，证明该 panic 是 P2 的 V 标志分歧，
不是 guest/kernel 或页表权限设计问题。

## 验证（修复后，最终二进制）

- `make -C xlt test`：23/23 PASS（decode 1,450 检查；新增 flags_engine_test）；
- P1 runner：PASS；P2 runner：PASS（259/19/419/316/26 B 与 TCG 逐字节一致）；
- mmu16k：TCG 与 `-M xlt` 均 470 B，sha256 `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`；
- AAVMF distro 60 s：78 B，sha256 `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954`（rc 124）；
- xlt binary sha256 `98537d056988379a44f99667b8d9b0397a66647f98bd5a8d1b14db3d2f165ac8`（11,700,224 B）；
  QEMU sha256 `d6cb3f8a4e947bc63cca09a425003edca4fb3a83b6b41b201b697e5d9978fba6`。

## 7G 长跑（2700 s，最终二进制）

修好后用最终代码的二进制（xlt `2cfcc5c1…`、QEMU `eb9757fe…`；与最终 shas `98537d05…`/`d6cb3f8a…`
只差一行已删除的过时注释，代码相同）跑完整 7G：

- run6（04:16，最终二进制）：EDK2 阶段随机 flaky（`Synchronous Exception at 0x0000000000000FBE`，
  ESR 0x8600000F instruction abort permission L3，wild PC 类，历史多次出现），未进内核；重跑即正常，
  不是本次修复的回归。
- run7（04:28 启动，varstore 为 t145 干净拷贝 `b5d61568…`）：UEFI → XNULOADER → `jumping to f745d4a8`
  （约 04:47）→ Darwin 22.5.0 → `VM bootstrap done: 90 maps, 163 entries and 501 holes left`
  → iBoot Stage 2 → ktriage/mcache → `mbinit: done [96 MB total pool size, (64/32) split]`，
  **完整通过 vfsinit 的 sysctl 注册（原 panic 位置）**，04:57:5x 停在新指令类：
  `xlt: unsupported P2 instruction 6ea06880 at fffffff0079a633c`（kernel +0x9A233C）
  = `uadalp v0.2d, v4.4s`（pairwise add-and-accumulate long；SADALP/UADALP 尚未实现）。
  这是 ladder 的下一类，不是 panic。
- 结果：serial 31,425 B sha256 `50b960edb35340fbdeda65dc7e19159040737a65dba82f6ee683d7b66359d656`；
  26,628 B 前缀与基线 `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`
  逐字节一致；stderr 61 B sha256 `ccf5add9b5d5f065840227aa3df527e7a04e55c787d36ee7dd8a804fb99b87ec`。

## 随机标志回归（补充验证）

- 200 组伪随机 32/64 位 `ADDS/SUBS` 的 VS/CS/HI/GE 标志（含 INT_MIN/INT_MAX 边界）：
  TCG = JIT = P2（`/tmp/flagfuzz/fuzz.elf`，输出 sha256 `8724dccbe9c6453a…`）；
- 120 组带进位/借位的 `ADCS/SBCS` 链（V/C/Z/HI）：TCG = JIT = P2（`/tmp/flagfuzz/fuzz2.elf`，
  sha256 `d5c4347416d49dde…`）。

## 已知边界

- 这次只修 P2 的 V；JIT 无异常模型、P2 的异常注入/ESR 编码不在本任务范围；
- 若后续 7G 还有更晚的分歧，按 ladder 继续，不要把这页 RO 当 bug 去放开权限；
- flags fixture 覆盖 32/64 位基本溢出；condition 语义（HI/LS 等）由既有 aliases/hints fixture 覆盖。
