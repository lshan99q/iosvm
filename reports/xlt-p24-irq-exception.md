# P2.4 IRQ/ERET exception-path report (t102)

## Verdict

**Partial / failed boot gate, with two confirmed fixes and exact EL0/EL1 oracle parity.**

The EL1→EL1 IRQ path is correct, and the EL0 `svc #0x11` / IRQ path now matches TCG
byte-for-byte.  The DEBUG AAVMF firmware still stops at `ArmTimerDxe.efi` with
`ASSERT [DxeCore] .../Dxe/Hand/Handle.c(112): CR has Bad Signature` (10,406 B serial);
it does not reach Bds/XNULOADER.  This is not the GIC reset/group issue and not an
IRQ-entry/ERET issue on the EL1 path.

## Confirmed fixes

1. **EL0 SVC decode.** Capstone 4.0.2 fails to decode the t103 EL0 fixture's
   `svc #0x11` word `0xd4000220` (its low exception-generation bits are zero).
   `xlt/src/decode.cpp` now recognises the exception-generation class
   `(word & 0xffe00000) == 0xd4000000` (and the normal SVC/HVC/SMC encodings)
   before Capstone, producing `kSvc/kHvc/kSmc` with the 16-bit immediate.
   Without this, EL0 died with `unsupported P2 instruction d4000220`.
2. **IRQ entry / ERET SP semantics.**
   - `take_irq` saves the active SP bank for EL1 (shadow bank sync).
   - EL1→EL1 IRQ does **not** switch SP; handler runs on SP_EL1.
   - EL0→EL1 IRQ switches to SP_EL1; SP_EL0 is preserved.
   - `eret` restores PSTATE/NZCV and PC; it does not overwrite the handler SP.
   - `write_reg` keeps SP_EL0/SP_EL1 shadows in sync for `mov sp,xN`.
   - `gic_highest_pending` skips active INTIDs.
   - `XLT_EXCLOG` prints IRQ intid/EL/ELR/SPSR/PSTATE/SP banks/x30 and ERET target.

## Oracle evidence

TCG command for both fixtures:

```
qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 256M \
  -accel tcg -kernel <fixture>.elf -display none -serial stdio -monitor none -no-reboot
```

| fixture | xlt stdout sha256 | TCG stdout sha256 | result |
|---|---|---|---|
| `t103/el0/irqel0.elf` | `87f0569bf3edfa70d409f1396e0d8718ea1f93c783f862e64a2eabbf10dc5b22` | same | exact, rc0 |
| `t103/el1/irqel1.elf` | `b15834aed9956911b550e8eaec2d7ac7265e1db7f0522958aa1ea6aaf4e0efe1` | same | exact, rc0 |

EL0 output includes `count=3`, `canary_ok=1`, `bad_mode=0`, `sp_el0=0x40201000`,
`sp_ok=1`, and SPSR `0x340` for all three records.

## Verification

- `make -C xlt test`: PASS 5/5 — decode 654, exclusive 36, p2_idregs 66,
  p2_irq 35, vector smoke.
- `xlt/qemu/p2/run.sh --engine xlt --only p1`: PASS.
- `... --only p2`: PASS — 259/19/419/316/26 B exact.
- Distro AAVMF 60 s: 78 B banner, unchanged.
- DEBUG AAVMF 2 GiB: 10,406 B serial, last lines:
  `Loading driver at 0x000BFD2A000 ... ArmTimerDxe.efi`
  `ASSERT [DxeCore] .../Hand/Handle.c(112): CR has Bad Signature`.
- `XLT_TIMER=1` produced no `P2TIMER` writes before the assert; `XLT_EXCLOG=1`
  produced no IRQ/ERET lines before the assert.  The assert therefore precedes
  the first timer IRQ in this run.

## Remaining question

The `Handle.c(112)` bad-signature assert occurs while DxeCore is loading
`ArmTimerDxe.efi`, before timer programming/IRQ delivery.  Earlier runs with the
same GIC model but different exception experiments showed a nested/repeating IRQ
pattern (`0x4794cc3c..4c`, nested `0xbfd34f18`) and later `STACK FAULT: Buffer
Overflow`; those logs are in `/tmp/t102b/err.log`.  The next investigation should
compare the ArmTimerDxe load path / DxeCore handle list state against TCG, and
audit P2 instructions used by the driver image loader (vector/scalar stores,
unaligned accesses, or a memory-write bug) rather than changing the already
verified EL1 IRQ/ERET path.

## Worktree

Uncommitted: `xlt/src/p2.cpp` (GIC/CNTPCT/DC alignment/IRQ-ERET/EXCLOG/XLT_TIMER),
`xlt/src/decode.cpp` (SVC/HVC/SMC fallback), tests from the GIC work.  HEAD remains
`1b4d96a`; no commit.
