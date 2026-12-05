# IOSVM 多核：测量与现状

概要见 [`README.zh-CN.md`](../../README.zh-CN.md)。每个阶段的详细内容见所链接的 `docs/stage*` 文档。

多核**并未被排除**——它是目前可测得的最大加速空间，正作为必须解决的问题推进。绑核有帮助，但尚未使配置变得可靠。

| 配置（同一宿主负载） | 中位帧率 | 结果 |
|---|---|---|
| 1 vCPU，绑核 | 9.9 | 基线 |
| 2 vCPU，绑定到两个宿主核心 | 15.6–15.9 | 提升 +58–60%；第 25 阶段 30 分钟 0 次 panic，第 27 阶段重现了调度器锁 panic |
| 4 vCPU，绑核 | 14.4 | 无收益：每帧总 CPU 几乎翻倍（MTTCG 开销与锁竞争） |
| 2 vCPU，不绑核 | — | 5 帧内 Ticket spinlock panic |
| 2 vCPU，`thread=single`（T1），30 分钟 | 无 panic | 死锁需要并行 vCPU（假设 H-A） |
| 2 vCPU，MTTCG（`thread=multi`）绑核，25 分钟 | — | 第 44 阶段：`tb-size=4096` 在 14.6 min / 2 帧后 panic，交付值 `tb-size=1536` 在 2035 帧后 panic；两个 vCPU 线程都在跑，宿主饿死/抢占被排除 |
| 2 vCPU，MTTCG，T5 探针内核（owner stages） | — | 第 45 阶段：17:07:21 panic（boot 后 187 s、2 帧）；owner 最近 stage：`_ipc_port_clear_receiver`（50/51/52）→ `_waitq_wakeup64_all_locked` → `_waitq_select_queue_flush+0x134`，持 `_thread_call_groups+0x280` —— H-B 成立 |
| 2 vCPU，MTTCG，探针 v2（锁/循环标记） | — | 第 46 阶段：run A mutex interlock 超时；run B 票锁超时，owner 在 `_sched_timeshare_maintenance_continue+0xf4` 反复拿放 `_pset0+0x100` —— stage27 T6 站点，H-B 在函数层面成立 |
| 2 vCPU，MTTCG，探针 v3（计数 + scan 标记） | — | 第 47 阶段：三种形态——A ticket `_pset0+0x100`、owner 在 `_sched_timeshare_maintenance_continue+0x144` 循环（scan 0/0 out 0/0）；B ticket `_thread_call_groups+0x280`、owner `_thread_go+0x120`（waitq 唤醒）；C 普通 spinlock 值 `0xe0fffff0`（垃圾）；`pset#/m#` ≈ 369–382 对 2 CPU——倾向 H-A 为根/H-B 为表现 |
| 2 vCPU，`split-wx=on` / `-cpu max`（LSE），交付内核 | — | 第 48 阶段：两组都仍 panic——split-wx 5.2 min（`_thread_call_groups+0x280` / `_waitq_pull_thread_locked+0x60`）、-cpu max 5.6 min（`_pset0+0x500` / `_waitq_wakeup64_all_locked+0x34`）——H-A 两个机制被否定 |
| 2 vCPU，MTTCG，探针 v4（dualq + 循环体 + hw_lock） | — | 第 48 阶段：A pset0/owner `_thread_go+0x120`（2 帧）；B pset0/owner `_sched_timeshare_maintenance_continue+0x184`（441 帧）；C 无主堆票锁（340 帧）；**i2#/o2#/pst# = 0** → dualq 循环从未运行；无 tick 停滞；无主锁 + t48 C 的 `0xe0fffff0` → 原子/内存损坏 |

第 27 阶段（2026-11-18）记录了 5 次双 vCPU 绑核运行：2 次运行 30 分钟无 panic，3 次在 5–10 分钟内崩溃，全部发生在调度器 processor-set 锁（`_pset0`）上。将票据锁超时放宽 4 倍无效，这说明更可能是持锁者停止释放锁，而非宿主短暂抢占。第一项测试（T1）使用 `thread=single`，运行 30 分钟无 panic，支持假设 H-A：故障需要 vCPU 并行运行。测试矩阵的其余部分（`tb-size`、CPU 型号、panic 时转储所有 CPU、宿主机隔离）见[第 27 阶段文档](../stage27-multicore.md)。在这些测试通过之前，交付配置仍为单 vCPU。

第 44 阶段（2026-11-23）跑了最便宜的未做项 T2（`tb-size=4096`）与同日交付值对照：**两者都 panic**，同一个 ticket 锁；T2 在桌面出现前（2 帧）崩溃，对照组在 2035 帧后崩溃。两个 vCPU 线程在窄核绑定下仍有 60–87% CPU 在执行，因此宿主饿死（H1）与抢占（H-C）被否决；锁的 owner 落在 guest 的 `_waitq_pull_thread_locked` / `_idle_thread` 路径，H-A 仍最强、H-B 权重上升。多核不可交付，单 vCPU 继续基线；T5（可启动的探针内核 + 真正的隔离决定）是唯一剩余路径——见 [`docs/stage44-multicore.md`](../stage44-multicore.md)。

