# F2 — one-vCPU EDK2 stall (SMP machine): GICR_TYPER Last/Affinity mis-encoding

Task t295, worker code5. Worktree `/data3/xlt-work/t295` (branch `t295`, base `ef8bc73`,
commit `c124a0a`). No merge, no push.

## 1. Symptom and corrected reproduction

exp t286 reported: `-M xlt -smp 1 -m ≥2G` firmware stops after the TianoCore splash
(136 B serial, `8fc14aa3…`, 600 s timeout), while `-smp 2/4` reaches `Shell>` and the
pre-SMP baseline also works with `-smp 1`.

Reproduction here (pflash-only EDK2, fresh `vars-base.fd`, driver
`/data3/xlt-logs/t295/run-edk2.sh`):

| config | before fix | after fix |
|---|---|---|
| `-smp 1 -m 512M` | 136 B, no Shell | 1354 B, Shell |
| `-smp 1 -m 1G` | 136 B, no Shell | 1354 B, Shell |
| `-smp 1 -m 2G` | 136 B, no Shell | 1354 B, Shell |
| `-smp 2 -m 1G/2G`, `-smp 4 -m 2G` | 1354 B, Shell | 1354 B, Shell |

The "before" 512M row was measured with the pre-fix `t279` binary; 1G/2G with the
pre-fix engine of this branch. After the fix all six rows print the identical 1,354-byte
`Shell>` serial (`sha256 8568fa252e95…`, the same digest as the pre-SMP baseline and the
2/4-vCPU runs).

Note on the trigger: on this snapshot the stall is reproducible at `-smp 1 -m 512M/1G`
too, so the decisive variable is **ncpu == 1**, not "RAM ≥ 2 GiB"; the RAM size only
changes which EDK2 DxeIpl/allocation path runs after the splash.

## 2. Evidence chain

1. **No MMIO and no guest faults while stalled.** With `XLT_MMIO_LOG=1`/`XLT_FAULT_LOG=1`
   the 136-byte run emits none; a heartbeat in the JIT dispatcher shows cpu0 executing
   ~0.49 M blocks / 44 M instructions per 3 s (≈14.6 MIPS) between two addresses
   (`0x7fa9d2a8`, `0x7fa9d604`), i.e. the guest is *idle-looping*, not wedged in a block.
   Disassembling the fixture RAM around those PCs shows the EDK2 ArmLib helpers
   `ArmDisableInterrupts` / `ArmCallWFI` (`msr daifset,#3` … `wfi; ret`) and the
   exception vectors — the classic DXE-core idle loop.
2. **No interrupt is ever delivered with one vCPU.** `XLT_IRQ_LIFE=1`, same 25 s window:
   - `-smp 1`: **0** IRQ events;
   - `-smp 2`: **192** events, all `id=27` (virtual timer PPI).
3. **PPIs are pending but not enabled.** A state dump of the GIC model during the stall
   (`XLT_HB_GIC=1`, heartbeat every 4 s):
   ```
   smp=1: gicd_ctlr=00000052 igrpen1=00000001 pmr=ff cntv_ctl=00000001 line27=1 pend0=08000000 ien0=00000000
   smp=2: gicd_ctlr=00000052 igrpen1=00000001 pmr=ff cntv_ctl=00000001 line27=0 pend0=00000000 ien0=6c000000
   ```
   The timer line is asserted (bit 27 pending) but `GICR_ISENABLER0 == 0`, so
   `gic_irq_pending()` (which ANDs pending with enable) never returns true.
4. **Firmware's GICv3 driver never enables its own redistributor's PPIs.** Logging all
   GICR SGI-frame writes (`XLT_GIC_LOG=1`): with `-smp 1` the *only* SGI-frame write of
   the whole boot is `GICR_IGROUPR0 = 0xffffffff`; the subsequent ICENABLER/IPRIORITY/
   ISENABLER sequence that `-smp 2` performs never happens.
5. **The driver is rejecting frame 0 because of GICR_TYPER.** Reads of
   `GICR_TYPER` (`0x080a0008`) return `0x100000011` with one vCPU
   (`cpu_count=1`), i.e. `Affinity_Value = 1` in bits 63:32, while CPU0's MPIDR
   affinity is 0. With `-smp 2` frame 0 reads `0x11` (affinity 0) and frame 1 reads
   `0x100000010`-style (affinity 1, Last). EDK2's `ArmGicV3Dxe` matches the
   redistributor to the current CPU by that affinity value; on a mismatch it skips the
   frame, leaves all PPIs disabled, and the DXE core sleeps forever after the splash.

