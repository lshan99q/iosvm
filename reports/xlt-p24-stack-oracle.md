# xlt P2.4 `STACK FAULT: Buffer Overflow at 0x4796E08C` — TCG reference (t120)

Task: t120 (attempt 3fef58ae-cae3-4936-81a3-e799f98011e8), 2026-12-05.
Scope: scratch-only (`/home/lshan/xlt/t120/`), no engine/QEMU source changes.
Firmware: minimal DEBUG ArmVirtQemu (t112 M0), `/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd`
sha256 `39143b63e52bf91ba2d9ad1235b4c61ac678d911468de3cc76b897ab513bd725`, vars
`/home/lshan/xlt/edk2-minimal/QEMU_VARS_64M.fd`. xlt run reference:
`/tmp/t116b/serial.log` (9,868 B, sha256 `51252d6231d8748b94798f0ef42553670f47c37386e9625a8cc2449b575b6075`).

## 1. The xlt milestone

| offset | line |
|---|---|
| 1,800 | DxeCore entry / `Loading DXE CORE at 0x4795E000 EntryPoint=0x479668F8` |
| 9,806 | `Loading driver at 0x000BFD2A000 EntryPoint=0x000BFD2C5B4 ArmTimerDxe.efi` |
| **9,823** | **`STACK FAULT: Buffer Overflow at 0x4796E08C.`** |

xlt DxeCore runtime base is `0x4795E000`; `add-symbol-file .../DxeCore.dll 0x4795F000` prints
the text-section address (loaded+0x1000). `EntryPoint=0x479668F8` confirms the mapping
`runtime = loaded + VMA` (`_ModuleEntryPoint` VMA `0x88F8` in the booted DxeCore build).
The fault is the **first timer-IRQ / ArmTimerDxe-init pool activity** after the driver load
(17 bytes of serial after the load line).

## 2. Symbolisation: it is CoreFreePoolI's stack canary, not GetGuardedMemoryBits

`0x4796E08C − 0x4795E000 = 0x1008C`. Booted DxeCore (built 2026-12-05 07:11, the same
build tree as the `.dll`/`.map` used by the firmware, `.../DEBUG/DxeCore.dll` sha256
`1522dd6118b39b361889e7062f0878885367cb5b4e8f69ddb4a96635b5e745c6`):

| VMA | symbol / code |
|---|---|
| `0xFFE4` | `CoreFreePoolI` entry |
| `0x10030`–`0x1004C` | pool-head signature check (`'phd0'`/`'phd0'` from `mov w1,#0x6870; movk #0x3064`) |
| `0x10068`–`0x10084` | stack canary check: `ldr x3,[sp,#0x18]`; `ldr x2,[__stack_chk_guard]`; `subs x3,x3,x2`; `b.eq 0x103B8` |
| **`0x10088`** | **`bl __stack_chk_fail`** (VMA `0x2A28`) |
| **`0x1008C`** | **return address after `bl` = what `RETURN_ADDRESS(0)` prints** |
| `0x103D4` | next function `CoreInternalFreePool` |
| `0xEF68` | `GetGuardedMemoryBits` (only from HeapGuard paths) |

So `0x4796E08C` is **`CoreFreePoolI+0xA8`**, i.e. the compiler-inserted stack-canary failure
return site; it is *not* a `GetGuardedMemoryBits` address. (The `edk2-debug/DxeCore.map`
reports `GetGuardedMemoryBits` at `0xEFA0`, but that map is from a **different DxeCore build**
(2026-12-04 22:01, sha256 `056dd252…`); its layout is +0x38 relative to the booted image, so it
should not be used to symbolise this fault. `__stack_chk_guard` is `0x0AFF` in
`MdePkg/Library/BaseStackCheckLib/BaseStackCheckGcc.c` and sits at VMA `0x29590`.)

## 3. TCG same phase (M0, 2G, `-M virt,gic-version=3`)

