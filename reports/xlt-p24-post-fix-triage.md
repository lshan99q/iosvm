# t139 post-fix 7G triage

## 1. Clean 7G DEBUG run (same as t132 `dbg7g`)

No `XLT_TRACE`, no `XLT_P2_FORCE`; `boot.sh --machine xlt --mem 7G --smp 1
--timeout 900 --vars-fresh --efi edk2-debug/QEMU_EFI_64M.fd --vars
edk2-debug/QEMU_VARS_64M.fd`.

* serial: **26,628 B**
* sha256: `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`
* `BdsBooting` and `== XNULOADER v3 ==` present; XNULOADER prints
  `jumping to f745d4a8`
* qemu.err: `xlt: unsupported P2 instruction a8002468 at fffffff007afe188`

This is the same 26,628 B/`cf8a777b…` result as t132 `dbg7g`. The t135 report's
"78 B after the fix" compared different firmware paths: t132 had both `7g` (distro
firmware, 78 B/pre-existing) and `dbg7g` (DEBUG firmware, 26,628 B). The DEBUG path
is unchanged by the TTBR1 fix.

## 2. Engine path at/after the jump

The jump address `f745d4a8` is physical (QEMU monitor:
`d503201f14000aed` = `b f746005c`+NOP). A trace window at physical `f745d4a8`
produced no `XLTTRACE` lines; the penultimate loader/kernel trampoline is JIT/flat,
then the kernel executes under P2 at its high VA. Evidence: the post-jump stop is
reported by P2 as

```
xlt: unsupported P2 instruction a8002468 at fffffff007afe188
```

`0xa8002468` is `stnp x8, x9, [x3]` (non-temporal pair store), not `scvtf`. The VA is
the kernel link VA; kernel load VA/PA delta is `0xfffffff000000000`, so PA =
`f7afe188`, i.e. kernel offset **+0x6a0ce0** from `f745d4a8`. This is the real
post-fix kernel stop.

I could not dump the first 20 guest instructions after the jump. A physical window at
`f745d4a8` and a high-VA window at `fffffff007452000..fffffff007460000` both produced
zero `XLTTRACE` lines; P2 only reports the later unsupported `stnp` at
`fffffff007afe188`. The first observed post-jump P2 instruction is that `stnp`; the
intervening first 20 are not available without a dispatch-level kind trace
(`XLT_KIND`), which t139 forbade by "no code changes". The stop PC/word and kernel
relative offset above are reliable.

## 3. `scvtf` context

`xlt: unsupported P2 instruction 1e620020 at 1ff7e0d48` is **not** the DEBUG kernel
path. It reproduces only with the **distro** firmware + ESP + 7G recipe:

* serial **78 B**, sha256 `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954`
* last serial line: `UEFI firmware (version 2024.02-2ubuntu0.10 built at 15:40:28 on Sep 23 2026)`
* the same 78 B and same `scvtf` were already present in t132 `7g` **before** the
  TTBR1 fix (t132/7g/qemu.err), so this is pre-existing, not a t135 regression.
* PC `0x1ff7e0d48` is **greater than 7 GiB** (`0x1c0000000`); treated as guest VA it
  can be mapped, but as a physical frame it is outside RAM. With only 78 B of
  firmware output and no module load markers, the owning module, x30 and stack cannot
  be attributed. This is at least suspicious as a corrupted/relocated firmware PC and
  is not a genuine kernel `scvtf` site; the debug payload path does not reach it.

No `XLT_KIND` line was added (t139 says no code change); P2 vs JIT is inferred from
the P2-specific unsupported diagnostic above.

## 4. Conclusion / minimal switch

* Normal DEBUG+ESP+payload 7G still reaches XNULOADER and the jump exactly as t132.
* Post-jump kernel execution is under P2 and stops at missing `stnp` at kernel
  +0x6a0ce0, not at `scvtf`.
* Distro firmware 7G is a separate pre-existing 78 B path; do not implement scalar
  FP conversion merely to chase `1e620020` at `0x1ff7e0d48` until its PC validity is
  understood. Recommended next: implement `stnp`/non-temporal pair stores (and
  register/PC validation on unsupported instructions), then rerun the DEBUG ladder.
* If a future kernel needs P2 from the physical jump onward, the minimal switch is
  `XLT_P2_AFTER_PC=f745d4a8`: make `enabled()` return true once `regs->pc >=` that
  address, rather than `XLT_P2_FORCE` from boot. Current P2 is already active after
  the MMU/SCTLR transition in the DEBUG path; no switch is required for this run.

Report only; no code change, no commit.
