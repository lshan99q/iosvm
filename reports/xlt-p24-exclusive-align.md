# P2.4 exclusive-access alignment (t175)

Task: F2 — the P2 interpreter's exclusive group (LDXR/LDAXR/STXR/STLXR/LDXP/STXP +
acquire/release pair forms) lacked the natural-alignment check that the LSE path and the
JIT already had; F3 — settle whether an unaligned exclusive *store* faults when the
exclusive monitor does not pass, and make the engines agree.

Status: implemented and verified in the worktree. No commit.

## 1. What the Arm ARM requires

The current Arm ARM (DDI 0487, "Aborts and alignment" for STXR/STLXR/STXP/STLXP) is
explicit that this is not "alignment first, monitor second":

> Accessing an address that is not aligned to the size of the data being accessed causes
> an Alignment fault Data Abort exception to be generated, subject to the following rules:
> * If AArch64_ExclusiveMonitorsPass() returns TRUE, the exception is generated.
> * Otherwise, it is IMPLEMENTATION DEFINED whether the exception is generated.

The Operation pseudocode checks `AArch64_ExclusiveMonitorsPass(address, dbytes, accdesc)`
first and only then performs `Mem[elsize(address)] = data` (the store that performs the
alignment check). So:

* unaligned **load-exclusive** (LDXR/LDAXR/LDXP/LDAXP): always an alignment fault,
  regardless of monitor state;
* unaligned **store-exclusive** with a passing monitor: alignment fault (memory and Ws
  unchanged);
* unaligned **store-exclusive** with a failing monitor: status 1, no store is attempted;
  whether an alignment fault is reported is IMPLEMENTATION DEFINED. QEMU/TCG returns 1
  without faulting (its `gen_store_exclusive` compares the recorded address first and only
  emits the flagged store on the matching path), and xlt now does the same on both engines.

This resolves F3: the JIT's previous unconditional pre-claim check was **not** the
architectural rule, and P2 was right to not fault on a monitor miss. The fix is to move the
check on the store path to after the monitor passes, not to add an unconditional check.

## 2. Implementation

`xlt/src/p2.cpp`

* New shared member `Impl::alignment_fault(addr, size, write)`:
  returns false when `(addr & (size-1)) == 0`; otherwise delivers the architectural data
  abort via `deliver_fault(false, cur_pc, addr, write, 0x21)` (DFSC 0x21, EC 0x25 at EL1 /
  0x24 at EL0) and returns true.
