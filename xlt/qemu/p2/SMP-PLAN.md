# SMP plan: four guest vCPUs on one host thread

Status: P2.5 design contract. Analysis only — no engine or machine code is changed by this
document. It defines what "HakiOS running with `cpus=4` under `-M xlt`" means, which pieces of the
engine must become per-vCPU, and how the cooperative scheduler, exclusive monitor, GICv3 CPU
interface, timers and PSCI fit together. It builds on
[`MACHINE-SPEC.md`](MACHINE-SPEC.md) §"TODO(vCPU count)",
[`ARM-DETAILS.md`](ARM-DETAILS.md), [`PLAN.md`](PLAN.md) and
[`BOOT-BASELINE.md`](BOOT-BASELINE.md); the acceptance gate itself is
[`ACCEPTANCE.md`](ACCEPTANCE.md).

## 0. Scope and why one host thread

P2.3/P2.4 are single-vCPU: `max_cpus = 1` (`hw/arm/xltm.c:608`), one `xlt_cpu_regs` and one engine
in the machine state (`:86-88`), one detached `xlt-guest` thread
(`accel/xlt/xlt-accel-ops.c:24-46`), and one CPU's GIC/ICC/timer inside `xlt/src/p2.cpp:119-241`.
The baseline this must reproduce booted with `-smp 4` and guest `cpus=4`
(`xlt/qemu/p2/BOOT-BASELINE.md:63`, markers `:117-118`), and HakiOS expects four processor entries;
with one it runs its clock about 8× slow ([`MACHINE-SPEC.md`](MACHINE-SPEC.md) §"TODO(vCPU count)",
lines 51-75).

This plan picks the **cooperative time-sliced model**: four guest vCPUs executed by the one
`xlt-guest` host thread, switching at instruction-slice boundaries. The guest sees four CPUs at
different points of execution; the host has exactly one execution stream.

Why not four real engine threads in P2.5:

* The engine is not thread-safe today: sysregs, TLB, GIC and timers live in one `P2Engine::Impl`
  (`xlt/src/p2.cpp:80-260`), the host hooks are process-wide (`xlt/src/libxlt.cpp:59-146`), and the
  block cache is a function-local `static` (`xlt/src/libxlt.cpp:221`).
* Parallel engines need a real exclusive monitor, TLB shootdown and memory-ordering model — a
  redesign, not a flag. This port's multi-core glwire runs panic on a ticket spinlock at
  `_pset0+0x100` (`docs/stage25-multicore.md:8-11`, `:100-102`, `:115`); that evidence is from the
  glwire experiments, not the four-vCPU boot baseline, so the honest argument against parallel
  engines is complexity and untested races, not "TCG cannot do SMP".
* Cooperation keeps guest-visible ordering sequential and engine data race-free; P3 owes the
  parallel audit, and §5/§11 keep that option visible.

## 1. What exists today (inventory)

