# xlt M2/P2 — first-divergence report (EDK2 boot under `-M xlt`)

Status: **first divergence found and reproduced**. Verified on HEAD `714adcd`
("feat(xlt): add P2.4 machine devices and boot scaffolding") plus the uncommitted
`xlt/src/decode.cpp` / `xlt/src/p2.cpp` edits that produced the tested binary. Report only:
no engine, patch, fixture or machine source was modified.
## 1. Environment
| Item | Value |
| --- | --- |
| xlt engine | `xlt/build/xlt`, sha256 `03e3f9740f55a1fd68ff0f639fc2c397d8ff4c243ed60c833eac4ef3978a3583`, built 03:18:44 |
| `-M xlt` QEMU | `qemu-8.2.2-xlt-build/qemu-system-aarch64` (under /home/lshan/xlt), sha256 `51cd53fe1442dd26475eba3f97f4e534fa64df13a63510c52b5885bb1f176a73`, built 03:19:18 |
| TCG QEMU | `qemu-8.2.2-build/qemu-system-aarch64` (pristine 8.2.2), sha256 `efe5cd1f05838bb96534eb08d76a1ac87f5e7d5eef17c155364f51e68a3f84fe` |
| Firmware / DTB | efi64.fd `d37119b2c1173ecdc88d09c00848842fdf575899403b7549a5b51f06766c20d6`; vars `4e51be77286d4b6a7c315d71d853b1a4e0c089333d3a4099fcfb588e6945891a`; /tmp/xlt.dtb (5,015 B) `dd965619f61fa16fbbd7565aa2304a1881fcd21f41378809c7b18b33a0ff3f98` |
## 2. Reproduction
```
timeout 120 qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 12G \
  -drive if=pflash,format=raw,readonly=on,file=efi64.fd \
  -drive if=pflash,format=raw,file=vars.fd \
  -display none -serial file:serial.log -monitor none -no-reboot
```

Serial tail: `UEFI firmware (version 2024.02-2ubuntu0.10 ...)` then
`Synchronous Exception at 0x167F4`. Older builds died at `0xD624`; the
`0x2154 unsupported instruction 53181c00` decoder gap was fixed by code first.
The same pflash pair plus the DTB under `-M virt,gic-version=3 -accel tcg`
boots to `UEFI Interactive Shell v2.2` / `Shell>`, so the machine inputs are fine.
## 3. Tracing method
* **TCG**: host gdb lacks an aarch64 target, so a minimal GDB-RSP client
  (`-S -gdb tcp:127.0.0.1:PORT`) breaks at a start PC, reads `g` (x0..x30, sp,
  pc, cpsr) and `m<pc>,4` for the raw instruction, single-steps with `s`, and
  writes JSONL. `-singlestep -d cpu` (~90 MB/s, 15.1M lines in 10 s) was too
  large for a full boot, so traces are windows.
* **xlt**: `XLT_TRACE=1 XLT_TRACE_LIMIT=200000000 XLT_TRACE_START=<pc>
  XLT_TRACE_END=<pc>` prints `XLTTRACE pc=... insn=... x0=... x30=... sp=...
  pstate=...` from `xlt/src/p2.cpp:1403-1416`; tracing starts only once the P2
  engine is enabled (SCTLR.M or GIC), i.e. after the MMU is on.
* A trace-diff script compares the two in execution order on `pc` + `x0..x30`
  (sp/pstate excluded: the gdb `g` packet layout for those differs by build).

Matched windows: TCG from `0x5284` (300 rows) vs xlt window `0x5000-0x5400`
(64 rows). The xlt `0x16000-0x17000` window (251,632 instructions) ends at the
crash; TCG never executes `0x16000` in 90 s, so that window is downstream.
## 4. First divergence
```
state divergence at idx 5, pc=0x51d8
  x0: xlt=0x0 tcg=0x1100000011110012
last matching context:
  idx 2 pc=0x5168 insn=aa1e03e1
  idx 3 pc=0x516c insn=9400001a  bl
  idx 4 pc=0x51d4 insn=d5380400  mrs x0, id_aa64pfr0_el1
```

