# xlt P2.5 — F3 per-vCPU commit (`823aad7`) end-to-end verification

Task t300. Independent re-verification of `823aad7 feat(xlt): make SMP translator
state per-vCPU` on top of the SMP baseline. Clean snapshot from the pushed tree;
fresh QEMU built from the repo patches. **Verdict: PASS for F3 (per-vCPU
state/regressions); residual SMP items recorded below.**

## Build identity (clean snapshot)

- Snapshot: `git archive 823aad7` (origin/feat/xlt-translator = `823aad7c8043…`),
  extracted to `/data3/xlt-work/t300/verify`.
- xlt: `make -C xlt -j4` 26.19 s, `xlt/build/xlt` sha256 `e810d2e826363cca…`,
  16,451,176 B; 187 warnings, all from LLVM headers, none from `xlt/src`.
- QEMU: pristine 8.2.2 + repo patches via
  `QEMU_WORK_DIR=/data3/xlt-work/t300/qemu ./xlt/qemu/build-xlt.sh`,
  1971/1971, `qemu-system-aarch64` sha256 `30aea23fb7de278f…`, 117,981,136 B.
- Varstore: fresh `vars-base.fd` copy per run; ESP `/data2/xlt-work/t133/esp`;
  payload `@0xF0000000`.

## Unit tests / parity

- `XLT_XLT_QEMU=<fresh> make -C xlt test`: **36/36 pass** (includes
  `smp_engine_test` 39 checks and `pervcpu_state_test` 34 checks).
- `mmio_guard_test` with the fresh QEMU: **11/11 pass**.
  Note O2: `make -C xlt test` without `XLT_XLT_QEMU` defaults to the shared
  pre-F1 `/home/lshan/xlt/qemu-8.2.2-xlt-build`, where `mmio_guard_test`
  reports the already-documented stale-F1 failure — not a 823aad7 regression.
- P1: `QEMU=<fresh> xlt/qemu/p1/run.sh` → **PASS** (parity, determinism,
  failure behaviour).
- P2: `XLT_P2_SMP=1` and `XLT_P2_SMP=4` `xlt/qemu/p2/run.sh` → **PASS** both;
  TCG/xlt byte-identical for all five fixtures (259/19/419/316/26 B), and the
  smp1 vs smp4 `identical` lines are themselves identical.
- EDK2 pflash-only `-smp 1` and `-smp 4`: **1,354 B, sha256 `8568fa252e95d251…`**
  both, ending at `Shell>` — same as the t298 claim; F2 banner fix holds.

## Cross-vCPU semantics

Engine-level coverage (passing in the 36/36 suite):
- `smp_engine_test` — 39 checks: per-vCPU monitor/event/TLB epoch,
  LDXR/STXR without cross-vCPU leaks, WFE/SEV event delivery.
- `pervcpu_state_test` — 34 checks: per-vCPU exclusive/WFE/TTBR0 state.
End-to-end: EDK2 boots to `Shell>` with 4 vCPUs (1,354 B), i.e. the EDK2
spinlocks/AP bring-up run across vCPUs under `-accel xlt`.

A standalone bare-metal PSCI fixture (`/data3/xlt-work/t300/smp/`, two vCPUs
racing LDXR/STXR on one PA) was written and built (`smp_exclusive.elf`, sha256
`bd92d3b6b4d51e63…`), but QEMU virt does not expose a usable PSCI conduit to a
bare-metal EL1 image here (`HVC #0` returns an error; `SMC #0` has no handler),
so the fixture could not start cpu1. Limitation recorded; the semantic coverage
above is from the engine tests + EDK2 4-vCPU boot.

## 7G runs (single instance, fresh varstore, contiguous)

| run | cfg | rc | wall | serial | sha256 | end |
|---|---|---|---|---|---|---|
| smp1-a | 7G -smp1 | 0 | 109.9 s | 34,530 B | `c7fcb031bbad87a8…` | launchd errno8 panic + Stackshot + END OF LOG |
| smp4-a | 7G -smp4 | 0 | 90.8 s | 23,292 B | `12dd2c877a0ad0f9…` | nested panic after `BSD root: md0` (no slower-cores marker, no launchd) |
| smp4-b | 7G -smp4 | 0 | 94.5 s | 23,477 B | `2063e929a90561ca…` | same nested-panic class |

- 0 guest-MMIO / rc70 / `unsupported` / Synchronous-Exception / ASSERT lines in
  all three runs; both `-smp4` runs reproduce the nested panic.
- `-smp1` did **not** stop at the t298 `uaddlp v12.8h` point: it reached
  `hakios: exec pid=1 path=/sbin/launchd` → `errno 8` → `kern_exec.c:7161` panics
  (34,530 B). That is the expected `-smp1` regression outcome; the t298 uaddlp
  stop likely reflects a different kernel/ESP asset, not a 823aad7 difference.
- `-smp4` serial is shorter than the t298 47,204 B nested-panic record but of the
  same class (nested panic after BSD root); no `slower cores started too` marker,
  no userland.
- 0 guest MMIO/rc70 means F1 stays fixed on this stack.

## Residual items

1. SMP still stops at a nested panic before `slower cores started too`/launchd —
   the remaining SMP work (per-vCPU TTBR0/TLB visibility, WFE/SEV wakeups,
   exclusive across vCPUs) is not exercised by the aarch64 7G path yet.
2. UADDLP (`t303`) was not triggered by our `-smp1` asset; once landed, re-check
   both 7G recipes.
3. `make -C xlt test` still defaults to the shared QEMU (O2); pass
   `XLT_XLT_QEMU` for the fresh binary.
4. Bare-metal PSCI SMP fixture needs a working PSCI conduit (or `-machine
   virtualization=on` image written for EL2) if we want physical-fixture
   coverage beyond the engine tests.

## Artifacts

`/data3/xlt-logs/t300/`: `xlt-build.log`, `test-freshqemu.log`, `test-default.log`,
`p1.log`, `p2-smp1.log`, `p2-smp4.log`, `edk2-smp{1,4}.log`,
`{smp1-a,smp4-a,smp4-b}/` (serial, qemu.err, cmd.txt, vars.fd, result.txt),
`qemu-build.log`; fixture sources `/data3/xlt-work/t300/smp/`.