| Piece | Where | Single-CPU assumption |
| --- | --- | --- |
| vCPU registers | `xlt_cpu_regs` (`xlt/src/libxlt_c.h:20-27`), one instance in the machine (`hw/arm/xltm.c:90`) | one `CpuRegs*` passed to `xlt_engine_run` |
| P2 sysregs/PSTATE/SP/ESR/FAR/ELR | `P2Engine::Impl` (`xlt/src/p2.cpp:84-100`) | one `Impl` per `LibXlt::run` (`xlt/src/libxlt.cpp:228`) |
| TLB | `TlbEntry tlb[512]` + generation (`xlt/src/p2.cpp:105-117`) | one TLB, flushed by `invalidate_tlb()` (`:733`) |
| GIC distributor + redistributor | `kGicIntids = 256`, one `gicr_*` set (`xlt/src/p2.cpp:119-241`) | one redistributor frame, PPI/SGI state is global to the engine |
| ICC state | `icc_sre/pmr/bpr1/ctlr/igrpen1/rpr` (`xlt/src/p2.cpp:140-147`) | one CPU interface |
| Timers | `cntp_ctl/cval`, `cntv_ctl/cval`, `cntkctl` (`xlt/src/p2.cpp:230-241`) | one pair of timers |
| IRQ entry/poll | `take_irq()` (`xlt/src/p2.cpp:902-917`), per-instruction poll (`:1401-1405`) | one PSTATE.I, one vector target |
| Exclusives | — | **absent**: decoder has no LDXR/STXR/LSE (`xlt/src/xlt_insn.h:276-289`), WFE/WFI are NOPs (`xlt/src/p2.cpp:1567-1574`) |
| Barriers/TLBI/DC/IC | `kDmb/kDsb/kIsb` NOPs (`xlt/src/p2.cpp:1571-1573`); TLBI/DC/IC only flush the local TLB (`:2095-2098`) | no cross-vCPU effect |
| Machine IRQs | PL011 → `xlt_engine_set_irq(engine, 33, level)` (`hw/arm/xltm.c:294-302`), virtio → `48+n` (`:304-312`) | INTID only, no target vCPU |
| PSCI | `xltm_hvc` answers VERSION/FEATURES/CPU_ON/CPU_OFF/AFFINITY_INFO/SYSTEM_* (`hw/arm/xltm.c:223-271`) | CPU_ON always fails, AFFINITY only MPIDR 0 |
| FDT | one `/cpus/cpu@0` (`hw/arm/xltm.c:413-419`), `/psci` cells (`:401-407`), redist 0x20000 (`:436-438`) | one CPU in DT |
| Boot | one `xlt-guest` thread runs `xlt_engine_run` once and `exit()`s (`hw/arm/xltm.c:282-291`) | one exit point |

## 2. State split and ABI

### 2.1 Per-vCPU state

Everything a PE owns: `CpuRegs` (`x[0..30]`, active-bank `sp`, `pc`, `nzcv`, `halted`,
`exit_code`); the P2 sysregs/PSTATE/fault fields/TLB now in `P2Engine::Impl`
(`xlt/src/p2.cpp:80-117`), with a per-vCPU `P2Engine` as carrier; GIC CPU interface (`icc_sre`,
`icc_pmr`, `icc_bpr1`, `icc_ctlr`, `icc_igrpen1`, `icc_rpr`, active priorities, `gicr_ctlr`,
`gicr_waker`, and the SGI/PPI frame at redistributor `+0x10000`); timers (`cntp_ctl/cval`,
`cntv_ctl/cval`, `cntkctl`, ack flag); the exclusive monitor (§4), WFI/WFE block state and event
flag; scheduler fields (`state`, `slice_left`, `mpidr`, `entry`, `context`).

### 2.2 Shared state

* Guest RAM (`host->ram`, `ram_base`, `ram_size`; `hw/arm/xltm.c:565-577` fills the ops struct).
* Translated code: `pc → BlockFn` plus region metadata. Translation is CPU-independent — the
  generated code takes `CpuRegs*` and uses constants derived from the RAM window, not from a CPU
  identity (`xlt/src/xlt.h:55`, `xlt/src/jit.h:33`). The dispatch table can stay shared.
* GIC distributor: `GICD_CTLR/TYPER/IIDR/IGROUPR/ISENABLER/ISPENDR/ICFGR/IPRIORITYR/IROUTER`
  and the SPI portion of pending state.
* Virtual counter (`CNTVCT`), the fw_cfg/pflash/PL011/virtio device models, MMIO dispatch
  (`xlt/src/p2.cpp:326-560`), and the host ops.
* The code-write generation and page bitmap used to invalidate translated blocks (§5).

### 2.3 ABI changes

The smallest change that keeps generated code and the C ABI intact:

1. `CpuRegs` (the `xlt_cpu_regs` layout, `xlt/src/libxlt_c.h:20-27`) stays the first member of a
   new `xlt_vcpu` so `BlockFn(CpuRegs*)` is unchanged.
2. `xlt_engine_add_vcpu(engine, mpidr)` returns an opaque `xlt_vcpu*`; per-vCPU `P2Engine` and
   monitor live behind it.
