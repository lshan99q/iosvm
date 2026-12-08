# p36 persistent code cache — post-merge regression on `e2dc314` (t288)

- Date: 2026-12-08
- Base: `e2dc314` (`feat(xlt)`, merged p36 `e0d63f5` after p37/framebuffer), clean `git archive` snapshot `/data3/xlt-work-t288/verify` (840 files)
- Verdict: **PASS** — the merged p36 stack does not change the 7G cold/warm guest behavior; the warm-cache baseline for t286 is recorded below.
- Scope: `-smp 1` only (t286 owns `-smp 4`, blocked on t284); no repo code changes.

## 1. Build and parity

| Item | Result |
|---|---|
| `make -C xlt` | rc 0, 21.4 s; xlt sha256 `9d7f5dc050da54eb8bdf0af99c2a371847dcd5936f42dbb1451dfb63a608cfc9` |
| `make -C xlt test` | PASS 33/33 test binaries (incl. `vecmax`, `vecdup`, `translate_root`) |
| P1 parity (`xlt/qemu/p1/run.sh`) | PASS — TCG/xlt identical twice, determinism + 4 failure paths |
| P2 parity (`xlt/qemu/p2/run.sh`) | PASS — 259/19/419/316/26 B byte-identical TCG vs xlt |
| QEMU (`build-xlt.sh`, pristine 8.2.2 + repo patches) | 1971/1971; `qemu-system-aarch64` 117,637,552 B sha256 `3e93835899cfbabe11313e800b086efb168696c3be63dbd24757c1dd3cbb8177` |

Build log `/data3/xlt-logs/t288/qemu-build.log`; xlt build log `/data3/xlt-logs-t288-build.log`.

## 2. 7G `-smp 1` cold/warm (fresh sparse image + fresh `vars-base.fd` per run)

Recipe identical to t274: `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`, pflash `efi64.fd` + fresh vars, ESP
`/data2/xlt-work/t133/esp` (XNULOADER `BOOTAA64.EFI` + `startup.nsh`), payload at `0xF0000000`,
`-display none -monitor none -no-reboot -serial file`, QMP socket, `bench.sh --timeout 600`, 600 s outer
window. Cache dir `/data3/xlt-cache-7g-t288` (85 MB after cold).

| Run | cache | rc | wall | serial | sha256 | markers loader/jump/darwin/pages/mac (s) | stop |
|---|---|---|---|---|---|---|---|
| cold-1 | fresh (rm -rf) | 0 | 175 s | 34,883 B | `f85a6edb…` | 35.761 / 37.436 / 41.040 / 42.424 / 70.710 | `hakios: exec /sbin/launchd` → panic kern_exec.c:7161 errno 8 |
| warm-1 | same dir | 0 | **101 s** | 34,265 B | `571128fa…` | 14.522 / 14.805 / 16.196 / 17.028 / 29.375 | identical panic errno 8 |

Both runs follow the same guest ladder: EDK2 → `jumping to f745d4a8` → Darwin Kernel 22.5 →
`pmap_startup` → `BSD root: md0` → `MiniIOMobileFramebuffer: 1125x2436 … painting a 1125x240 band` →
`load_init_program … launchd.development` → `hakios: exec pid=1 path=/sbin/launchd` →
`load_init_program: failed loading /sbin/launchd: errno 8` → panic `kern_exec.c:7161` → Stackshot →
`== END OF LOG ==`. This is the expected userland endpoint (t260/t264); no rc70, no engine fatal, no
new stop point.

Serial sha differ between runs (KASLR slide + embedded kernel timestamps), exactly as noted in t274;
the marker byte offsets are identical (`1659/2982/3003/3241/7532-3`) apart from boot-banner
randomization. One observed difference: the cold run prints `GenericARMPE: the slower cores started
too: 1 processors running`; the warm run does not (same panic, no functional difference). This is
the known SMP-bring-up line that t286's `-smp 4` gate needs to track — worth catching there.

## 3. Cache statistics (XLTCACHE final line, `XLT_CACHE_STATS=1`)

| Metric | cold-1 | warm-1 | t274 warm (2ea6fa6) |
|---|---|---|---|
| opt_jit_ns | 71.535 s | **2.942 s** | 2.37–2.41 s |
| lookups | 8,617,455 | 8,130,218 | ~8.0 M |
| L1 hits | 8,535,848 (99.05 %) | 8,061,071 (99.15 %) | ~99 % |
| misses | 9,184 | 9,183 | 9,184 |
| disk_hits | 318 | **9,130** | 8,281–8,292 |
| disk_writes | 10,118 | 60 | 9–12 |
| promotes / recompiles | 1,252 / 403 | 7 / 403 | 1–3 / ~400 |
| cache dir | 85 MB after run | 85 MB (no meaningful growth) | 78 MB |

The merged p36 reproduces t274's core claim: warm-boot compilation collapses from ~71.5 s to ~2.9 s
and 9,130 of the 9,184 blocks come from disk (99.4 %), while disk_writes drops to 60 and the cache
does not grow materially. The small absolute differences vs t274 (2.94 vs 2.37 s; 9,130 vs 8,281
hits) are consistent with the cache being populated by this snapshot's own cold run (9,184 misses
vs t274's 9,648) and with normal host variance, not with a behavior change.

## 4. Regression vs t274 / conclusion

- t274's cold-vs-baseline anomaly (cold run ending in the launchd/swap/pressure loop rather than the
  panic) is a recipe/flakiness artifact already documented there; on `e2dc314` both cold and warm
  end in the canonical launchd `errno 8` panic, with no `vm_kern.c:1259`, no rc70 and no engine
  fatal. Merging p36 after p37/framebuffer therefore did **not** change 7G guest behavior.
- **Warm baseline for t286**: cache dir `/data3/xlt-cache-7g-t288` (85 MB, populated from the cold
  run above); a warm `-smp 1` 7G run reusing it completes in 101 s wall vs 175 s cold, with
  loader/Darwin/pmap/mac markers at 14.5/16.2/17.0/29.4 s.
- Remaining p36 notes from t274 (no LRU/compaction; `-disable-lsr` is a global cl option) still
  apply; none is a regression and none blocks the merge.

## 5. Artifacts

- Snapshot/build: `/data3/xlt-work-t288/verify`, `/data3/xlt-work-t288/qemu/` (built QEMU
  `qemu-8.2.2-xlt-build/qemu-system-aarch64`, sha `3e938358…`).
- Runs: `/data3/xlt-logs/t288/` — `run-cold-1/`, `run-warm-1/` (`serial.log`, `cmd.txt`,
  `bench.log`, `vars.fd`), `xlt-stderr-{cold,warm}-1.log`, `attempts.tsv`, `p1-run.log`,
  `p2-run.log`, `qemu-build.log`; cache `/data3/xlt-cache-7g-t288` (85 MB).
- Gates: provenance clean (840 tracked files); check-links 57 problems / 433 refs (branch baseline).
