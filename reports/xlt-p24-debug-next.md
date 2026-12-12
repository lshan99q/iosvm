# P2.4 DEBUG firmware progress after t74

Date: 2026-12-05. Author: code. Status: partial milestone, no commit.

## Headline

DEBUG AAVMF now gets past DxeIpl and reaches DxeCore (1,860 -> 5,858 serial
bytes), but DxeCore then takes a synchronous data abort at
`0x000000004794CE08` (third-level translation fault, `FAR=0`). This is past
the original `dup v0.16b, w2` blocker, which is now implemented and exercised.

Normal distro AAVMF still prints the 78-byte banner only.

## What changed

* `dup` for `vD, GPR` broadcasts: 8b/16b, 4h/8h, 2s/4s, 1d/2d.  The decoder
  stores the arrangement in `Operand::vas`; the JIT and P2 interpreter splat
  the GPR value into the vector register.
* `mov <GPR>, vN.d[0]` and `mov <GPR>, vN.s[0]` (`Opcode::kVecMov`) read lane 0
  of a vector into a GPR.  Non-zero lane indices trap.
* `movi vD.8b|16b, #imm` (`Opcode::kVecMovi`) broadcasts the 8-bit immediate.
  Other MOVI arrangements trap.
* Unimplemented FP/SIMD still takes the explicit unsupported path; no new
  silent NOP was added for vector instructions.
* `xlt/qemu/build-xlt.sh` now compiles `exclusive.cpp` (t75 F1), and
  `xlt/qemu/p2/run.sh` passes `-net none` to the TCG reference (t75 F3).
* `xlt/src/libxlt.cpp` was clang-formatted (t75 F4).

## Verification

Command: `make -C xlt test`

```
decode_test: 633 checks passed
exclusive_test: 36 checks passed
p2_idregs_test: 66 checks passed
p2_irq_test: 35 checks passed
vector_engine_test: q load/store smoke passed
xlt tests: pass (5 test binary(ies))
```

P2 runner: `bash xlt/qemu/p2/run.sh --engine xlt --only p2` -> PASS,
259/19/419/316/26-byte oracles identical to TCG.

P1 runner: `bash xlt/qemu/p1/run.sh` -> PASS.

From-scratch `xlt/qemu/build-xlt.sh` against a temporary pristine QEMU 8.2.2
copy (`QEMU_WORK_DIR=/tmp/t74/qemu-work`) completed; the resulting QEMU passed
the P1 and P2 runners.  This confirms the missing `exclusive.cpp` link failure
is fixed.

Distro firmware (60 s timeout, fresh vars): 78 bytes, last line
`UEFI firmware (version 2024.02-2ubuntu0.10 built at 15:40:28 on Sep 23 2026)`,
QEMU rc 124 (timeout).

DEBUG firmware command (fresh vars):

```
qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G \
  -drive if=pflash,format=raw,unit=0,file=.../QEMU_EFI_64M.fd,readonly=on \
  -drive if=pflash,format=raw,unit=1,file=/tmp/t74/vars-debug4.fd \
  -drive file=fat:rw:/tmp/xltboot/esp,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0 \
  -device loader,file=/tmp/xltboot/payload.bin,addr=0xF0000000,force-raw=on \
  -display none -serial file:/tmp/t74/serial-debug4.log -monitor none -no-reboot
```

Result: 5,858 serial bytes.  Key lines:

```
Loading DXE CORE at 0x0004792E000 EntryPoint=0x000479368F8
Synchronous Exception at 0x000000004794CE08
...
ESR 0x96000047          FAR 0x0000000000000000
ESR : EC 0x25  IL 0x1  ISS 0x00000047
ASSERT [DxeCore] .../DefaultExceptionHandler.c(343): ((BOOLEAN)(0==1))
```

The fault is a data abort, EC 0x25 (same-EL data abort), ISS 0x47 (write,
translation fault level 3), at PC `0x4794CE08`, within DxeCore's
`CoreProcessFvImageFile` range (map offset around `0x1de08`).  It is no longer
an unsupported-instruction stop.

## Remaining blockers

1. Data abort at `0x4794CE08` (`FAR=0`) during DxeCore FV-image processing.
   The immediate next step is to trace the raw instruction at that PC and
   compare register/memory state with the TCG reference.  The DxeIpl hot byte
   copy loop is still a performance wall: reaching DxeCore takes about 4-5
   minutes on this host at P2's ~0.76 MIPS.
2. Distro firmware remains banner-only; its old 5.5-minute null-deref window
   has not been reached in 60 s, so this is not evidence that it is fixed.
3. The DEBUG ladder has reached "Loading DXE CORE"; it has not reached
   HOBLIST / BdsDxe / Shell / XNULOADER.

## Files touched (uncommitted)

`xlt/src/xlt_insn.h`, `xlt/src/decode.cpp`, `xlt/src/lift.cpp`,
`xlt/src/p2.cpp`, `xlt/tests/decode_test.cpp`, `xlt/src/libxlt.cpp`,
`xlt/qemu/build-xlt.sh`, `xlt/qemu/p2/run.sh`, this report.

t74 itself made no commit. The focused vector slice was later committed by t80
as `3dc94422f379bcdce61a5c30de886d3d5d4b7b56` (`feat(xlt): add vector dup,
extract and movi support`); this report remains unstaged for the docs batch.