3. `xlt_engine_run_vcpu(engine, vcpu, budget)` replaces `xlt_engine_run(engine, regs, …)` for the
   SMP path; it returns a **reason** (SLICE_DONE, HALTED, WFI, WFE, PSCI_OFF, FAULT, ERROR) instead
   of the current `-1` used for budget overrun (`xlt/src/libxlt.cpp:281-286`).
4. Before running a slice the scheduler calls `xlt_engine_set_current(engine, vcpu)`; the
   process-wide hooks (`xlt/src/libxlt.cpp:76-146`, `xlt/src/libxlt.h:23-45`) resolve through
   `engine->current`. Since there is one host thread, a plain pointer is enough — no TLS needed.
5. The block cache moves from the function-local `static` in `LibXlt::run`
   (`xlt/src/libxlt.cpp:221`) into `LibXlt::Impl` so it survives between slices and is shared by
   all vCPUs. Keys stay PCs; nothing CPU-specific may be cached per block.
6. The IRQ entry point grows a target: `xlt_engine_set_irq(engine, intid, level)` routes SPIs into
   the distributor and PPIs/SGIs to a vCPU; the current signature (`xlt/src/libxlt_c.h:55`) stays
   source-compatible because the distributor decides the target from `GICD_IROUTER`/vCPU index.

## 3. Scheduling

* **Run queue**: round-robin, 100,000-instruction slice (≈2–5 ms interpreted); a slice may end early
  on HALT/WFI/WFE/PSCI/trap. Budget expiry is a normal return reason, not an error.
* **IRQ delivery**: at slice start and after each device exit the vCPU polls `gic_irq_pending()`;
  delivery uses `take_irq()` (`xlt/src/p2.cpp:902-917`), which already routes EL0→`VBAR+0x480`,
  EL1→`+0x280` (SPx) or `+0x200` (SP0). A pending IRQ on `BLOCKED_WFI` makes the vCPU READY.
* **WFI/WFE**: WFI blocks until a deliverable IRQ (PSTATE.I clear, priority above PMR, group
  enabled) or reset/CPU_ON; WFE blocks only while the per-vCPU event flag is clear, and `SEV` sets
  all flags and wakes `BLOCKED_WFE`. This mirrors QEMU: `HELPER(wfi)` halts
  (`target/arm/tcg/op_helper.c:317-355`), `HELPER(wfe)` yields (`:357-374`). With every vCPU blocked
  the host sleeps until the next CVAL deadline or device event.
* **CPU_ON/OFF**: CPU_ON resets the target (see §8), marks ON_PENDING→READY and returns SUCCESS;
  CPU_OFF makes the caller OFF and never returns (slice reason PSCI_OFF). Last online CPU off means
  powered down (`SYSTEM_OFF` already exits, `hw/arm/xltm.c:267-271`).
* **Watchdog**: if no vCPU retires an instruction for 5 s of guest time, or all online vCPUs are
  blocked with no timer or IRQ pending, dump vCPU states (PC, EL, DAIF, last block) and fail with a
  diagnostic instead of hanging the harness (§11 R1/R2).

## 4. Exclusive monitor and atomics

The decoder has **no** exclusive, LSE or `CAS/CASP` (`xlt/src/xlt_insn.h:276-289`). The payload
audit ([`../../../reports/xlt-payload-isa-audit.md`](../../../reports/xlt-payload-isa-audit.md))
settles what to add: over 2,575,131 instructions there are **0 LSE/CASP/PAC/SVE, 2 BTI hints,
2,232 exclusives and 438 `LDAR/STLR`** — so SMP-0 needs the exclusives and acquire/release
families only. The model still advertises LSE (`ID_AA64ISAR0.ATOMIC = 0b0010`,
`target/arm/tcg/cpu64.c:245-246`, `isar_feature_aa64_atomics()`), so an unexpected image could
reach it; trap it (below) rather than skip it silently.

