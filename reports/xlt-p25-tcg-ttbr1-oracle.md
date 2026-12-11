# TCG ground truth for the TTBR1 walk-miss point (t330)

Date: 2026-12-09. Scope: TCG side only. No engine change, no commit.

## Question

xlt stops after `dlil_init … Proceeding.` with a page-walk diagnostic for high-half heap
VAs (`0xfffffff1ca000000`, `0xfffffff282ec0000`, …). The tentative reading was "TCG has this
page mapped and xlt's walker misses it, possibly a 16 KiB granule/T1SZ issue". This report
checks that on TCG with the same 7G recipe.

## Setup

```
/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 \
  -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 7G -accel tcg,tb-size=384 \
  -net none \
  -drive if=pflash,format=raw,readonly=on,file=/data3/xlt-work/p2-fixtures/boot/images/efi64.fd \
  -drive if=pflash,format=raw,file=/data3/xlt-logs/t331/vars.fd \
  -drive file=fat:rw:/data2/xlt-work/t133/esp,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0 \
  -device loader,file=/data3/xlt-work/p2-fixtures/boot/images/payload.bin,addr=0xF0000000,force-raw=on \
  -display none -monitor none -no-reboot -serial file:/data3/xlt-logs/t331/serial.log \
  -S -gdb tcp::1261 -qmp unix:/data3/xlt-logs/t331/qmp.sock,server=on,wait=off
```

Driver scripts/logs are in `/data3/xlt-logs/t331/` (`run_tcg.py`, `gdb*.cmd`, `gdb*.log`,
`walk2.py`, `dumpwalk.py`, `l1/l2/l3.bin`). Guest page tables were dumped with QMP
`pmemsave` and decoded offline; system registers were read via the gdbstub.

## xlt-side evidence (for the VA to check)

From `/data3/xlt-logs/t303/t328-smp1-1/` (xlt 819d51e+bb73887):

```
xlt: nested exception cpu=0 ec=25 iss=47 pc=fffffff0076f76c8 far=fffffff1ca000000
     vbar=fffffff007459000 sctlr=3454593d elr=fffffff0072d6298 sp=fffffff916017c10 kind=1 halted
xlt: walk cpu=0 va=fffffff1ca000000 ttbr0=000000018fa18000 ttbr1=000000018fa19000
     tcr=00000022a51a251a sctlr=000000003454593d el=1 level=1 table=000000018fa19000
  L1 pa=000000018fa19638 index=0c7 desc=200000018fa21003
  L2 pa=000000018fa21280 index=050 desc=180000018fd17003
  L3 pa=000000018fd17000 index=000 desc=0000000000000000
```

Other t328-smp1 runs hit the same PC with different heap VAs (`0xfffffff282ec0000`,
`0xfffffff1d1d20000`, `0xfffffff9d8178000`, `0xfffffffbf9dfc000`). The instruction is
`pc = 0xfffffff0076f76c8`; it is the same in every run.

## TCG instruction and fault

`hbreak *0xfffffff0076f76c8` (this is `_skmem_sysctl_init+0x18`, symbol from
`/data3/xlt-logs/t264/kernel.syms`). Disassembly at the breakpoint:

```
fffffff0076f76b0  stp  x29, x30, [sp, #-16]!
fffffff0076f76b4  mov  x29, sp
fffffff0076f76b8  mov  x0, #0
fffffff0076f76bc  bl   fffffff007910674
fffffff0076f76c0  cbz  x0, fffffff0076f7d20
fffffff0076f76c4  mov  w8, #3
fffffff0076f76c8  str  w8, [x0]          <-- xlt faults here
```

At the first hit x0 is a per-boot heap VA (examples: `0xfffffff320d78000`,
`0xfffffff1d9d38000`, `0xfffffff8f1bcc000`, `0xfffffff7b4000000`, `0xfffffff9ab9b8000`),
x8 = 3. Single-stepping the `str w8,[x0]` moves the PC to `0xfffffff007459000` (VBAR), so
**TCG takes a fault too**:

```
pc = 0xfffffff007459000        (vector: b 0xfffffff00745a000)
ESR_EL1  = 0x96000046          EC=0x25 Data abort from same EL, IL=1, WnR=1, DFSC=0x06
FAR_EL1  = <x0>                translation fault, level 2, write
ELR_EL1  = 0xfffffff0076f76c8  the str itself
SPSR_EL1 = 0x60400204          M=4 (EL1t), D=1, I=0
VBAR     = 0xfffffff007459000
```

After the guest's synchronous-exception handler runs, TCG **returns to the same instruction**
(second hbreak hit at `0x76f76c8`, same x0), and this time `si` advances to
`0xfffffff0076f76cc`: the handler has established the mapping (demand-style repair). TCG then
boots on to the normal launchd-failure panic (`hakios: exec pid=1 path=/sbin/launchd`,
`load_init_program: failed loading /sbin/launchd: errno 8`), with no further fault at this PC.