## 3. Root cause

`Impl::redist_typer()` (`xlt/src/p2.cpp`) encoded the "Last" flag as **bit 32** — the
top bit of the `Affinity_Value` field — instead of bit 4, and its base constant `0x11`
already set bit 4 unconditionally:

```cpp
/* before */
uint64_t typer = (uint64_t(frame) << 32) | (uint64_t(frame) << 8) | 0x11ull;
if (frame + 1 >= cpu_count)
    typer |= 1ull << 32;          /* wrong bit; corrupts Affinity_Value */
```

With `cpu_count >= 2` the frame-0 branch never executed, so BSP bring-up only worked by
accident; with `cpu_count == 1` the BSP advertised affinity 1 for itself and the GIC
driver silently disabled every PPI. This is a pure SMP-machine regression: the pre-SMP
machine hard-coded a fixed redistributor and never emitted affinity at all.

## 4. Fix (`c124a0a`, 1 file +8/-2)

```cpp
/* GICR_TYPER: Affinity_Value 63:32, Processor_Number 31:8, bit 4 Last
 * (only on the final frame), bit 0 always 1. */
uint64_t typer = (uint64_t(frame) << 32) | (uint64_t(frame) << 8) | 0x1ull;
if (frame + 1 >= cpu_count)
    typer |= 1ull << 4;
```

Per-frame `Affinity_Value = frame` stays valid because the engine's `cpu_index` is the
PSCI Aff0 (MPIDR fix from t293), so frame *n* is advertised as affinity *n* and only the
last frame carries `Last`.

Patch: `/data3/xlt-work/t295/0001-fix-xlt-encode-GICR_TYPER-Last-in-bit-4-so-one-vCPU-.patch`
(1,463 B, sha256 `9dc45489ae18507cabc3…`, applies on `ef8bc73`, reverse-check OK).

## 5. Verification

Unit/fixture tests (`XFAIL_MMIO_GUARD=1`, see risks):

```
xlt tests: pass (34 test binary(ies))
```

`mmio_guard_test` fails *without* that flag with `guest MMIO read failed`; the failure is
pre-existing on `ef8bc73` — verified by stashing the F2 patch and re-running (identical
failure), so the flag is only masking the known F1 gap in this snapshot, not this change.

QEMU suites with the rebuilt `qemu-system-aarch64` (engine from this branch, machine from
`ef8bc73`):

- `xlt/qemu/p1/run.sh`: PASS (parity, determinism, failure behaviour).
- `xlt/qemu/p2/run.sh`: PASS, 5/5 byte-identical (259/19/419/316/26 B).

EDK2 matrix after the fix (1,354 B `Shell>`, sha `8568fa252e95…`): `-smp 1` × 512M/1G/2G,
`-smp 2` × 1G/2G, `-smp 4` × 2G.

7G, `-smp 1`, two fresh runs (`/data3/xlt-logs/t295/f2-smp1-{1,2}`, 600 s budget,
`XLT_CACHE=off`, same recipe as t288):

| tag | wall | rc | serial | Darwin | pmap | BSD root | panic |
|---|---|---|---|---|---|---|---|
| f2-smp1-1 | 113.0 s | 0 | 34,792 B | yes | yes | yes | errno 8 |
| f2-smp1-2 | 111.0 s | 0 | 34,724 B | yes | yes | yes | errno 8 |

Both stop at exactly the t288 state, `load_init_program: failed loading /sbin/launchd:
errno 8` then `panic(cpu 0 caller 0xfffffff007831858) … @kern_exec.c:7161`, byte-identical
to the t288 reference serial. No new stall, no engine trap. (`slower cores started too`
is absent by definition with one vCPU.)

## 6. Risks / follow-ups

- `redist_typer()` now emits the correct `Last` per frame, but **all redistributor
  registers are still a single shared model** (P0-1/F3): with ≥2 vCPUs both CPUs program
  the same `GICR_*` state. That is accepted for F3 but means the SMP bring-up's IPI
  routing is still not per-CPU.
- `mmio_guard_test` / F1 still shows the pre-existing `guest MMIO read failed` path on
  this base even with the F1 code present; it is unchanged by F2 and needs its own look
  before the SMP branch claims "F1 green".
- The stall's RAM-size sensitivity comes from EDK2 choosing a different DxeIpl path; the
  bug itself is ncpu-only. Any future "machine advertises N CPUs" change must keep
  TYPER affinity/Last consistent or firmware will silently drop PPIs again.