**Monitor model**: one per vCPU, `{valid, granule, size, value}` with `granule = PA >> 6` (64 B — the
model's cache line, `CTR_EL0.DminLine = 4`, `target/arm/tcg/cpu64.c:365`; the architectural block
size is implementation-defined).

* `LDXR`/`LDAXR`: translate, read, record `(granule, size, value)`, set `valid`.
* `STXR`/`STLXR`: fail (`Rt = 1`) and clear if `!valid` or granule/size mismatch; otherwise write,
  clear and return `Rt = 0`.
* Any guest store from any vCPU clears the monitors whose granule it touches (including the local
  one; the architecture allows that). `CLREX` clears explicitly.
* PA granules make aliasing safe; TCG records the clean VA (`target/arm/tcg/translate-a64.c:2484-2490`)
  and admits its model is not architecturally precise (`:2408-2421`). Ours may be stricter: a
  spurious `STXR` failure is always legal and guest lock loops retry.

**LSE atomics — deferred (audit).** None in the payload, so SMP-0 decodes an LSE encoding to an
illegal-instruction trap that names it (the P2.2 EC 0x00 path, [`ARM-DETAILS.md`](ARM-DETAILS.md)
§2), so an unexpected image fails loudly instead of corrupting a lock. If P3 needs them: one
instruction is one execution step, so an RMW is guest-atomic — add B/H/W/X `LDADD/LDCLR/LDSET/
LDEOR/LDSMAX/LDSMIN/LDUMAX/LDUMIN/STADD/SWP/CAS/CASP` with `a`/`l` forms, `t=[addr]; [addr]=f(t,Rs)`,
`Rt` = old value (`STADD` discards; `CAS`/`CASP` write the pair only on equality); reference
`translate-a64.c:3286-3294`, `:2778-2830`, `:3261-3264`. PAC/BTI arrive only with an arm64e image
(the cache is `arm64`) → decode as NOPs; SVE is out of scope (0 occurrences, no SVE in the model).

Atomic and exclusive instructions are then sequentially consistent with every other vCPU
instruction without host fences.

## 5. Memory ordering, TLBI and code invalidation

* `DMB`/`DSB`/`ISB` stay NOPs for CPU–CPU ordering: stores are immediately visible and no two vCPUs
  execute concurrently (P3 must re-audit). They are **not** removed for device ordering: MMIO goes
  through synchronous `address_space_rw` under the BQL (`hw/arm/xltm.c:102-127`), so a `DSB` before
  a device access still has its effect; if a model ever posts writes, `DSB` must become a real
  completion barrier.
* **TLBI** must broadcast: bump a global TLB generation and flush every vCPU's software TLB (page
  tables and ASIDs are shared). Today `kTlbi` only calls the local `invalidate_tlb()`
  (`xlt/src/p2.cpp:2095-2098`), which is a correctness bug with four vCPUs.
* **IC/DC** must invalidate code, not just TLBs. The interpreter re-fetches each instruction (SMC
  works with MMU on), but the flat JIT path caches blocks by PC (`xlt/src/libxlt.cpp:221-260`): keep
  a bitmap of pages with translated blocks, drop them on any guest store to such a page or on
  `IC IVAU`, and bump the code generation; a slice-boundary generation check covers code written by
  another vCPU.
* **DC ZVA** currently aliases TLBI although it zeroes a cache-line block: make it a real zero-fill
  store (which also clears monitors and drops code pages).

## 6. GICv3 with four vCPUs

Four redistributor frames `0x080A0000 + 0x20000*i` (`i = 0..3`, total `0x80000`,
`0x080A0000–0x080A7FFF`), inside virt's `0xF60000` window; the DT `/intc` `reg` grows to `0x80000`
(`hw/arm/xltm.c:436-438`, [`MACHINE-SPEC.md`](MACHINE-SPEC.md):37).

