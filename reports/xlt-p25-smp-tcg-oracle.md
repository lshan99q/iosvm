# xlt P2.5 — secondary-CPU (cpu1) TCG oracle, for t293 SMP bring-up

Task: t302. Date: 2026-12-09. Purpose: give code4/exp a TCG ground truth for the
first EL1 execution of a secondary CPU (`-smp 4`), and decide whether xlt's
HIGH-half `SP=0xfffffffB…` is a wrong value or a mapping bug.

## Verdict

TCG itself puts secondary-CPU stacks in canonical HIGH-half heap VAs
(`0xfffffffbc9b63aa0`, `0xfffffff313a57aa0`, `0xfffffff931a08000` observed across
boots), so t293's "SP must live in 0xfffffff0…" suspicion is **not** supported.
At the first `_clock_interval_to_deadline` on cpu1, TCG runs in **EL1t** with the
active SP = SP_EL0 at `0xfffffffbc9b63aa0`, SP_EL1 (interrupt stack)
`0xfffffff931a08000`, TTBR0 `0x18fa18000`, TTBR1 `0x18fa19000`, TCR
`0x22a51a251a`, SCTLR `0x3454593d`. xlt's observed SP `0xfffffffbc43bba70`
is in the same heap region and is a plausible value; the bug is that xlt's
per-CPU translation state does not map it (t293 data abort `far = sp+0x10` at
`_clock_interval_to_deadline+4`), i.e. a per-vCPU TTBR/TCR/TLB or pmap issue,
not an obviously corrupt SP.

## Setup

- TCG: `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`
- `-M virt,gic-version=3 -cpu cortex-a76 -smp 4 -m 7G`, pflash
  `efi64.fd` + fresh `vars-base.fd`, ESP `/data2/xlt-work/t133/esp`,
  payload `@0xF0000000`, `-serial file:...`, `-gdb tcp:127.0.0.1:1252x -S`,
  driven by `gdb-multiarch -batch` (`/data3/xlt-work/t302/oracle-v{1,2,3}.gdb`).
- Symbols from `/data3/xlt-logs/t264/kernel.syms`; kernel image same
  payload/kernel as t293 (`_LowResetVectorBase 0xfffffff00745d000`,
  `_reset_vector 0xfffffff00745d400`, `start_cpu 0xfffffff007460018`,
  `_cpu_start 0xfffffff00744f988`, `_psci_smp_start_cpu 0xfffffff007473c5c`,
  `_clock_interval_to_deadline 0xfffffff0072c907c`).
- All logs: `/data3/xlt-logs/t302/` (`gdb-oracle-v2.log`, `gdb-oracle-v3.log`,
  `serial3.log`, `serial4.log`).

## cpu1 first EL1 execution

| item | TCG value |
|---|---|
| first PC (PA, MMU off) | `0xf745d000` (`_LowResetVectorBase`) |
| PSTATE at reset | `0x400003c5` (EL1h, DAIF=0x3c0) |
| x0 (PSCI context) | `0` |
| MPIDR_EL1 | `0x80000001` |
| SCTLR_EL1 at reset | `0x30c50838` → reset vector writes `0x30d00800` (M=0) |
| TTBR0/TTBR1/TCR at reset | 0 / 0 / 0 |
| VBAR_EL1 at reset | 0 → `0xf745f000` (`LowSecondaryExceptionVectorBase` PA) |
| CNTV_CTL/CVAL at reset | 0 / 0 |
| cpu_data (PA) | `0x18fd62720` (CPU1; per-CPU stride `0x4000`) |
| SP_EL1 source | `[cpu_data+0x28]` → `0xfffffffb469c4000` (this boot) |
| SP_EL0 source | `[cpu_data+0x18]` → `0xfffffffbffdf4000` (this boot) |
| after MMU on (`0xf74603d4`) | TTBR0 `0xf71b2000`, TTBR1 `0x18fa19000`, TCR `0x22a51a251a`, VBAR `0xfffffff007459000` |
| first `_clock_interval_to_deadline` | pc `0xfffffff0072c907c`, PSTATE `0x20400204` (EL1t), SP=SP_EL0 `0xfffffffbc9b63aa0`, SP_EL1 `0xfffffff931a08000`, x0=5, x1=0x3b9aca00 |
| at that point | TTBR0 `0x18fa18000`, TTBR1 `0x18fa19000`, TCR `0x22a51a251a`, SCTLR `0x3454593d`, MAIR `0xc08044f00bb44ff`, VBAR `0xfffffff007459000` |

