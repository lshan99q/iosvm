# xlt P2.4 — ARMv8.1 LSE atomics (lse)

Status: implemented and locally verified in the worktree; **not committed**
(a later commit task owns commit/push). Baseline: `def9d24` (SIMD batches
t164) plus the uncommitted t167/reports work. Author for any later commit:
`lshan99q`.

Task: t169. The 7G kernel stopped at `fffffff0072e3e34` (kernel `+0x2DFE34`)
with the explicit trap `xlt: unsupported LSE atomic`; the image word there is
`b8280028` = `ldadd w8, w8, [x1]` (32-bit, no ordering suffix), preceded by
`mov w8, #1` and followed by `ldr w8, [x0, #4]`. This batch implements the LSE
atomic class so the kernel can continue past that point.

## Scope

Implemented in `xlt/src/{xlt_insn.h,decode.cpp,lift.cpp,p2.cpp,vec.h,vec.cpp,jit.cpp}`
and covered by `xlt/tests/decode_test.cpp`, `xlt/tests/fixtures/p2/lse/` and
`xlt/tests/lse_engine_test`:

| Family | Forms |
|---|---|
| Atomic RMW | `ldadd/ldclr/ldeor/ldset/ldsmax/ldsmin/ldumax/ldumin` in b/h/w/x, with `a`/`l`/`al` suffixes |
| Store-only aliases | `stadd/stclr/steor/stset/stsmax/stsmin/stumax/stumin` (`Rt = xzr` encoding of the RMW ops) |
| Swap | `swp` in b/h/w/x, with `a`/`l`/`al` suffixes |
| Compare-and-swap | `cas` in b/h/w/x, with `a`/`l`/`al` suffixes (`casb/cash/caslb/casalh/…`) |
| Still unsupported (explicit trap) | `casp` (pair CAS), `ldapr/ldapur` (ARMv8.3 RCpc loads) |

New opcodes `kLseAt` (RMW family, `vec_op` 0..8 = add/clr/eor/set/smax/smin/
umax/umin/swp) and `kLseCas`; `Insn.lse_op` carries the operation selector and
`Insn.lse_order` the ordering (0 relaxed, 1 acquire, 2 release, 3 acq_rel).
Operands for `kLseAt` are `Rs, [Rn], Rt`; for `kLseCas` `Rs, Rt, [Rn]`
(`Rs` receives the old value, `Rt` is the replacement).

## Encoding findings (capstone 4.0.2 has no LSE decoder)

Capstone 4.0.2 fails on the whole class, so `decode_lse()` parses the word
directly. Encodings were derived empirically with
`llvm-mc -triple=aarch64 -mattr=+lse -show-encoding` and cross-checked against
`llvm-objdump-18`:

```
size 111000 A R 1 Rs opc 00 Rn Rt    ldadd family (opc 0..7), swp (opc 8)
size 001000 1 A Rs 11111 L 1 Rn Rt   cas family
```

- `size` (bits 31-30): 00=b, 01=h, 10=w, 11=x.
- RMW: `A`=bit 23, `R`=bit 22 (release), bit 21 constant 1, `Rs`=bits 20-16,
  `opc`=bits 15-12, bits 11-10 constant 0, `Rn`=bits 9-5, `Rt`=bits 4-0.
- CAS: bit 23 must be 1 (the CASP class has it clear), `A`=bit 22, `Rs`=bits
  20-16, bits 14-10 constant 11111, `L`=bit 15, `Rn`=bits 9-5, `Rt`=bits 4-0.
- `Rt = 31` is the `st*` alias for the RMW family; `Rs/Rt = 31` map to `XZR`
  and `Rn = 31` maps to `SP` (the base is `Xn|SP`).
- Words used in tests: `b8280028` ldadd w8,w8,[x1], `b8a80028` ldadda,
  `b8680028` ldaddl, `b8e80028` ldaddal, `38280028` ldaddb, `78280028`
  ldaddh, `b8228083` swp, `88a27c83` cas w2,w3,[x4], `08a27c83` casb,
  `48a27c83` cash, `c8a27c83` cas x, `08227cc4` casp (rejected),
  `b8bfc082` ldapr (rejected).