Per vCPU: the SGI/PPI frame at `GICR_SGI_OFFSET = 0x10000` (`hw/intc/gicv3_internal.h:79`) with
`GICR_IGROUPR0`, `ISENABLER0`, `ISPENDR0`, `ISACTIVER0`, `IPRIORITYR`, `ICFGR0`; `GICR_TYPER` reports
`Processor_Number = i` and `Affinity_Value = MPIDR[63:32] << 32` (`LAST` only on the last frame);
`GICR_WAKER` keeps the P2.3 behaviour (`xlt/src/p2.cpp:471-475`); `GICR_CTLR.EnableLPIs = 0`.

Shared: `GICD_TYPER = 0x03780007` (256 INTIDs, single security state, no LPI; CPUNumber 0 under
ARE), `GICD_IROUTER[32..255]` (affinity or `IRM`, where `IRM = 1` picks an online vCPU), SPI
`ISPENDR`/`ISACTIVER`, `IPRIORITYR`/`ICFGR`.

Per-vCPU ICC: `SRE_EL1` (0x7), `PMR`, `BPR1`, `CTLR_EL1` (`0x8C00`: 5 priority bits, EOImode 0),
`IGRPEN1`, `RPR`, and `IAR1`/`EOIR1`/`HPPIR1` operating only on that vCPU's pending set (its SGI/PPI
frame plus SPIs routed to it). `IAR1` returns 1023 when idle, `EOIR1` deactivates and recomputes RPR,
`HPPIR1` does not ack. `SGI1R` decodes Aff1/TargetList[15:0]/INTID[27:24]/IRM[40]
(`hw/intc/arm_gicv3_cpuif.c:1810-1872`), pends the INTID in each target's frame and wakes blocked
targets.

Device lines stay PL011 33 and virtio-mmio `48+i` (`hw/arm/xltm.c:294-312`), routed through
IROUTER; timer PPIs 27/30 are per-vCPU by construction.

ITS is **not needed in P2.5**: no PCIe/MSI, virtio-mmio uses wired SPIs, EDK2 reads only `reg` from
`virtio,mmio`, and the baseline boots without an `/its` ([`FDT-NOTES.md`](FDT-NOTES.md) §4, §8).
ITS (`0x08080000`) comes with PCIe in P3.

## 7. Timers

Apply per-vCPU: `CNTP_CTL/CVAL`, `CNTV_CTL/CVAL`, `CNTKCTL`. Shared: `CNTFRQ_EL0 = 62,500,000`
(16 ns ticks) and the virtual counter. Choose **one** clock source: today the engine derives ticks
from `CLOCK_MONOTONIC` (`xlt/src/p2.cpp:235-242`) while the machine exports
`QEMU_CLOCK_VIRTUAL/16` for `CNTVCT` (`hw/arm/xltm.c:154`). Use the QEMU virtual clock everywhere
(host op), because it is what `virt` and the baseline expose and it pauses with the VM. Firing
semantics are the P2.3 ones (`xlt/src/p2.cpp:244-260`): when enabled, unmasked and
`now >= CVAL`, pend PPI 30 (`CNTP`) or 27 (`CNTV`) **on the owning vCPU**, and wake it. The
scheduler's sleep-until deadline is the minimum armed CVAL across online vCPUs; `CNTV_CTL.ISTATUS`
is computed on read, never stored.

## 8. PSCI

Keep the HVC conduit (`/psci method = "hvc"`, `hw/arm/xltm.c:402`) and the ID set already answered
by `xltm_hvc` (`:223-271`), now per-CPU:

| Function | ID | Behaviour |
| --- | --- | --- |
| `PSCI_VERSION` | `0x84000000` | `0x00010001` |
| `PSCI_FEATURES` | `0x8400000A` | 0 for the IDs below, -1 otherwise |
| `CPU_SUSPEND` | `0xC4000001` | return -1 (no powerdown); do not silently WFI |
| `CPU_OFF` | `0x84000002` | caller → OFF, does not return |
| `CPU_ON` | `0xC4000003` | see below |
| `AFFINITY_INFO` | `0xC4000004` | level 0: 0 ON, 1 OFF, 2 ON_PENDING; level >0: 0 |
| `MIGRATE_INFO_TYPE` | `0x84000006` | 2 (no TOS) |
| `SYSTEM_OFF`/`RESET` | `0x84000008/9` | machine exit (as today) |

