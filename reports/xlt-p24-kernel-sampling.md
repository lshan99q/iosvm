# t147 kernel-entry PC sampling: xlt leaves/never enters the kernel

Status: sampling implemented (default off), 7G file-backed boot sampled to 800 s.
No commit.

## Implementation

- `xlt/src/sampling.{h,cpp}`: fixed ring of 4096 samples
  `{pc,total_insns,EL,SPSel}`, fixed 4096-slot PC histogram, no allocation on
  the hot path; periodic dump every 60 s and `atexit` dump.
- `XLT_HB=<seconds>` prints `XLTHB t=... pc=... insns=... kind=p2|jit`.
- `XLT_PC_SAMPLE=<N>` records every N guest instructions.
- `XLT_DXE_BASE` / `XLT_KERNEL_BASE` add `rel_dxe`/`rel_kernel` to dumps.
- P2 calls `sampling_p2` per instruction (guarded by one bool when disabled);
  JIT calls `sampling_jit` per block with the block's translated instruction
  count. Default off produces no extra output.
- `xlt/qemu/build-xlt.sh` libxlt source list includes `sampling.cpp`.

## Run

`xlt/qemu/p2/boot.sh --machine xlt --mem 7G --efi
edk2-debug/QEMU_EFI_64M.fd --vars ... --allow-single-cpu --vars-fresh`,
`XLT_HB=5 XLT_PC_SAMPLE=1000000 XLT_DXE_BASE=0x4792E000
XLT_KERNEL_BASE=0xfffffff007004000`, timeout 800 s.

Serial: exactly 26,628 B, sha256
`cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`,
ending `jumping to f745d4a8`; no new unsupported/bad-PC/Darwin/panic.

## Heartbeat

```
XLTHB t=400.003 pc=000000004792fd98 insns=334723890 kind=p2
XLTHB t=430.003 pc=000000004794ce0c insns=361975736 kind=p2
XLTHB t=435.003 pc=00000000a1003854 insns=366862426 kind=p2
XLTHB t=480.003 pc=00000000a1003854 insns=414165162 kind=p2
XLTHB t=600.003 pc=00000000a1003858 insns=516102438 kind=p2
XLTHB t=720.003 pc=00000000a1005510 insns=607636290 kind=p2
XLTHB t=800.003 pc=00000000a1005504 insns=668620457 kind=p2
```

At t=435 the PC jumps from DxeCore `0x4794ce0c` to **XNULOADER**
`0xa1003854`, not to the kernel `0xfffffff00745d4a8`. The guest keeps executing
(~0.83M instructions/s), but it remains in the XNULOADER image and DxeCore IRQ
handlers; **no sample after the jump is in the kernel high-VA range**.

## PC histogram (t=720 dump, ranks 1-10)

- rank 1 `a1005510` count 87
- rank 2 `a100385c` count 27
- rank 3 `a1003858` count 16
- rank 4 `a1003854` count 16
- rank 5 `47ff0d1c` count 9
- rank 6 `47ff0d20` count 8
- rank 7 `a10038b4` count 7
- rank 8 `4792fd98` count 6
- rank 9 `a1006040` count 6
- rank 10 `47ff0d18` count 6

`a1005510` is `BOOTAA64.EFI .text+0x4510` (XNULOADER base `0xa1000000`),
an interlocked cache-maintenance loop:

```
a1005504: dc civac, x9
a1005508: add      x9, x9, x8
a100550c: cmp      x9, x17
a1005510: b.lo     a1005504
```

The loop advances x9 and is finite, but it is still XNULOADER code. Last 32
samples at 800 s are `a1005510` or `a1005510`-adjacent; the DxeCore entries are
timer/IRQ handler work between loader iterations.

## TCG t148 reference

TCG at `0xFFFFFFF00745D4A8` (`__start`) executes the `_start_first_cpu`
trampoline: `msr daifset,#0xf`, VBAR/OSLAR, boot args, `tpidr*_el0=0`, SP setup,
`msr spsel,#1` (EL1h/SP_EL1), `br x9`; x30=0xA10053E8. It then enters kernel
`arm_vm_init`, `arm_init`, `pmap_enter_options_internal`,
`ml_parse_cpu_topology`, reaches `pmap_startup` at 26,656 B, panics at 32,385 B
and END at 57,183 B within ~8.4 s. There is no WFI; pmap_next_page is a 5-PC
busy loop.

## Conclusion: **卡** (not slow kernel progress)

xlt does not show any post-jump PC in the kernel high-VA range. Instead it
returns to/remains in XNULOADER (`0xa100...`), whose finite cache-maintenance
loop explains the increasing instruction count. This is not a single-PC WFI
stall and not slow kernel boot: the branch target/return path after
`__start`/`br x9` is wrong or the kernel returns to the loader before any
sampled instruction. The 800 s data cannot estimate a time to TCG's pmap/panic
milestone because xlt never reaches the first kernel milestone; PMAP/panic
serial output is absent.

Next diagnostic: log x9 and x30 at the `br x9` in `__start`
(`0xfffffff00745d4a8` window) and at XNULOADER `0xa10053e8`, then compare x9 to
the TCG kernel entry; a one-shot window trace is preferable to another 800 s
run.

## Regression checks (sampling disabled)

- `make -C xlt test`: 5/5 (decode 727, exclusive 36, p2_idregs 66, p2_irq 79,
  vector smoke).
- `xlt/qemu/p2/run.sh --engine xlt`: PASS 259/19/419/316/26 B.
- `mmu16k`: sha256 `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`.
- distro AAVMF 60 s: 78 B banner.
- No `XLTHB`/`XLTPC` output when env is unset.
