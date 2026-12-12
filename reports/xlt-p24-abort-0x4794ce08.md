# P2.4 abort at 0x4794CE08 — root cause: DC ZVA zeroes address 0

Status: **PASS (root cause identified; engine bug, not firmware)**
Commit under test: `3dc94422f379bcdce61a5c30de886d3d5d4b7b56` ("feat(xlt): add vector dup, extract and movi support")
Scratch: `/home/lshan/xlt/t82/` — no repo source changes.

## 1. Symptom

DEBUG ArmVirtQemu (`QEMU_EFI_64M.fd` sha256 `2b7fa1f7…`, vars sha256 `1b48a285…`),
`-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none`, build from
`/home/lshan/xlt/t81-qemu` (sha256 `4b5704ed…`):

- rc 70 after ~254 s, serial 5,858 B sha256 `a7728d4d…`, last line
  `ASSERT [DxeCore] …/DefaultExceptionHandler.c(343): ((BOOLEAN)(0==1))`.
- First exception at serial offset 1864:
  `Synchronous Exception at 0x000000004794CE08`, then `ESR 0x96000047 FAR 0x0`
  (`EC 0x25` data abort same EL, `ISS 0x47` = write, DFSC 7 = translation fault level 3).

With `XLT_P2_FAULT=1` the engine reports:

```
P2FAULT ec=25 pc=4794ce08 far=0 fsc=7 el=1 sctlr=30d0198d
        ttbr0=47fff000 ttbr1=0 tcr=280803518 vbar=4794d800 sp=4792de20
```

Guest registers at the abort: x0=`0x1FFFFE818`, x3=`0x1FFFFE880`,
x4=`0x1FFFFE918`, x19=0, sp=`0x4792DE20`, lr=`0x479422DC`,
PC chain `0x4794CE08 ← 0x479422DC ← 0x4794709C ← 0x4793042C ← 0x4793769C`.

## 2. Faulting instruction

Disassembly of the dumped image (`/home/lshan/xlt/t82/dump.bin`, QMP `pmemsave`
0x47800000 + 8 MiB) at the faulting PC:

```
4794cdf0  stp q0, q0, [x3, #64]
4794cdf4  stp q0, q0, [x3, #96]
4794cdf8  sub x1, x4, x3
4794cdfc  sub x1, x1, #0x100
4794ce00  add x3, x3, #0x80
4794ce08  dc zva, x3            <-- faulting instruction (d50b7423)
4794ce0c  add x3, x3, #0x40
4794ce10  subs x1, x1, #0x40
4794ce14  b.hi 4794ce08
```

This is the compiler-generated `memset` fast path: `dc zva, x3` is a 64-byte
zeroing store to the address in **x3**, not to address 0.

## 3. TCG ground truth at the equivalent PC

xlt addresses are TCG + 0x43000 (verified: `0x478EB000 + 0x43000 = 0x4792E000`,
`0x478F38F8 + 0x43000 = 0x479368F8`). Equivalent PC = `0x47909E08`.
A gdbstub breakpoint (Python RSP client; host gdb cannot target aarch64) hits it
3 times during a normal boot to `Shell>` and never faults:

- first hit: pc=`0x47909E08`, x0=`0x1FFA37818`, x1=`0x18`, x3=`0x1FFA37880`,
  x4=`0x1FFA37918`, x7=`0x478EC000`, sp=`0x478EAE20`, x30=`0x478FF2DC`;
- code bytes at PC: `23740bd5 63000191 210001f1 a8ffff54 600000ad 600001ad 80003ead 80003fad`
  (same instruction stream, `dc zva, x3` first);
- backtrace `0x47909E08 ← 0x478FF2DC ← 0x4790409C ← 0x478ED42C ← 0x478F469C ← 0x478F38F8`
  matches the xlt serial chain minus 0x43000.

## 4. Page-table walk at the fault (from the xlt dump)

TTBR0_EL1=`0x47FFF000`, TCR_EL1=`0x280803518` (T0SZ=25 => 40-bit VA, L0 start),
SCTLR_EL1=`0x30D0198D`:

| VA | walk | result |
| --- | --- | --- |
| `0x0000000000000000` | L0[0]→L1[0]→L2[0]→L3[0]=0 | **invalid, FSC 7** |
| `0x00000001FFFFE880` (x3) | L0[0]→L1[7]=`0x1C000070D` (1 GiB block) | PA `0x1FFFFE880`, valid |
| `0x00000001FFFFE818` (x0) | same block | valid |
| `0x000000004007FD80` | L1[1]→L2 block `0x4000070D` | valid |