## Semantics notes

- **Data path.** The engines read the old value through the normal memory path
  (`emitLoad` / `read_data`), compute the new value with the new pure helper
  `xlt_lse_op(op, size, old, src)`, write it back through the normal store path
  (`emitStore` / `write_data`), and return the old value in `Rt` (skipped for
  `st*`/`xzr`). Masking is per `size`, so b/h/w wrap naturally.
- **CAS.** `Rs` is compared with the old value inside `size` bytes
  (`xlt_lse_cas_match`); the old value is always written back to `Rs`; `Rt` is
  stored only on a match. This matches the A64 pseudocode even for the
  mismatch case.
- **Ordering.** `a/l/al` forms issue `xlt_lse_fence(order)` before and after the
  RMW; the helper does `std::atomic_thread_fence(seq_cst)` (relaxed forms do
  nothing). Since the engine is single-threaded and cooperative this is enough
  to keep host/MMIO visibility ordered while preserving the guest's observable
  value semantics.
- **Exclusive monitor.** Atomic stores call `xlt_excl_invalidate(addr, size)`
  like ordinary stores; the LDXR/STXR implementation was not modified.
- **Alignment / faults.** P2 checks natural alignment and raises a data abort
  with DFSC `0x21` (alignment fault) through `deliver_fault`; faults from
  `read_data`/`write_data` (MMU, out-of-range, MMIO failure) keep the existing
  behaviour and mark the PC as written. The JIT inherits the generic access
  path; unaligned LSE through the JIT is not force-faulted (documented gap).
- **MMIO.** The RMW goes through the same host read/write callbacks as ordinary
  loads/stores, so device accesses are not reordered or split.

## Fixture (lse)

`xlt/tests/fixtures/p2/lse/{start.S,link.ld,build.sh}` (build.sh adds
`-march=armv8.1-a`). 24 lines, each printing 16 bytes: the old value returned by
the instruction (low 8 bytes, little-endian) followed by the resulting memory
value (high 8 bytes). Coverage:

1. `ldadd` w / x; `ldaddb` (wrap 10+200=210); `ldaddh` (0x1234+0x1111).
2. `ldclr` (0xff & ~0x0f), `ldeor` (0xff ^ 0x55), `ldset` (0x12 | 0x40).
3. `ldsmax` (max(-5,-1)), `ldsmin` (min(-5,-7)), `ldumax` (max(5,0x80000000)),
   `ldumin` (min(5,1)).
4. `ldaddal` x, `ldaddl` w.
5. `stadd` (Rt=xzr: source register untouched, memory updated), `stclr`.
6. `swp` w, `swpa` x.
7. `cas` success (`old 5 → 9`), `cas` mismatch (memory unchanged), `casa` x,
   `casalb` byte success, `casb` mismatch.
8. `ldadd`/`ldaddal` at the last 8 bytes of a page (page-end alignment case).

## Verification

All with the worktree built from the state described above.

- xlt binary sha256 `034df73af7d54d419a02730bee913fc6a92d88c064a9c975d07f8cffc426e7bc`
  (11,460,120 B); QEMU rebuilt in-tree sha256
  `5bc5b05ea29c3ec8468afe9e0d6bd5ad4aae5334e113018480693754e0903439`
  (113,052,720 B). Two consecutive `xlt/qemu/build-xlt.sh` runs from this
  worktree produce the same binary, and rebuilding the xlt tree reproduces
  the binary sha above.
- lse fixture ELF sha256 `82d26aab138aabca17273ace0c73bb4779d117ce9dbeee00de7831b174de8743`
  (79,424 B).
- Four-engine output identical: TCG (`-M virt -cpu cortex-a76 -semihosting`),
  xlt JIT, xlt P2 (`XLT_P2_AFTER_PC=0x40080000`) and QEMU
  `-M xlt -accel xlt` all produce 24 lines / 792 B sha256
  `64dae1a807323568399fde869e1b912350fd774de6efad3e2ad3cd12972290d7`
  (`-M xlt` needs `-serial file:` for semihosting output).