At idx 4 all 31 general registers are identical to TCG, and the instruction is
`MRS x0, ID_AA64PFR0_EL1` (`0xD5380400`; Capstone confirms
`mrs x0, id_aa64pfr0_el1`). TCG leaves `x0 = 0x1100000011110012` (cortex-a76
with `-M virt,gic-version=3`); xlt leaves `0`. At idx 5 (`0x51d8`, `ret`) only
`x0` differs. All earlier traced PCs (`0x5284 isb`, `0x5288 b`, `0x5168`,
`0x516c bl`, `0x51d4`) match on pc and all general registers.
## 5. Root cause: ID-register reads fall through to zero
`sysreg_read()` in `xlt/src/p2.cpp` (switch around line 1080) handles
`0xC038/0xC039/0xC03A` (ID_AA64MMFR0/1/2) but has no case for the
ID_AA64PFR* / ID_AA64ISAR* keys; the default returns 0. Keys:

* `ID_AA64PFR0_EL1` = S3_0_C0_C4_0 = `0xC020` (the instruction at `0x51D4`)
* `ID_AA64ISAR0_EL1` = S3_0_C0_C6_0 = `0xC030`
* also absent: `PFR1 0xC021`, `ISAR1 0xC031`, `DFR0 0xC028`

EDK2's capability probe (GIC/EL/FP/SIMD/crypto bits) therefore sees an all-zero
ID space and takes a different path. The later `0x167F4` exception is
downstream of that decision; it is not yet proven to disappear after a fix.
## 6. Minimal reproducer
The scratch reproducer reuses the P2.1 MMU fixture and adds two reads after the
MMU is enabled. `repro.elf`: 79,440 B, sha256
`2dfc1a2e96cb659281461e16ad2ea3a8b14e8ea2df26a6eb1dc7fa97340345f4`, entry `0x40080000`.

```
clang --target=aarch64-unknown-elf -O2 -ffreestanding -nostdlib -fno-pic \
  -fno-stack-protector -mgeneral-regs-only -mno-outline-atomics \
  -fno-asynchronous-unwind-tables -fuse-ld=lld \
  -Wl,-T,link.ld -Wl,--build-id=none start.S mmu.c -o repro.elf
```

```
# TCG: -M virt,gic-version=3 -accel tcg -cpu cortex-a76 -smp 1 -m 256M -kernel repro.elf
pfr0: 0x1100000011110012
isar0: 0x0000100010211120
# xlt: -M xlt -accel xlt (same args)  or  xlt/build/xlt run repro.elf
pfr0: 0x0000000000000000
isar0: 0x0000000000000000
```

Both engines reach `xlt-p2.1-ok` / `repro-done` (rc 0); the divergence is the
two zero reads. Under plain `-M virt` (GICv2) TCG reports
`pfr0 = 0x1100000010110012`; the difference is the GIC field, so the engine
should report the value matching the GIC the machine models (`0x...1111...`
for the GICv3 virt baseline).
## 7. Impact and fix direction
1. Add `ID_AA64PFR0_EL1` (`0xC020`) = `0x1100000011110012` (GICv3 baseline;
   choose the GIC field to match the modeled machine) and
   `ID_AA64ISAR0_EL1` (`0xC030`) = `0x0000100010211120`.
2. Audit the other ID registers EDK2 reads (`PFR1`, `ISAR1`, `DFR0`) and make
   unknown ID reads explicit instead of silently zero.
3. Add an engine test that reads PFR0/ISAR0 after MMU enable and asserts the
   cortex-a76 values; the reproducer is a ready-made check.
## 8. Limitations and artifacts
* TCG traces are gdb-single-step windows, not a full-boot trace. The divergence
  is proven inside the window where both engines first share a state (`0x5284`
  onward); the pre-MMU JIT prefix is untraced, but its state at the first
  traced PC matches TCG exactly. The chain from `x0 = 0` to the `0x167F4`
  exception is inferred, not yet re-measured after an engine fix.
* Scratch tree at /home/lshan/xlt/p2-divergence (outside the repo, not
  committed): gdbstub single-step client, trace-diff script, reproducer
  sources/ELF and captured outputs, TCG JSONL windows, xlt window logs (the
  0x16000 window gzipped), `diff-summary.txt`. Raw data in /tmp/t50.