* LSE atomics (`kLseAt`, `kLseCas`) now call the shared helper instead of open-coding the
  mask test (unchanged behaviour: LSE always faults; the abort is reported as a read,
  matching the t170 probe's ESR 0x96000021).
* Exclusive group:
  * loads: check `alignment_fault(addr, pair ? 2*size : size, false)` before `read_data`
    and before `xlt_excl_reserve`;
  * stores: claim the monitor first; only when the claim succeeded check
    `alignment_fault(addr, pair ? 2*size : size, true)` and return with `*pc_written`
    before writing memory. On a monitor miss the status register gets 1 and no fault is
    generated.
  * covers `ldxr/ldaxr/ldxrb/ldxrh`, `stxr/stlxr/stxrb/stxrh`, `ldxp/ldaxp`, `stxp/stlxp`;
    pair forms use 2*size (8 bytes for a word pair, 16 for a doubleword pair).

`xlt/src/lift.cpp` (flat JIT)

* `kStxr/kStlxr` and `kStxp/kStlxp` now emit the host alignment check **inside the
  monitor-passed block**, after `emitExclusiveClaim` and before the store. A monitor miss
  branches to the fail path and stores status 1, so an unaligned store with no reservation
  no longer traps.
* `kLdxr/kLdxp` keep the unconditional pre-load check: loads always fault.
* The JIT still has no guest exception model, so its check is a host trap
  (`xlt_lse_align_fault`, exit 70) carrying ESR 0x96000021/DFSC 0x21; it is deliberately
  not presented as architectural parity.

`xlt/src/libxlt.cpp`

* Trap message generalized (it is used by LSE and exclusive paths):
  `xlt: alignment fault (exclusive or atomic access, ESR 0x96000021) at <pc> addr=<addr> size=<n>`.
* `xlt/tests/lsealign_engine_test` updated to the new wording.

## 3. Fixture

`xlt/tests/fixtures/p2/align2/{start.S,link.ld,build.sh,expected.txt}` — one ELF, 17 cases,
EL1h sync handler prints ESR/FAR/ELR and resumes at ELR+4. Each store case is preceded by
`clrex` so the monitor really is not held; the aligned controls at the end verify the
normal commit path.

| case | instruction | expectation |
| --- | --- | --- |
| 1 | `ldxr x8,[buf+1]` | alignment fault, ESR 0x96000021, FAR=buf+1 |
| 2 | `ldaxr x8,[buf+1]` | alignment fault |
| 3 | `ldxr w8,[buf+2]` | alignment fault |
| 4 | `ldxrh w8,[buf+1]` | alignment fault |
| 5 | `ldxp w8,w9,[buf+4]` | alignment fault (needs 8) |
| 6 | `ldxp x8,x9,[buf+8]` | alignment fault (needs 16) |
| 7 | `ldxrb w8,[buf+1]` | no fault (byte always aligned), value printed |
| 8 | `stxr w2,w8,[buf+1]`, monitor clear | status 1, no fault |
| 9 | `stlxr w2,w8,[buf+2]`, monitor clear | status 1, no fault |
| 10 | `stxrh w2,w8,[buf+1]`, monitor clear | status 1, no fault |
| 11 | `stxp w2,w8,w9,[buf+4]`, monitor clear | status 1, no fault |
| 12 | `stxrb w2,w8,[buf+1]`, monitor clear | status 1 (byte, aligned) |
| 13 | `ldxr x8,[tail_end-3]` (crosses page end) | alignment fault |
| 14 | aligned `ldxr`+`stxr` | commit, status 0 |
| 15 | aligned `ldxp`+`stxp` (16-byte) | commit, status 0 |
| 16 | `ldaxp w8,w9,[buf+4]` | alignment fault |
| 17 | `stlxp w2,w8,w9,[buf+4]`, monitor clear | status 1, no fault |

## 4. Evidence

* TCG and xlt P2: 58 lines / 710 bytes, SHA-256
  `c297701bba480bd51592d2858ced6741d79d955927945b5bc23ccae63de41d40`
  (`expected.txt`); byte-identical (`diff` clean). ELF
  `f2b77ec66d47670613f9f1724e218c30d9239558abdef4ae2587a07e42b6153f` (79,544 bytes).
* Flat JIT: stops at case 1, exit 70,
  `xlt: alignment fault (exclusive or atomic access, ESR 0x96000021) at 0x0000000040080030 addr=0x0000000040081001 size=8`.
  A store-only probe (`stxr` unaligned, monitor clear) exits 0 with status 1 — matching TCG
  and P2 after the ordering fix.
* `-M xlt` (same libxlt JIT): exits 70 with the same message; recorded separately in
  `align2_engine_test` because the flat engine has no guest exception delivery.
* `xlt/tests/align2_engine_test` passes and fixes the three-engine expectations
  (P2 == TCG, JIT host trap, `-M xlt` host trap).

## 5. Regression gates

* `make -C xlt test`: **15/15 PASS** (decode 948, exclusive 36, p2_idregs 66, p2_irq 79,
  lse, lsealign, fpmin, twomisc, vec3, vec4, vec5, atpar, aliases, align2, vector smoke).
* P1 parity runner: PASS. P2 runner: PASS, oracles 259/19/419/316/26 bytes.
* mmu16k: TCG and `-M xlt` both 470 bytes
  `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198`.
* AAVMF distro, 60 s: 78-byte banner
  `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954` (rc 124), unchanged.
* Prior fixtures unchanged: vec3 `a35465be…`, vec4 `af9a3cd7…`, vec5 `286f409a…`,
  lse `64dae1a8…`, fpmin `a4b0b094…`, twomisc `2493e30d…`, atpar `5fe2f402…`,
  aliases `f73a0823…`.

Binaries: xlt
`c4245dccc653bb2363d7ffce89cd6ce9b3a119076c34aef099f5524cf1d2d3df`
(11,608,136 bytes); QEMU (in-tree `xlt/qemu/build-xlt.sh`)
`9082eff46eba9fe12688c5f3feeacb9658549abb5783ae77bc008b915ef8cccd`
(113,229,936 bytes).

## 6. Known gaps / notes

* P2's exclusive monitor is range-based (`ExclusiveMonitor::contains`), while TCG compares
  only the recorded address. A store smaller than the reservation at an unaligned address
  inside that reservation (e.g. `ldxr x` at a 16-byte-aligned buf, then `stxr h` at buf+1)
  passes P2's monitor and therefore *does* take the guaranteed alignment fault, whereas
  TCG returns status 1. This combination is not part of the fixture; it is a TCG deviation
  from the architectural range monitor (QEMU's `FIXME: We are out of spec here` comment),
  and P2 follows the Arm ARM.
* Byte exclusives can never be misaligned; they are included only as sanity cases.
* LSE atomics remain covered by `lsealign` (unconditional fault). `-M xlt`/JIT alignment
  traps are host diagnostics, not guest-visible data aborts; use P2 when guest abort
  behaviour is under test.