Command family (scratch script `tcg_stack_ref2.py`):

```
qemu-system-aarch64 -M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 -smp 1 -m 2G \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-minimal/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=/home/lshan/xlt/t120/vars-tcg2.fd \
  -display none -serial file:/home/lshan/xlt/t120/serial-tcg-phase.log \
  -monitor none -S -gdb tcp:127.0.0.1:12619 -no-reboot
```

TCG DxeCore base for this firmware/memory size: loaded `0x4785F000`, `add-symbol-file
0x47860000`, `EntryPoint=0x478678F8` (same VMA 0x88F8). Phase stop at serial 11,128 B
(`ArmTimerDxe.efi` at 9,806); `BdsDxe.efi` follows at 13,026.

Breakpoints at the booted-build offsets (+loaded `0x4785F000`):

| breakpoint | address | hits in phase window |
|---|---|---|
| `CoreFreePoolI` entry | `0x4786EFE4` | 20 |
| canary check `0x10074` | `0x4786F074` | 40 (all pass) |
| `__stack_chk_fail` | `0x47861A28` | **0** |
| `GetGuardedMemoryBits` | `0x4786DF68` | **0** |
| `IsGuardPage` | `0x4786E75C` | **0** |

At every `CoreFreePoolI` epilogue in the same phase the canary matched:

| field | value |
|---|---|
| `[sp+0x18]` canary slot | `0x0AFF` (2815) — all 40 samples |
| `__stack_chk_guard` (`0x4785F000+0x29590`) | `0x0AFF` (2815) |
| PSTATE at canary check | `0x80000205` = EL1h, **SPSel=1 (SP_EL1)**, D set, I clear |
| PSTATE at `CoreFreePoolI` entry | `0x20000205` (same EL1h/SPSel=1) |
| SP range | `0x4785E790`–`0x4785ECC0` (stack just below the DxeCore image `0x4785F000`) |
| result | every check passed; no `STACK FAULT` |

The gdbstub register packet for AArch64 does not expose SP_EL0 separately (only current
SP), so SP_EL0 could not be read directly; however SPSel=1 throughout means the sampled
SP is SP_EL1, and no EL1t (`PSTATE.M=0b0100`) exception context was observed in these hits.
The xlt engine logs from t114 likewise show IRQs taken with `sp=0x4795dd20` inside the
stack just below xlt's DxeCore image (`0x4795E000`).

## 4. Heap guard is disabled in this firmware

* `PcdHeapGuardPropertyMask` default is `0x0` (`MdeModulePkg/MdeModulePkg.dec:1107`);
  `ArmVirtQemu.dsc`/`.fdf` do not override it.
* `MdeModulePkg/Core/Dxe/Mem/Pool.c:717-719`: `IsGuarded = IsPoolTypeToGuard(Head->Type) &&
  IsMemoryGuarded(...)`; `IsPoolTypeToGuard` returns FALSE when the PCD mask is 0
  (`HeapGuard.c:600`), so `IsMemoryGuarded`/`IsGuardPage`/`GetGuardedMemoryBits` are not
  reached on the free path.
* `MdeModulePkg/Core/Dxe/Misc/MemoryProtection.c:1258-1268`: the only other `IsGuardPage`
  call site is wrapped in `if (IsHeapGuardEnabled (GUARD_HEAP_TYPE_PAGE|GUARD_HEAP_TYPE_POOL))`,
  which is likewise false when the PCD mask is 0.
* The runtime probe confirms it: zero `GetGuardedMemoryBits` and zero `IsGuardPage` hits in
  8 s of post-phase execution (39 hits: 20 `CoreFreePoolI` + 19 canary checks).

Consequence: the xlt `STACK FAULT` cannot be attributed to a `GetGuardedMemoryBits` call.
It means xlt reached the `CoreFreePoolI` epilogue with a canary slot that did not match
`0x0AFF`, and `__stack_chk_fail` printed its return address `0x1008C`.