CPU_ON semantics follow QEMU's `arm_set_cpu_on()` (`target/arm/arm-powerctl.c:95-187`):

* MPIDR is matched against `Aff0 = vCPU index`, `Aff1..3 = 0`; unknown MPIDR → `-2`
  (`arm_get_cpu_by_id()`, `:31-50`).
* `entry` must be 4-byte aligned (AArch64) → otherwise `-2`; entry outside RAM → `-2`.
* Already ON → `-4` (ALREADY_ON); ON_PENDING → `-5` (ON_PENDING) (`:127-132`, `:165-170`).
* Success path: reset the vCPU architecture state, set `x0 = context_id`, `PC = entry`, state
  ON_PENDING→ON, `power_state = ON` (`:60-93`). HakiOS's loader uses `CPU_ON 0xC4000003` and
  `AFFINITY_INFO 0xC4000004` (`xnuloader/loader.c`, platform table `psci_hvc = 1`), so this is
  the contract it will exercise.

Start state: the machine has no EL2/EL3 for the guest (DT-only machine, no `has_el2`), so secondary
CPUs start at **EL1h**, DAIF masked, MMU off (`SCTLR_EL1 = 0`, `VBAR_EL1 = 0`), i.e. the
architectural reset state that `cpu_reset()` + `arm_emulate_firmware_reset(target_el = 1)`
implements (`target/arm/cpu.c:559-584`). Secondary bootstrap then mirrors the primary: firmware or
the payload sets VBAR/SCTLR/TTBR itself.

## 9. `-smp`, the DT and the guest contract

* `MachineClass.max_cpus = 4` (today 1, `hw/arm/xltm.c:608`); `-smp N` selects the number of
  vCPUs (`1..4`), `-smp 1` remains supported for diagnostics. `fw_cfg` `NB_CPUS` becomes
  `ms->smp_cpus` (today hard-coded 1, `:530-532`).
* FDT: one `/cpus/cpu@N` per vCPU (`reg = N`), `/psci` unchanged; `/intc` redist size
  `0x20000 * smp_cpus`. This is exactly the shape `virt` emits and EDK2 already consumes.
* The guest must not be promised more CPUs than the engine schedules. If `cpus=4` is passed but
  `-smp 2`, CPU_ON for MPIDR 2/3 returns `-2` and the guest hang is the guest's; document that
  parity runs use `-smp 4` (matching [`BOOT-BASELINE.md`](BOOT-BASELINE.md) line 63).

## 10. Test plan

Fixtures live in `xlt/tests/fixtures/p2/smp/` and run under both TCG and xlt, exactly like the
P1/P2 oracles (see [`NOTES.md`](NOTES.md)):

| Fixture | Mechanism | Pass criterion |
| --- | --- | --- |
| `smp-sgi` | CPU0 sends SGI to CPU1; CPU1 handler prints a marker | serial identical to TCG; marker once per send |
| `smp-spinlock` | four vCPUs increment a shared counter `N` times under `LDXR/STXR` | final counter `4N`, no lost update, no timeout |
| `smp-atomics` | `LDADD/LDCLR/LDSET/LDEOR` and `CAS` on one word from all four vCPUs | exact arithmetic result; `CAS` retry loop converges |
| `smp-wfi` | CPU1 `WFI`; CPU0 sends SGI; CPU1 prints after wake | wake within one slice; no busy-wait spin in the log |
| `smp-psci` | CPU0 `CPU_ON(1, entry, 0xfeed)`; CPU1 prints `x0`, then `CPU_OFF` | `AFFINITY_INFO` transitions 2→0→1; second CPU's marker appears |
| `smp-psci-neg` | CPU_ON bad MPIDR, CPU_ON twice, AFFINITY level 1 | returns `-2`, `-4`, `0` in order |
| `smp-mmu` | secondaries running with MMU on, shared page tables, TLBI from CPU0 | data visible on CPU1 after `DSB`+TLBI; no stale TLB |