- Re-checked on the final pair (xlt `034df73a…`, QEMU `5bc5b05e…`), including
  the earlier SIMD batches: vec4 JIT/P2/`-M xlt` all
  `af9a3cd7…` (111 lines) and vec5 all `286f409a…` (11 lines).
- `make -C xlt test`: 9/9 PASS (decode 867 checks incl. new `test_lse()`,
  exclusive 36, p2_idregs 66, p2_irq 79, lse, vec3, vec4, vec5, vector smoke).
- P1 runner PASS (parity, determinism, failure paths); P2 runner PASS with
  oracles 259/19/419/316/26 B.
- mmu16k: TCG and `-M xlt` both 470 B sha
  `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198` (no change).
- AAVMF distro banner: 78 B sha
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (no change).

## Kernel reach (7G)

7G boot with the final pair (xlt `034df73a…`, QEMU `5bc5b05e…`), 1500 s budget,
same command as the t167 run (`QEMU_EFI_64M.fd` pflash, ESP
`fat:rw:/data2/xlt-work/t133/esp`, payload at `0xF0000000`, `-m 7G -smp 1
-net none`). Varstore must be a copy taken while no QEMU is running: this run
used `/data2/xlt-work/t145/vars-t145-7g.fd` (sha256 `b5d61568…`, known good)
copied to `/data2/xlt-work/t169/vars-7g-d2.fd` (identical sha).

Result (serial `/data3/xlt-logs/t169/serial-7g-d2.log`,
stderr `/data3/xlt-logs/t169/err-7g-d2.log`):

- Boot reached EDK2 BDS/XNULOADER and printed `jumping to f745d4a8` at
  14:01:48 (10.5 min after launch), serial 26,628 B (same as the t167
  baseline).
- The kernel executed the LSE site at `+0x2DFE34` (`ldadd w8, w8, [x1]`) with
  no trap and ran 6 min 02 s (14:01:48 → 14:07:50) before stopping on a new
  class:
  `xlt: unsupported P2 instruction 0e205800 at fffffff007306384`
  (kernel `+0x302384`), which disassembles as `cnt v0.8b, v0.8b` (NEON
  population count) — i.e. the LSE stop is passed and the next batch is the
  Advanced SIMD two-register miscellaneous group (`cnt`, and likely adjacent
  `rev`/`not` forms), not LSE.

Boot flakiness (documented because it affects reruns): four earlier attempts
with the same varstore/binary failed inside BDS with three different modes —
`ASSERT [BdsDxe] …/BaseLib/String.c(37): ((UINTN)String & 0x00000001) == 0`
at serial 25,014 B; `ASSERT_EFI_ERROR (Status = Not Found)` /
`ASSERT [DxeCore] …/DxeMain.c(567)` at 18,369 B; and one wild jump to PC
`0x2bcd` decoding `0xe171000c` at 24,947 B. A temporary `XLT_LSE_TRACE`
build (removed afterwards; final tree rebuilt to the sha above) showed
`LSEDEC` count 0 and a byte-identical serial prefix in the failing runs, so
no LSE instruction executes before those failures: they are pre-existing
boot/JIT nondeterminism (host-time or code-reuse sensitive), not a
consequence of this patch. A rerun is required to reproduce the successful
path.

## Known gaps / next

- `casp` (pair compare-and-swap) and `ldapr/ldapur` (RCpc) remain explicit
  unsupported traps; neither has appeared on the kernel path yet.
- JIT does not raise an alignment fault for unaligned LSE (P2 does); the
  kernel-visible atomics are naturally aligned.
- The next kernel stop after LSE is now known: `cnt v0.8b` at kernel
  `+0x302384`. Note that an earlier (pre-final-build) attempt reported a stop
  on the FP min/max word `0x4e21f40c` at kernel `+0x2463EC`
  (`fmax v12.4s, v0.4s, v1.4s` when disassembled); the final-build run passed
  that PC without executing it, so that path is conditional and the SIMD
  two-misc group (`cnt`) is the reproducible next stop.
- `-M xlt` semihosting output only reaches `-serial file:` (PL011 chardev);
  the engine test scripts and the 7G runs rely on that.