## TCR/TTBR and the walk at the fault stage

At the kernel stage in question (gdb at `_dlil_init` entry, and again at
`_skmem_sysctl_init`):

```
TTBR0_EL1 = 0x000000018fa18000
TTBR1_EL1 = 0x000000018fa19000
TCR_EL1   = 0x00000022a51a251a
SCTLR     = 0x000000003454593d   (M=1)
VBAR      = 0xfffffff007459000
MAIR_EL1  = 0x0c08044f00bb44ff
ID_AA64MMFR0_EL1 = 0x101122      (TGran16 supported, but kernel chose 4K)
```

TCR decode: T0SZ=26, T1SZ=26, TG0=0 (4 KiB), TG1=2 (4 KiB), SH0=SH1=2 (outer shareable),
ORGN0/1=1, IRGN0/1=1, EPD0/EPD1=0, IPS=2 (40-bit PA), AS=0. So the kernel is running a
**4 KiB, 38-bit VA (64-T1SZ = 38), 3-level** TTBR1 regime — not 16 KiB. The L1 index therefore
uses bits 37:30 (8 bits), which is exactly what both xlt's walk (idx `0x0c7` for
`0xfffffff1ca000000`) and TCG produce.

TCG's own walk for `0xfffffff1ca000000` at the relevant stage:

```
L1 (base 0x18fa19000) idx 0x0c7  desc = 0x380000018fa28003   valid table
L2 (pa  0x18fa28000)  idx 0x050  desc = 0x0000000000000000   <-- level-2 translation fault
```

For `0xfffffff282ec0000` (the other xlt VA): L1 idx 0x0ca desc `0x380000018fa2b003`, L2 idx
0x017 desc `0` — same shape. For its own x0 (`0xfffffff320d78000`, etc.) TCG's ESR reports
DFSC=6 (level-2 translation fault), i.e. the page is **not mapped in TCG either** at the moment
of the store; the kernel's handler maps it before the retry.

## Answers

1. **Is the page really mapped?** No. At the exact instruction and stage, TCG's page tables
   have an invalid level-2 entry for these heap VAs; TCG's own `str w8,[x0]` takes
   `ESR=0x96000046` (translation fault, level 2, write) with `FAR = x0` and
   `ELR = 0xfffffff0076f76c8`. xlt's walk (`L3 desc = 0`) is the same translation fault, one
   level lower only because xlt had an L3 page where TCG had an invalid L2 entry at that moment.
2. **Granularity / VA width:** 4 KiB granule (TG1=2, TG0=0), T1SZ=26 → 38-bit VA, 3 levels;
   xlt's L1/L2/L3 index arithmetic matches TCG and the descriptor chain. This is not a 16 KiB
   granule or T1SZ problem.
3. **TCG "does not fault" is false.** TCG does fault, but its guest synchronous-exception
   handler repairs the mapping and retries the same instruction, after which the store succeeds
   and boot continues to launchd (`errno 8`). xlt instead reports a *nested* exception
   (`in_exc` already set) and halts: the walker is telling the truth; xlt's EL1t data-abort
   handler path (vector `VBAR+0x000` for the EL1t synchronous case, SPSR `0x60400204`) is what
   diverges.
4. **Direction for the fix:** do not change granule/T1SZ handling. Compare xlt's
   `sleh`/data-abort handling and pmap demand-fault/retry against TCG: first fault must map the
   page (or otherwise make the retry succeed) instead of faulting again in the handler. The
   x0 values are legitimate heap VAs; TCG's handler establishes them lazily.

## Caveats

- The faulting x0 differs per boot (heap allocation timing), so the exact VA is not stable; the
  PC and fault class are.
- QEMU's gdbstub showed register-name/value misalignment when several system registers were
  requested in one `info registers` after some breakpoints; the TTBR/TCR/SCTLR values quoted
  above are the ones consistent across `gdb1.log` and xlt's own dump, and the ESR/FAR/ELR/SPSR
  were read immediately at the vector.
- TCG page-table pages were read with QMP `pmemsave` while the vCPU was stopped at the
  breakpoint; table contents are from that stopped moment.

## Artifacts

- `/data3/xlt-logs/t331/`: `run_tcg.py`, `gdb1..gdb14.{cmd,log}`, `walk2.py`, `dumpwalk.py`,
  `l1/l2/l3.bin`, `cmd.txt`, `serial.log`.
- xlt reference logs: `/data3/xlt-logs/t303/t328-smp1-*/{serial.log,qemu.err}`.
- Kernel symbols: `/data3/xlt-logs/t264/kernel.syms`.