Oracle: run each fixture under
`qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 4 -m 256M -accel tcg -kernel <elf>`,
capture serial, and require byte-identical output from `-M xlt -smp 4 -accel xlt`. Where they
disagree, the ARM ARM wins (QEMU's exclusive model is knowingly approximate,
`target/arm/tcg/translate-a64.c:2408-2421`); record deviations in the fixture notes.

Acceptance for P2.5: the HakiOS payload boots with `cpus=4` and reaches the five markers of
[`BOOT-BASELINE.md`](BOOT-BASELINE.md) §5 (loader 8 s, Darwin 10 s, `vm_page_bootstrap` 10 s,
first `frames in` 346.15 s, home screen 486.96 s), no panic/assert, and the home-screen screendump
matches the reference sha256 `08fd041d…` (or a documented, reviewed difference), with cold-boot
wall time `≤ 486.96 s` median of three at comparable load — the gate in
[`ACCEPTANCE.md`](ACCEPTANCE.md) §1-§2.

## 11. Risks

| # | Risk | Mitigation |
| --- | --- | --- |
| R1 | Deadlock: a vCPU blocks in WFI while holding a lock another vCPU spins on; with one host thread nobody runs | WFI wakes on any deliverable IRQ; scheduler watchdog (§3) dumps state instead of hanging; fixture `smp-wfi` and `smp-spinlock` cover the ordering |
| R2 | Lost wakeup: IRQ pended while a vCPU is blocked | check pending set on every block/unblock transition; wake is part of `set_irq` |
| R3 | Unfair scheduling: a spinning vCPU starves others | fixed slices + round-robin; no priority inheritance; watchdog counts retired instructions per vCPU |
| R4 | Monitor false-sharing: unrelated stores on the same 64 B granule fail a `STXR` repeatedly | retry loops are architecturally allowed; per-granule granule size is fixed; metrics count spurious failures to catch livelock |
| R5 | Stale translated code after another vCPU writes code or after `IC` | code-page bitmap + generation check at slice boundary (§5) |
| R6 | GIC model diverges from GICv3 (SGI target decode, EOI/RPR, 5 priority bits) | oracle fixtures; P2.3 already pinned the single-CPU subset; EDK2/XNU read `ICC_CTLR` and adapt |
| R7 | Timer clock drift between engine (`CLOCK_MONOTONIC`) and machine (`QEMU_CLOCK_VIRTUAL`) | single clock source (QEMU virtual) for all vCPUs (§7) |
| R8 | Memory-ordering bugs that only appear in P3 parallel mode | barriers stay explicit in the design; P3 must re-audit §5 |
| R9 | Single-vCPU fallback quietly becomes the parity claim | acceptance requires `-smp 4`; `-smp 1` results labelled diagnostic |
| R10 | ITS/PCIe assumptions leak in from the TCG baseline | P2.5 keeps P2.4's DT-only, virtio-mmio, no-ITS configuration; PCIe is P3 |

## 12. Landing plan

1. **SMP-0 — decode + monitor**: LDXR/STXR/CLREX/LDAXR/STLXR and LDAR/STLR (all B/H/W/X forms),
   `SEV`/`WFE` blocking and an LSE/PAC/BTI trap; monitor fixtures under one vCPU, `decode_test`
   coverage. The audit resolved size: decoder + semantics work, no multi-week LSE lifter.
2. **SMP-1 — per-vCPU state**: split `P2Engine::Impl` per vCPU, GICR frames, ICC and timer
   per-vCPU, ABI additions, block cache moved into `Impl`; all P2.1-P2.3 oracles must still pass
   with one vCPU.
3. **SMP-2 — scheduler + GIC/timer**: run queue, slices, WFI/WFE/SEV, SGI routing, IRQ wakeups,
   `smp-sgi`, `smp-wfi`, `smp-spinlock`, `smp-atomics` fixtures green.
4. **SMP-3 — PSCI**: CPU_ON/OFF/AFFINITY_INFO, secondary start state, four `/cpus` nodes,
   `NB_CPUS`, `smp-psci`/`smp-psci-neg` green; then the full payload with `cpus=4`.
