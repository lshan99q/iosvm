# P2 callback gating: why the module notify callback never runs under `-M xlt`

Commit: `cd80f07` (docs(xlt): record P2 0x479219D4 callback diagnosis) \
Builds: `xlt/build/xlt` 20:18, `/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64` 20:19 \
Scratch: `/tmp/t63/` (no repo changes besides this report)

## 1. Verdict (premise corrected)

The t63 premise ("xlt never reaches the dispatcher") is **stale**: the `winE`/`winF`
traces from t62 show xlt does execute the module's registration block and dispatcher,
and the body trace below shows it creates and signals all 15 events correctly.

The real gate is the **generic event-notify dispatch**:

| | TCG | xlt |
|---|---|---|
| dispatcher 0x478e7608 (xlt 0x4792a608) | 17 hits | 17 hits |
| CreateEventEx 0x478e75fc (xlt 0x4792a5fc) | 68 hits | 68 hits |
| protocol-notify callback 0x478e52ec (xlt 0x479282ec) | 8 hits | **0 hits** |
| notify dispatcher 0x478dfa7c `blr x2` (xlt 0x47922a7c) | **539 hits** | **2 hits** |
| interface store [node+8] = 0x1ffe06088 | written | **never written** |
| firmware global [0x478ee930] at the fault | 0x1ffd444c0 | **0** |

xlt dispatches exactly the first two notify events (same targets as TCG:
0x478dbab0, 0x478e7f60) and then stops dispatching. The protocol-notify event that
carries callback 0x478e52ec is created and signalled (15 times) but never dispatched,
so the callback never stores the located protocol interface. The firmware then takes
its normal fallback path at 0x478de8a8 (the `cbz w20` branch) and dereferences the
still-null pointer at module+0x1b930, faulting at module+0xb9d4.

The faulting instruction `f9400001 ldr x1,[x0]` (x0=0) and the exception delivery
(ec=0x25, far=0, ELR=PC) are correct; the fault site is a downstream symptom.

## 2. TCG evidence

* Breakpoints (gdbstub, `-M virt,gic-version=3 -accel tcg`, `/tmp/t61/xlt.dtb`):
  0x478e7620 = 17, 0x478e75fc = 68, 0x478e5330 = 8; notify dispatcher 0x478dfa7c = 539.
  First `blr x2` targets: 0x478dbab0, 0x478e7f60, 0x478dec28; callback 0x478e52ec is
  among the 8 callback invocations (call return 0x478dfa80, no IRQ frame).
* Disassembly (`/tmp/t63/tcg-disasm.txt`): dispatcher 0x478e7608 walks the node array
  at x19 (stride 0x28), creates an event (`w0=0x200, x1=8, x2=callback, x3=node,
  x4=node+0x10`) via 0x478e75fc, then releases/signals (0x478d5648). Callback
  0x478e52ec does `LocateProtocol(node->[0], node->[0x18], &iface)`, sets node+0x20=1,
  `ldr x0,[x19,#8]; str x1,[x0]` (the missing store), and notifies GUID 0x478ec100.
* Module init path: 0x478de7d0/0x478de7dc call the dispatcher; 0x478de8a4 calls
  0x478e7b70 (CoreSignalEvent-like: creates a 0x200/0x10 event with callback
  0x478dec28, then walks the notify list); 0x478de8a8 `cbz w20, 0x478de9c4`.
  `w20 = ands(w0,0xff)` after `bl 0x478df86c`, and 0x478df86c is literally
  `mov w0,#0; ret` — so **both engines take the fallback**, and the fallback is only
  safe when the interface pointer has already been stored by the notify callback.
* Node state at the fault (TCG 0x478ecee8 vs xlt 0x4792fee8): fields differ only at
  +0x20 (notified flag): TCG 1, xlt 0. Interface storage: TCG [0x478ed780] =
  0x1ffe06088/0x1ffe060a0/0x200/1; xlt all zero except +0x10=0x200.

## 3. xlt evidence

* `winE` (0x47921700-0x47921a00, LIMIT=2e9): 144 lines; registration `bl` at
  0x47921744 with x0=0x200, x1=8, x2=0x4791ba58 (matches TCG+0x43000); signal at
  0x47921758; notify callers 0x479217d0/0x479217dc.
* `winF` (0x4792a5f0-0x4792a610, LIMIT=2e9): 61 lines; helper 0x4792a5fc 19x,
  dispatcher 0x4792a608 2x.
* Body window 0x4792a610-0x4792a700 (run ends in the same 0x479219D4 fault):
  0x4792a620 loop head 17x (same as TCG), 15x CreateEventEx with x2=0x479282ec,
  x0=0 (success) after the call, 15x signal with x0=event handle, 2x ret.
* Notify window 0x47922a40-0x47922ab0: 2 dispatches only, x2 = 0x4791eab0 and
  0x4792af60 (the same first two targets as TCG); the callback is not among them.
* Callback window 0x479282e0-0x47928340: entry 0x479282ec never executes; only the
  tail of the preceding list-walk loop (0x479282e4 `ldr x21,[x21]`,
  0x479282e8 `b 0x47928254`) appears, 94x over the boot.

## 4. Gating analysis

* DAIF/timer is **not** the gate: both engines run PSTATE 0x3c5, the notify chain is a
  pure software path (TCG callback return 0x478dfa80, chain 0x478dab54 etc.), and no
  IRQ frame appears in the callback backtrace.
* The gate is the firmware's event-notify machinery: TCG dispatches the module's
  protocol-notify event (one of 539), xlt dispatches only 2 early events and never
  the ones created by the registration dispatcher. The first divergence is therefore
  inside the signal path after 0x479218a4 -> 0x47926b70 (CoreSignalEvent) or its
  reentrancy/notify loop; the `w20` test is identical on both sides and cannot explain
  the missing interface.
* Candidate next probes: the guest reentrancy flag read by 0x478e7bc0
  (`ldrb w0,[0x478ed9f8]`, xlt 0x479089f8), the lock/list walk at 0x478e7c18-0x478e7d78,
  and the 0x478dfa7c dispatch loop condition — one of these branches must differ
  inside xlt. This is the single-branch target for the next engine instrumentation.

## 5. Reproduction

```
cd /tmp/t63/notify
timeout 620 env XLT_P2_FAULT=1 XLT_TRACE=1 XLT_TRACE_LIMIT=2000000000 \
  XLT_TRACE_START=0x47922a40 XLT_TRACE_END=0x47922ab0 \
  /home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64 \
  -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/AAVMF/AAVMF_CODE.fd \
  -drive if=pflash,format=raw,file=vars.fd \
  -drive file=fat:rw:/tmp/t61/canon/esp,if=none,id=esp0 -device virtio-blk-device,drive=esp0 \
  -device loader,file=/tmp/t61/canon/payload.bin,addr=0xF0000000,force-raw=on \
  -display none -serial file:serial.log -monitor none -no-reboot
```
The same recipe with `XLT_TRACE_START/END = 0x479282e0/0x47928340` shows the callback
never entering; TCG side via `-M virt,gic-version=3 -accel tcg -dtb /tmp/t61/xlt.dtb`
and the gdbstub client `/tmp/t63/tcgbp.py`.

## 6. Minimal fix target

Not the faulting load and not the copy: the engine must stop losing the event-notify
dispatch that invokes callback 0x478e52ec. The first divergent guest branch is inside
the signal/notify path described in section 4; trace that window on both engines and
compare, then fix the engine's handling of that branch (likely a mis-lifted
condition/load sequence, not an unsupported opcode). Exception delivery and the P2
page walk are exonerated.