第 45 阶段（2026-11-23）做出 T5 探针内核（构建管线改用 cctools 链接器：`LC_MAIN`→`LC_UNIXTHREAD` 是链接器选择，`hakios-xnu-kernel/tools/kernel-rebuild.sh` 一条命令完成构建与检查），单 vCPU 自检通过（2089 帧、0 panic、画面与交付内核一致），一次 SMP=2 抓到 owner：`_ipc_port_clear_receiver → _waitq_wakeup64_all_locked → do_waitq_select_n_locked → _waitq_select_queue_flush+0x134`（`thread_go` 调用点）持 pset 锁不返回。**H-B 因定位到 owner 路径而成立，H-A 仍是使能条件。** 多核仍不可交付；T5 下一步是 `thread_go` / `do_waitq_select_n_locked` 内部循环与 pset↔waitq 锁序——见 [`docs/stage45-t5-probe.md`](../stage45-t5-probe.md)。

第 46 阶段（2026-11-23）把探针加深到 v2：给 `thread_go`、`do_waitq_select_n_locked`、`waitq_select_queue_flush` 以及 pset/waitq/thread_call 票锁的拿/放都加了标记。单 vCPU 自检保持干净（1888 帧、0 panic、画面一致）。SMP=2 两发：run A 是 **mutex interlock 超时**（另一锁类），run B 是票锁超时，owner 最近 8 条 stage **全部在 pset 票锁的拿/放循环**——`_sched_timeshare_maintenance_continue+0xf4`（`_pset0+0x100`；last taker `_thread_quantum_expire+0x26c`），`pset#1,800,157`、stage ring 26.7M。**H-B 在函数/锁层面成立；owner 是在分时维护路径里循环/持锁，而不是拿着第二把锁等第一把，因此“简单锁序反转”不是最佳描述。** 下一步 v3：在维护循环头/尾记录条件变量与迭代计数、加 `thread_quantum_expire` 入口标记、给 mutex 超时加轻量现场；或只把 SMP>1 作为实验特性 + 启动守卫交付——见 [`docs/stage46-waitq-deep-probe.md`](../stage46-waitq-deep-probe.md)。

第 47 阶段（2026-11-23）加了计数与 scan 标记（v3：maintenance `m#`、quantum-expire `qe#`、scan inner/outer/cpu/restart、384B panic 摘要、mutex owner 现场）。单 vCPU 自检保持干净（1478 帧、0 panic）。SMP=2 三发三种形态：run A ticket 超时在 `_pset0+0x100`，owner 在 `_sched_timeshare_maintenance_continue+0x144` 的 pset 循环，scan 计数全 0；run B ticket 超时在 `_thread_call_groups+0x280`，owner 在 `_thread_go+0x120`（waitq 唤醒）；run C 普通 spinlock，值 **`0xe0fffff0`**。`scan/out/cpu/rst` 全 0 排除 scan 内/外层循环；`pset#/m#` ≈ **369–382** 对 2 个 CPU，说明 pset 票锁在同一处反复拿/放。**本轮倾向 H-A（TCG 并行破坏原子/内存序）为根、H-B 为表现**——是方向，不是证明。下一步 v4（给 `hw_lock`/mutex 加 owner 现场、维护循环体加条件变量、用 `split-wx=on`/`-cpu max` 交叉验证），或把 SMP>1 只作为实验特性——见 [`docs/stage47-v3-three-forms.md`](../stage47-v3-three-forms.md)。

第 48 阶段（2026-11-23）做了 H-A 交叉验证与探针 v4。`split-wx=on` 与 `-cpu max`（ARMv8.1 LSE）**都仍 panic**（5.2 / 5.6 min，落在 t38 的地址上），因此 H-A 的两个具体机制被否定，“MTTCG 并行是使能条件”仍成立。v4 标记真正的 **dualq** 扫描（`sched_dualq_thread_update_scan`，150–157）、维护循环体（`dt`/`lt`）与 hw_lock/`wwe` 现场；SMP=2 三发的 dualq 计数 **`i2#/o2#/pst# = 0`**——dualq 循环从未运行，t51 的推断未获证实；pset 票锁实际在 `_thread_go`（waitq 唤醒）与 `_sched_timeshare_maintenance_continue` 里拿；无 tick 停滞。run C 的**无主堆票锁**（`owner 0`、无 stages）与 t48 C 的 `0xe0fffff0` 同族，说明原子/内存损坏是独立的一条线（H-A 形态）。下一步 v5：给堆锁获取路径补 owner、超时打印锁字原值、给 `_thread_go` 加 pset 迭代计数——或让 SMP>1 只作为实验特性 + 启动守卫——见 [`docs/stage48-h-a-crosscheck-v4.md`](../stage48-h-a-crosscheck-v4.md)。
