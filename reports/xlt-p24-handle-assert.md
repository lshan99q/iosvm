# P2.4 ArmTimerDxe handle/protocol-database corruption: first-divergence trace

Status: **failed / root cause not fixed**. No commit.

## Environment

- xlt HEAD: `274136f` (t106).
- QEMU tree: `/home/lshan/xlt/qemu-8.2.2-xlt`; build:
  `/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64`.
- Firmware: `/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd`;
  fresh `QEMU_VARS_64M.fd`; ESP `/home/lshan/xlt/t95/esp`.
- Command shape:
  `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 2G|12G`
  plus pflash code/vars, virtio-blk ESP, loader at `0xF0000000`,
  `-display none -serial file:... -monitor none -no-reboot`.

## 1. The t98 offset-9448 difference is not semantic

t98 reported a difference at serial offset 9,448 after
`remove-symbol-file ... QemuRamfbDxe.dll`. Both xlt 12G and TCG 12G print
the same truncated symbol address:

```
xlt 12G: ... QemuRamfbDxe.dll 0x3FD3F000
TCG 12G: ... QemuRamfbDxe.dll 0x3FD3F000
TCG 2G : ... QemuRamfbDxe.dll 0xBFD3F000
```

The truncation is a 32-bit debug-print formatting artifact present in
both 12G engines. Comparing xlt 12G against TCG 2G made it look like an
xlt divergence. The first true serial difference is later, at the
ArmTimerDxe/DisplayEngine transition.

## 2. xlt 12G failure at ArmTimerDxe

xlt 12G DEBUG serial is 10,550 B. It ends:

```
add-symbol-file .../ArmTimerDxe.dll 0x33FD2B000
Loading driver at 0x0033FD2A000 EntryPoint=0x0033FD2C5B4 ArmTimerDxe.efi
remove-symbol-file ¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯¯ (0xAF fill)
ASSERT [DxeCore] .../Hand/Handle.c(72): CR has Bad Signature
```

TCG 12G (26,628 B) loads DisplayEngine immediately after ArmTimer and
continues to Shell/XNULOADER. The `0xAF` fill is the EDK2 debug
freed-pool fill; the symbol-loader path string has been freed/poisoned.
No `DisplayEngine` load appears in the failing xlt run.

## 3. xlt 2G is nondeterministic after ArmTimerDxe

An xlt 2G run with a protocol-list walk and a stop at `CpuDeadLoop`
(`0x4793B248`) instead reached:

```
Loading driver at 0x000BFD13000 EntryPoint=0x000BFD14A6C DisplayEngine.efi
STACK FAULT: Buffer Overflow at 0xBFD1F60C.
```

No assert and no `P2PDB` stop occurred. Another 2G run stopped at the
assert path. This is memory/stack corruption whose visible failure
depends on timing, not a clean single-instruction divergence.

## 4. Assert-path state (`/tmp/t104z/err.log`)

```
P2STOP pc=4793b248 pstate=205 sp=4792d920 elr=4794ac98 spsr=205
x0=0x09000000 x1=0xa x2=0x66 x20=0x47956498 x21=0xbfa2dd98
x24=0x6c646e68 ('hndl') x30=0x4792f3d0
```

`mProtocolDatabase` at xlt `0x47956380`:

```
Flink = 0xbfa37020
Blink = 0xbf2abd20
```

TCG 12G `mProtocolDatabase` at `0x47913380`:

```
Flink = 0x33fa37020
Blink = 0x33f2578a0
```

The low 32 bits of Flink match. TCG node at `Flink - 8`
(`0x33fa37018`) has `Signature = 0x65747270`, Flink `0x33fa37ea0`,
Blink `0x47913380`. The xlt node at `0xbfa37018` was not captured before
the run exited.

A `XLT_WATCH_RANGE` over the static protocol head
(`0x47956380-0x47956580`) recorded only early zeroing from pc `0x11130`;
no later writer to the head was seen. The corrupt object is therefore
likely in the protocol/pool nodes, not the static head.

## 5. Why this is not yet fixed

- The `remove-symbol-file` + `0xAF` path shows a freed pool object being
  used by the image/debug path after ArmTimerDxe.
- The xlt 2G run can proceed to DisplayEngine and then take a stack
  overflow, so the corruption is not deterministic at the same PC.
- No writer to the protocol-database head was captured; the first
  corrupt node (or the stack overwrite) was not isolated.
- Candidate sources still open: ArmTimer q stores/relocations, image-load
  buffer lifetime, DisplayEngine load, or a P2 write-width/stack-bank
  mismatch.

## 6. Follow-up experiments

1. Capture the xlt node at `0xbfa37018` and walk `Flink` until the first
   bad `0x65747270` signature; compare relative node offsets with TCG.
2. Watch the pool region (`0xbfa00000-0xbfc00000`) with a filtered
   signature/4-byte write logger, not a full write log.
3. Trace ArmTimer q stores at `0xBFD2C22C..0xBFD2C25C` and DAIF
   `0xBFD2CEE0..0xBFD2CF08` with their base/SP and writeback.
4. Run the same 12G xlt boot with DisplayEngine disabled/different
   driver ordering to separate load-path from start-path corruption.

## 7. Conclusion

The t98 offset-9448 "0xAF" difference was a red herring caused by
comparing a 12G xlt log with a 2G TCG log; both 12G engines print the
same 32-bit-truncated symbol address. The real failure is a post-
ArmTimerDxe pool/stack corruption that manifests as
`Hand/Handle.c(72) CR has Bad Signature` (xlt 12G and one 2G run) or a
`STACK FAULT` after DisplayEngine (another 2G run). Root cause remains
unresolved; no commit.