So FAR=0 is exactly the address the engine used; the architecturally correct
x3 address is mapped and cannot raise FSC 7.

## 5. Root cause (engine)

Snapshot source `xlt/src/p2.cpp:2537-2548`:

```c
case Opcode::kDc:
case Opcode::kIc:
    if (insn.opcode == Opcode::kDc && (insn.raw & 0xffffffe0u) == 0xd50b7420u) {
        const uint64_t addr = read(0);      /* BUG: operand 0 is the SYS immediate */
        for (unsigned off = 0; off < 64; off += 8) {
            if (!write_data(addr + off, 8, 0)) { ... }
```

Capstone represents `dc zva, x3` as operand 0 = `ARM64_OP_SYS` (sys=206, DC ZVA)
and operand 1 = register x3. `decode.cpp` maps `ARM64_OP_SYS` to
`OperandKind::kImm` for `kDc`/`kIc`; therefore `read(0)` reads an immediate
operand as if it were a register, `read_reg()` returns 0, and the engine zeroes
VA 0 instead of `[x3]`. Under the firmware's page tables VA 0 is unmapped at L3,
producing `ESR 0x96000047 / FSC 7 / FAR 0` and the DxeCore exception handler's
assert.

## 6. Minimal fix target

At `xlt/src/p2.cpp:2543` (commit `3dc9442`), read the register operand instead
of operand 0, e.g.:

```c
const uint64_t addr = (insn.operand_count > 1 && is_reg(insn, 1)) ? read(1) : 0;
```

or scan for the first `kReg` operand. No other change is required for the
abort; the same instruction path is correct in TCG.

Note: the current working tree already contains an uncommitted fix of this
shape (`xlt/src/p2.cpp:2736-2745`: first `OperandKind::kReg` operand ->
`read(addr_index)`), which is why the worktree-built engine no longer faults on
the reproducer. The finding below is against commit `3dc9442` (the commit the
verifier was asked to check).

## 7. Minimal reproducer

`/home/lshan/xlt/t82/dczva/{start.S,main.c,link.ld,build.sh}` — bare-metal ELF
at `0x40080000`, MMU on (39-bit VA, L1 blocks, L2 table with VA 0 left unmapped
and PL011 mapped), touches GICD_CTLR once so the engine's P2 interpreter is
active, fills a 64-byte target at `0x40001000` with `0xAA`, sets x0 to a wild
value, then executes `dc zva, x3` with x3 = target. A sync vector prints
`dczva-fault` if the zero write faults.

ELF: `dczva.elf` 74,952 B sha256
`636114224686c66720c738461311e1ce0599684401498aa9f1ad8b1fd044481c`.

| engine | stdout | rc |
| --- | --- | --- |
| upstream TCG (`-M virt,gic-version=3 -accel tcg -net none`) | `dczva-start` / `target-zeroed=…1` / `dczva-ok` | 0 |
| `3dc9442` engine (`-M xlt -accel xlt`, and `xlt run`) | `dczva-start` / `dczva-fault` | 0 (handler) |

TCG zeroes the 64 bytes at `[x3]`; the `3dc9442` engine writes to unmapped VA 0
and takes the data abort — same signature as the DxeCore crash.

## 8. Reproduction commands

```sh
# TCG reference
qemu-system-aarch64 -M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 \
  -m 256M -net none -kernel dczva.elf -display none -serial stdio -monitor none -no-reboot

# engine under test (3dc9442 snapshot build)
qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 256M \
  -kernel dczva.elf -display none -serial stdio -monitor none -no-reboot

# What produced the crash (DEBUG firmware, 64M pflash pair)
qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=vars.fd \
  -display none -serial file:xlt.log -monitor none -no-reboot
```

## 9. Gates

- `python3 tools/provenance-check.py --root .`: clean (612 tracked files).
- `python3 tools/check-links.py`: 57 pre-existing problems / 408 references
  (same baseline; none from this report).
- `git show --check HEAD`: clean.
- No binaries or source files added; only this report is new.

## 10. Artifacts

- `/home/lshan/xlt/t82/dump.bin` (8 MiB @ 0x47800000), `dczva/` (reproducer + logs),
  `tcg.out`, `xltq4.out`, `xltcli.out`, `p2fault` logs.
- `/home/lshan/xlt/t79/` (TCG reference 26,403 B / marker ladder).