Boot-to-boot variation (same assets, different boot): cpu1 SP_EL1
`0xfffffff7d837c000` vs `0xfffffffb469c4000`; first-clock SP
`0xfffffff313a57aa0` vs `0xfffffffbc9b63aa0`; SP_EL1 `0xfffffffb469c4000`
vs `0xfffffff931a08000`. All are canonical high-half kernel-heap VAs, so the
exact value is allocation/timing dependent; the class of address is normal.

## XNU start order observed (gdb, thread ids)

```
cpu0: cpu_start(cpu=0) → cpu_start(cpu=1) → psci_smp_start_cpu(cpu=1)
cpu1 reset (t=2, 0xf745d000) → start_cpu → common_start (MMU on)
cpu1: cpu_start(cpu=2) → psci_smp_start_cpu(cpu=2)   [thread 2]
cpu1: cpu_start(cpu=3) → psci_smp_start_cpu(cpu=3)   [thread 2]
cpu2/cpu3 resets follow the same 0xf745d000 path
```
`_arm_init` was hit only on cpu0 in these runs; secondaries reach
`_cpu_start` via `start_cpu` → `common_start` and then `_clock_interval_to_deadline`.

## Reset / start_cpu disassembly (TCG kernel image)

- `_LowResetVectorBase 0xf745d000`: `b _reset_vector`.
- `_reset_vector 0xf745d400`: set `VBAR_EL1 = LowSecondaryExceptionVectorBase`
  (PA `0xf745f000`), `SCTLR_EL1 = 0x30d00800` (M=0), OSLAR; scan cpu_data
  array at `0xf71c6180` (16 × 0x4000) with `MPIDR_EL1 & 0xffff`, load resume fn
  from `[cpu_data+0xb0]`, `br` it.
- `start_cpu 0xf746000c`: save x19; `add x21,x20,#0`,`ldr x0,[x21,#0x18]`,
  `ldr x1,[x21,#0x28]`; set `SP_EL0`/`SP_EL1` banks, then branch
  `common_start 0xf7460324` (MMU on). `psci_smp_start_cpu 0xf7473c5c` gets
  `ml_static_vtop(LowResetVectorBase)` (PA `0xf745d000`) as the PSCI entry and
  passes cpu_data as context.

## Against t293 (xlt) — what to fix

- xlt reports cpu1 reset/entry `0xf745d000`, MPIDR fixed to `0x80000000|cpu`
  (t293), and its first `_clock_interval_to_deadline+4` data abort has
  `far = sp+0x10 = 0xfffffffbc43bba80`, i.e. the store's own stack page is
  unmapped. TCG's equivalent stack VA (`0xfffffffbc9b63aa0`) is mapped.
- Therefore: compare xlt per-CPU `TTBR0_EL1`, `TTBR1_EL1`, `TCR_EL1`,
  `SCTLR_EL1`, `MAIR_EL1`, `VBAR_EL1` at the same point with the table above.
  If xlt's values match but the page faults, the fault is in the walker /
  soft-TLB / negative-cache handling of the per-CPU page tables (t293 suspects a
  shared soft_tlb); if TTBR1/TCR differ, it is the per-vCPU translation setup.
- TCG runs the clock in **EL1t** (SP_EL0 active). Check xlt's SPSel/SP-bank
  handling at `_clock_interval_to_deadline` (t172's `mov sp` semantics) — an
  SP bank switch that selects the unmapped `SP_EL1` interrupt stack would also
  produce `far = sp+0x10` with the same fault.

## Limitations

- GICR_WAKER read at cpu1 reset was taken from cpu0's frame (`0x080a0014`) and
  is 0; per-CPU GICR frames (cpu1+) and per-CPU SGI/PPI config were not
  captured in this pass (optional follow-up).
- SP values vary per boot (allocation/timing); the table is one boot each.
- No xlt 7G was run for this task (exp/code4 were using the host).

## Artifacts

`/data3/xlt-logs/t302/`: `gdb-oracle-v2.log`, `gdb-oracle-v3.log`,
`serial3.log` (36,774 B), `serial4.log`, `qemu*.out`, gdb scripts under
`/data3/xlt-work/t302/`.