5. **SMP-4 — parity**: markers, screenshot, timing per [`ACCEPTANCE.md`](ACCEPTANCE.md); collect
   spurious-`STXR`/watchdog counters in the report.

## 13. Open questions (unverified)

* ~~Whether HakiOS's kernel uses LSE atomics or only `LDXR/STXR`~~ — **resolved**: no LSE/CASP in
  the audited payload ([audit](../../../reports/xlt-payload-isa-audit.md)). Caveat: the audit
  covers the kernel and on-disk executables; `libsystem_kernel`, `libdispatch`, `libobjc` and UIKit
  are in the ~3.4 GB split dyld cache (unaudited), and an arm64e image (jailbreak debs are fat
  `arm64`+`arm64e`) stays open — audit §6-§7.
* Whether EDK2 brings secondary CPUs up with PSCI before handing over (ArmVirtQemu's
  `ArmPsciMpCoreInfoLib` suggests it does; not verified here).
* Whether XNU's idle path uses `WFI` on secondaries or a spin loop; this drives R1/R3.
* Whether the guest needs `GICR_TYPER.Affinity_Value`/`LAST` to match `virt` exactly.
* Whether cooperation keeps the ~8× clock factor of the single-vCPU probe from reappearing (the
  probe never reached the UI, so this is a hypothesis).

## 14. Three decisions most likely to change scope

1. ~~Exclusives/LSE are a prerequisite~~ — **resolved**: exclusives (2,232) + `LDAR/STLR` (438) are
   required and are exactly SMP-0's scope; no LSE/CASP means no multi-week lifter. Watch items: an
   unexpected LSE image (the trap covers it) and the unaudited cache libraries (audit §6-§7).
2. **Cooperative vs parallel.** If the boot path spins on a lock held by a WFI-blocked CPU (R1) in a
   way the wake rules cannot break, the fallback is P3-style parallel engines — a redesign, not a
   tuning change.
3. **Four vCPUs vs a single-vCPU parity claim.** One vCPU avoids §4-§8 but risks the ~8× clock
   slowdown and changes what "parity" means; the acceptance gate currently requires `-smp 4`.

## 15. References

* Engine: [`xlt/src/p2.cpp`](../../../xlt/src/p2.cpp), [`xlt/src/libxlt.cpp`](../../../xlt/src/libxlt.cpp),
  [`xlt/src/libxlt_c.h`](../../../xlt/src/libxlt_c.h), [`xlt/src/xlt_insn.h`](../../../xlt/src/xlt_insn.h).
* Machine/accel: `hw/arm/xltm.c`, `accel/xlt/xlt-accel.c`, `accel/xlt/xlt-accel-ops.c` in the
  patched QEMU tree (see [`../INTEGRATION.md`](../INTEGRATION.md) for the patch series).
* QEMU 8.2.2: `accel/tcg/tcg-accel-ops-rr.c` (round-robin precedent),
  `target/arm/tcg/psci.c`, `target/arm/arm-powerctl.c`,
  `target/arm/tcg/translate-a64.c` (exclusives/atomics), `target/arm/tcg/op_helper.c` (WFI/WFE),
  `hw/intc/arm_gicv3_cpuif.c`, `hw/intc/gicv3_internal.h`.
* Payload audit: [`reports/xlt-payload-isa-audit.md`](../../../reports/xlt-payload-isa-audit.md)
  (ISA counts, method, unaudited cache).
* Repo: [`MACHINE-SPEC.md`](MACHINE-SPEC.md), [`ARM-DETAILS.md`](ARM-DETAILS.md),
  [`BOOT-BASELINE.md`](BOOT-BASELINE.md), [`ACCEPTANCE.md`](ACCEPTANCE.md), [`PLAN.md`](PLAN.md),
  [`NOTES.md`](NOTES.md), [`../../../docs/stage25-multicore.md`](../../../docs/stage25-multicore.md),
  [`../../../docs/handover.md`](../../../docs/handover.md).
