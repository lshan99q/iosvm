# t335 — 12G smp1 first run after the EL1t fix

结论：12G smp1 **不再停在 launchd errno8**。它越过了 7G 的 errno8 阶段（12G 镜像里 launchd/用户态
文件存在，加载真正开始），随后在 `_adler32_arm_neon+0x370` 撞到新的 ISA 缺口
**`uqshl v30.4s, v30.4s, #6`（0x6f2677de）**，engine fatal 退出（xltm_fatal → exit 70）。
TCG 12G smp1 300 s 参考已进入用户态（launchd/init/lsd），证明该指令在 TCG 下正常。

## 1. 设置

- 干净快照：`491b1f7`（t333 的 `/data3/xlt-work/t333/verify`），xlt
  sha256 `f9db0e65…`；QEMU（pristine 8.2.2 + patches）sha256 `9ffba958…`。
- 12G 稀疏镜像：由 sha 钉住的 pristine `system.apfs`（`3c5c5300…`）在
  0xBC000000 重建，脚本内校验 APFS 区 sha 通过（`image OK`）。
- 配方（t309 12G harness 克隆，`/data3/xlt-work/t335/boot12g-smp1.sh`）：
  `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 12G`，pflash efi64 + 干净 vars，
  ESP `fat:rw`（含 startup.nsh，BOOTAA64.EFI sha `90635665…`），payload `payload.bin`@`0xF0000000`
  （`loader_return_after=1440`），`XLT_HB=10 XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=30
  XLT_HOST_PROF=1`，时限 1800 s；只有本 guest 在跑。
- 日志：`/data3/xlt-logs/t335/xlt-12g-smp1/`（serial/command/meta/shots/qemu.err）。

## 2. xlt 12G smp1 结果

| 项 | 值 |
|---|---|
| 墙钟 | **112 s**（QEMU 在 +112 s 自行退出，engine fatal；无 timeout） |
| serial | **9,280 B**，sha256 `efc8b4ccf53942797f43afdfe93cac75ac48b41019e23cd1273b513a23dca5d5` |
| 帧 | t000 640×480 lit 0.0034；t030 800×600 lit 0.0613；t060 1125×2436 lit 0.0000；**t091 1125×2436 lit 0.0985**（顶部启动条，见 `/data3/xlt-logs/t335/xlt-12g-t091.png`） |
| 心跳 | t=10/20/30/…/80.370（kind 在 p2/jit 间切换），t=109.780 total **1,691,769,527** insns |
| compile | translate_ns 3.159 s，opt_jit_ns **57.816 s**（12G 下 JIT 开销显著） |

marker 顺序（serial 9,280 B）：

```
== XNULOADER v3 ==                      loader takeover +38 s（harness 墙钟）
Darwin Kernel Version 22.5.0 (xnu-8796.121.2-dirty)
pmap_startup() init/release time: 597438 microsec
MAC Framework successfully initialized
BSD root: md0, major 1, minor 0
VM Swap Subsystem is ON
vm_swap_create_file failed @ 63 secs
load_init_program: attempting to load /usr/appleinternal/sbin/launchd.development
hakios: exec pid=1 path=/usr/appleinternal/sbin/launchd.development
load_init_program: attempting to load /sbin/launchd
hakios: exec pid=1 path=/sbin/launchd
<engine stop>
```

- sleep/swap 与 7G 一致（swap ON，`vm_swap_create_file failed @ 63 secs`），无 panic、无 errno8、
  无 Stackshot；到 `/sbin/launchd` exec 后开始读文件/校验时停止。
- **停止点**：`xlt: unsupported P2 instruction 6f2677de at fffffff00759aeec`。
  0x6f2677de = **`uqshl v30.4s, v30.4s, #6`**（capstone 5.0.7 解码）；
  0xfffffff00759aeec 位于 `_adler32_arm_neon`（sym 0xfffffff00759ad7c）+0x370。
  engine 走 `xltm_fatal(...,70)` 路径（`xlt/qemu/patches/0002` → `exit(70)`）；harness 未记录 rc
  （脚本 wait 丢码），按代码路径为 70。
- 快照里同函数 +0x130（`0x759aeac`）在旧 12G 跑测（t309）也是 stop 点（当时是 UADDLP 缺口）；
  本次修复后越过，直到 +0x370 的 UQSHL。说明 12G 的 launchd/adler32 路径会连续压到 SIMD 指令。

## 3. TCG 12G smp1 300 s 参考

- `-M virt,gic-version=3 -accel tcg,tb-size=1536`，同一 12G 镜像/ESP/payload，300 s：
  loader +8 s，serial **257,368 B**，sha256
  `14709a63c47d786ae45bba65ee8264a45a5cda26ff29f5c29403177dbb0dd855`。
- TCG 走完 firmware→Darwin→pmap_startup(90804 us)→MAC→BSD root md0→launchd：
  `load_init_program` 两条、`hakios: exec pid=1 path=/sbin/launchd`（serial 130 行），
  之后进入用户态：`exec pid=2 /redwood/bin/fill_panel`（stage0 报 No such file）、
  `exec pid=1 /redwood/sbin/init`、`lsd[29]`、`netdhcp` 等；300 s 时屏幕 1125×2436 lit **0.0107**
  （spinner，未到主屏；t308 的 TCG 12G smp4 是 +776 s 到主屏）。
- 因此 `0x6f2677de` 在 TCG 中执行通过（后续 adler32 校验/用户态继续），xlt 的缺口是解码/lift
  覆盖面问题，不是 guest 数据相关。

## 4. 对 smp4 修复后 12G 主屏路径的含义

1. 12G 的预期路径不是 errno8，而是：launchd 加载 → `_adler32_arm_neon` 校验（需要
   UQSHL/UADDLP 等 NEON 指令）→ 用户态（fill_panel/init/lsd）→ 主屏。
2. 下一道确定性缺口就是 **`uqshl` 向量立即数**（本例 4S，#6）。修完还要继续沿 TCG 12G 路径
   扫 SIMD/用户态指令，直到 lit≈0.4 的主屏。
3. 7G 与 12G 的差异在文件内容/launchd 是否存在：7G 在 exec 处就 errno8 panic；12G 真正读到
   文件并做校验，所以更晚暴露 ISA 缺口。

## 5. 限制

- xlt serial 无内建时间戳（本次 boot 未加 `-v` 时间前缀），markers 以顺序 + harness 墙钟
  （loader +38 s、t091 帧）为准；TCG markers 同样无逐行时间戳，用帧与顺序对照。
- xlt 退出码未由 harness 记录；按 engine fatal 代码路径推断为 70。
- TCG 参考只跑 300 s（未到主屏），用于证明指令可通过与路径走向，不作为主屏时序基准。

## 6. 工件

- `/data3/xlt-logs/t335/xlt-12g-smp1/{serial.log,qemu.err,markers.log,shots/,meta.txt,command.txt}`
- `/data3/xlt-logs/t335/xlt-12g-t091.png`（xlt 停机前最后一帧，启动条）
- `/data3/xlt-logs/t335/tcg-12g-smp1/{serial.log,markers.log,shots/,meta.txt,command.txt}`
- 12G harness：`/data3/xlt-work/t335/boot12g-smp1.sh`（t309 克隆，QEMU/tree 指向 t333 快照）