## 5. Reading of the divergence (two hypotheses to distinguish)

1. **Real stack-frame corruption in xlt.** Something wrote into `CoreFreePoolI`'s frame
   (canary at `[sp+0x18]`) between entry and epilogue. Prime candidates: xlt's IRQ handling
   (t114: a nested IRQ is delivered at `0xbfd34f18` inside the handler while TCG delivers
   exactly one IRQ per assert window) and/or a lifted load/store writing past the guest
   buffer while the pool is being freed by ArmTimerDxe init.
2. **Spurious canary failure due to a lifted condition-code bug** in the check sequence
   (`subs x3,x3,x2` / `b.eq 0x103B8` at VMA `0x1007C`/`0x10084`): if xlt computes the flags
   wrong, it takes `bl __stack_chk_fail` even with an intact canary. Both produce the same
   printed address `0x1008C`, so the next xlt-side datum must be the actual
   `[SP+0x18]` and `__stack_chk_guard` value at that point.

Discriminating evidence to add on the xlt side (not available from TCG):
* dump xlt guest `SP`, `[SP+0x18]`, `PSTATE` and `__stack_chk_guard` at the canary check
  (`xlt DxeCore+0x10074`, i.e. runtime `0x4796E074` if the image base is unchanged);
* verify `SP_EL1` vs `SP_EL0` selection and nested-IRQ frame layout at the first timer
  interrupt (the t114 `P2IRQBAD` store-ring limitation still applies);
* if the canary slot is `0x0AFF`, inspect the `subs`/`b.eq` lifting in `lift.cpp`.

## 6. Artifacts (sha256)

| file | sha256 |
|---|---|
| `/tmp/t116b/serial.log` (xlt, 9,868 B) | `51252d6231d8748b94798f0ef42553670f47c37386e9625a8cc2449b575b6075` |
| `/home/lshan/xlt/t120/serial-tcg-phase.log` (TCG, 23,347 B) | `df4ea8a9fed2a0b3f18ed4467aaad41d3df3451bb4ceb82e33f0db74bd0985b6` |
| `/home/lshan/xlt/t120/tcg-stack-phase.json` | `e2bdce92ed3ce7543d1e763384b569b0345c127187aebcb80dea6a600bbbd3bd` |
| `/home/lshan/xlt/t120/tcg-ggm-hits.json` | `9ace18b9377bd95f338569ed607b429592ca799f84ca3daf35842ba256adbca9` |
| `/home/lshan/xlt/t120/tcg_stack2.out` | `01a2740c92eec95bd6b66ffed018743fceeb25ad50736b26feefb4e5df5121a0` |
| `/home/lshan/xlt/t120/tcg_ggm_probe.py` | `b5be653bfb76d9c6c2b442e6173ac6c2a4c200789ceb03ca9659df075dc06fd1` |
| `/home/lshan/xlt/t120/tcg_stack_ref2.py` | `e36f2a4770162e9cc17bcbc13d1e28751c8a443c0d968212e1e284d9ed9ce14c` |
| DxeCore build-tree DLL | `1522dd6118b39b361889e7062f0878885367cb5b4e8f69ddb4a96635b5e745c6` |
| DxeCore build-tree map | (matched: `GetGuardedMemoryBits` at `0xEF68`, `CoreFreePoolI` at `0xFFE4`) |

Notes:
* xlt's sibling run `/tmp/t116c/serial.log` (10,155 B) instead ends in
  `ASSERT [DxeCore] .../Hand/Handle.c(72): CR has Bad Signature`; the fault site is not
  deterministic across xlt runs, consistent with pool/stack corruption.
* TCG was stopped at 23,347 B by the probe (after BdsDxe/driver enumeration); the M0 TCG
  reference baseline reaches `Shell>` at 25,234 B (t112) and never prints `STACK FAULT`.
