# xlt P2.5 — vm_kern.c:1259 root cause: SBFX sign-extension under-shifts by lsb

Status: fixed in the JIT lifter (one-line change plus regression fixture). No changes
to P2, the MMU, the JIT cache or the QEMU accel layer.

## Conclusion

`xlt/src/lift.cpp` lowered the extract form of SBFX/SBFM as

```
res = (src >> lsb) & mask(width)
res = ashr(shl(res, bits - (lsb + width)), bits - (lsb + width))
```

After the `lshr` the selected field already sits at bit 0, so the sign bit is at
`width - 1`; the shift amount must be `bits - width`. Using `bits - lsb - width`
under-shifts by `lsb`, which leaves the sign bit at `bits - 1 - lsb` and makes the
arithmetic shift fill with zeros: the result becomes a **zero-extension** whenever
`lsb != 0`. `lsb == 0` was correct, which is why the existing gates and the SBFIZ
insert path (which uses `bits - width` correctly) never caught this.

Darwin hits it in `_zone_early_scramble_rr`:

```
0xfffffff007350dc8  sbfx x12, x9, #4, #32     ; x9 = 0x0000000ffd6f40f0
0xfffffff007350dcc  ...                        ; JIT: x12 = 0x00000000ffd6f40f
                                               ; should be 0xffffffffffd6f40f
0xfffffff00735102c  bl  _kernel_memory_populate_object_and_unlock
```

The untagged guard address for the page is derived from that value
(`x24 = page_index << ...`), so the JIT passes `0x0003ff5bd03c000`-style (46-bit
truncated) addresses instead of `0xfffffff5bd03c000`. `pmap_enter_options` returns
`KERN_INVALID_ARGUMENT` (1), the retry path keeps 1, and
`_kernel_memory_populate_pmap_enter` trips `Assertion failed: pe_result == KERN_SUCCESS`
at `vm_kern.c:1259`.

This is an xlt engine bug, not a vm/amfi or EDK2 issue: the identical image and the
identical `pmap_enter_options` call succeed under the P2 interpreter (which uses
`sext()` and was always correct), and fail under the JIT.

## Evidence

* JIT trace (before the fix), register dump at the sbfx:

  ```
  XLTQ pc=fffffff007350dc8 x12=ffd6f409 x9=ffd6f40f0 x2=fffffff1d57aac10 x14=fffffff0071ab000
  XLTQ pc=fffffff007350dcc x12=ffd6f40f ...     <- zero-extended, bit63 clear
  XLTQ pc=fffffff00735102c x9=2000 x24=3ff5bd03c000
  vm_kern.c:1259 Assertion failed: pe_result == KERN_SUCCESS
  ```

  With the call-site values inspected: `pmap_enter_options` is entered with
  `x1 = 0x3ff5bd03c000` (the truncated form) while the preceding, successful call in
  the same run uses `x1 = 0xfffffff5bd03c000`.

* Disassembly (`payload.bin` Mach-O, VA = file offset + `0x7003fe0`,
  `_zone_early_scramble_rr` at `0x7350550`): `sbfx x12,x9,#4,#32` at `0x7350dc8`;
  only branch into the assert block is the `cbnz w0` at `0x739d8f0`; the assert block
  is `0xfffffff00739d914`-`0x739d928` calling `_panic` (`0x7aed16c`).

* Guest-image probes (diagnostic only, not part of the fix): nop'ing the `cbnz` makes
  the boot continue and then panic in `zalloc.c:7014` (`zone_require_ro ... addr 0`),
  and printing `w0`/`x20` at the assert block shows `0`/`0` — the retry path never
  succeeded because every attempt used a truncated address.

* Standalone reproducer `xlt/tests/fixtures/p2/sbfx` (new):
  `sbfx x12, x9, #4, #32` with `x9 = 0xFFD6F40F0`:
  * TCG reference (`qemu-system-aarch64 -M virt -cpu cortex-a76 -semihosting`):
    `sbfx-lsb4-ok`;
  * JIT before the fix: `sbfx-lsb4-bad`;
  * JIT after the fix: `sbfx-lsb4-ok`.
  The fixture also covers `lsb == 0` (`sbfx x16, x9, #0, #8`) and the W-form
  (`sbfx w17, w9, #4, #28`, zero-extended into X), so the sign-extension change cannot
  silently regress the other two shapes.

* P2 contrast: `XLT_P2_AFTER_PC=0x40080000` gives `sbfx-lsb4-ok` on the same fixture.
  Note for future triage: `XLT_P2_AFTER_PC=0` does **not** force P2 — the hook only
  activates when the guest PC equals the value exactly (the guest starts at
  `0x40080000` / `0xf745d4a8`), so earlier "P2" runs with `=0` were really JIT runs.

## Fix

`xlt/src/lift.cpp`, extract branch of the SBFX/SBFM/UBFX group:

```diff
-                unsigned top = bits - (lsb + width);
+                /* The field has already been moved down to bit 0 ... */
+                unsigned top = bits - width;
```

## Validation

* `make -C xlt test`: 30/30 pass, including the new `tests/sbfx_engine_test`
  (JIT and P2 output sha256 compared against `tests/fixtures/p2/sbfx/expected.txt`).
* `xlt/qemu/p1/run.sh`: PASS. `xlt/qemu/p2/run.sh`: PASS (MMU/fault/ERET,
  semihosting, exceptions, GICv3/timer IRQ parity).
* 7G DEBUG EDK2 + Darwin kernel, `-M xlt -accel xlt`: the run now passes
  `zone_init` (all zones), `VM bootstrap`, page-table/mapping setup and the
  `vm_kern.c:1259` assert no longer fires; it proceeds to MAC Framework/IOKit
  initialization with zero panic lines (`/data3/xlt-logs/t238final/serial.log`).

## Artefacts

* `xlt/build/xlt` `sha256 51c9434d439dd844deb9ccb31202ce208c0318bce2c68942d6712456de64accd`
* `qemu-system-aarch64` (xlt accel) `sha256 68e6df54dc83c1256f2b802a9e4da642b817f15b724a4bdbc56c9d2071170dca`
* `xlt/build/fixtures/p2/sbfx.elf` `sha256 4ce3db6f10402a24de9ff0144274be9c9aa809c0233c913a2f1645bb8ac1b006`
* Repro: `xlt/tests/fixtures/p2/sbfx/build.sh && xlt/build/xlt run xlt/build/fixtures/p2/sbfx.elf`
  and `XLT_P2_AFTER_PC=0x40080000 xlt/build/xlt run xlt/build/fixtures/p2/sbfx.elf`.
