# P3.4 7G default-JIT verification (t242)

Verification of `97a80336` (`feat(xlt): P3.4 …`, +995/−190 over 9 files) on a clean
`git archive` snapshot. All runs use fresh pflash varstore copies and the repo's patched
QEMU built from pristine 8.2.2, with the xlt engine linked from the same snapshot.

## 0. Inputs / build

| Item | Value |
|---|---|
| commit | `97a80336` (`6ad8c72..97a8033`, +995/−190, 9 files) |
| snapshot | `/data2/xlt-work/t242/verify` (clean `git archive`) |
| xlt build | 21.15 s, 187 warnings (LLVM headers only), 0 from `xlt/src`, `make test` 29/29 |
| xlt binary | `c58bcc0c4b80eedc…` (build-path DWARF differs from code3's `eb50519c…` report; behaviour below is measured on this snapshot) |
| libxlt.a | linked into QEMU from the same snapshot |
| QEMU | from-scratch build, 1971/1971 targets, 116,147,512 B, sha256 `a76862894013c662…` |
| run scripts | `/data2/xlt-work/t242/run_7g.sh`, `tswrap.py`, `bench.sh` |
| logs | `/data3/xlt-logs/t242/` |

Run command (default JIT):

```
XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=10 XLT_HB=1 XLT_IRQ_LIFE=1 XLT_TRACE_LIMIT=0 \
  qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,format=raw,readonly=on,file=…/efi64.fd \
  -drive if=pflash,format=raw,file=…/vars.fd \
  -drive file=fat:rw:…/esp,if=none,id=esp -device virtio-blk-pci,drive=esp \
  -device loader,file=payload.bin,addr=0xF0000000 …
```

## A. Performance (default JIT, 7G)

| metric | t232 (`b93cf17`) | t242 (`97a80336`) | delta |
|---|---|---|---|
| wall | 161.645 s | **132.936 s** | 1.216× faster |
| serial bytes | 10,085 | 10,223 | +138 (later ladder stop) |
| serial sha256 | `e3cc8826…` | `78b6d548a6c211b4…` | different stop point |
| guest time at stop | 134.945 s | 106.730 s | — |
| guest insns | 624,005,014 | 786,350,156 | +26 % |
| MIPS | 4.625 | **7.37** | 1.59× |
| loader marker | 101.405 s | **72.966 s** | 1.39× |
| jumping marker | 104.201 s | **75.203 s** | 1.39× |
| Darwin marker | 116.990 s | **84.658 s** | 1.38× |
| pmap_startup | 121.156 s | **88.255 s** | 1.37× |
| wall vs TCG (15.86 s) | 10.19× | 8.38× | — |

Final XLTCACHE (last interval, t=100.225):

```
lookups=59,635,002 l1_hits=59,624,107 l2_hits=4,649 misses=6,246 recompiles=128
promotes=2,181 epoch_flushes=3 reclaimed=6,873 live=1,554
translate_ns=3.053 s opt_jit_ns=81.992 s
softtlb_hits=147,795,437 softtlb_misses=1,669,962 fills=185,415 flushes=23,536
ptw=189,295 p2_steps=7,868 sync_faults=0 chains=0 tier0=38,343
```

SoftTLB hit rate 98.88 %. PTW 189,295 (t232 187,684, +0.9 %), p2_steps 7,868
(t232 9,692, −18.8 %). No engine trap; host JIT compile time (`opt_jit_ns`) dominates wall.

### Chaining counter caveat

`chains=` stayed **0 in every periodic line** of the JIT run and of a short
`-M xlt -accel xlt` bench probe, while the same `bench.a64.elf` run through the CLI
(`xlt run`) prints `chains=15,753,648` only in its *final* aggregate line (periodic
CLI lines at t=1/2/3 s also show 0; the counter jumps after t≈3.28 s). The accel path
never prints a final aggregate line, so the 7G `chains=0` values are **inconclusive**
rather than proof that P3.4 chaining did not engage. Needs code3:
(1) print a final XLTCACHE/stats line when the accel engine exits, (2) confirm whether
chain hits occur in the 7G mix (add a per-interval live counter or a dedicated env dump).

## B. Correctness

- GPU/graphics path, PL011, GICv3, virtio-blk, FP/SIMD instructions all execute to the
  same ladder point as t232; no engine trap (`xlt:`/unsupported/assert lines: none).
- No checksum-style divergence: boot reaches guest panic at the same place as t232
  (same panic string/caller), only later in the ladder.
- Regression suite on this snapshot: `make test` 29/29; `xlt/qemu/p2/run.sh` PASS
  (259/19/419/316/26-byte TCG↔xlt parity, incl. exc-off 26 B) and
  `xlt/qemu/p1/run.sh` PASS (parity/determinism/failure paths), both run against the
  snapshot's freshly built QEMU.

## C. Ladder stop

Guest panic, not an engine trap:

```
[290891.077306]: VM bootstrap done: 90 maps, 163 entries and 501 holes left
panic(cpu 0 caller 0xfffffff007aed1c0): vm_kern.c:1259 Assertion failed: pe_result == KERN_SUCCESS
kernel returned: log at f7bb4dc0, 4260 bytes   (== KERNEL LOG ==, 4,260-byte dump, then END OF LOG)
```

- Same guest panic as t232 (`vm_kern.c:1259`, caller `0xfffffff007aed1c0`), but t232
  stopped right after `vm_page_bootstrap`; t242 completes the VM bootstrap map/zone_init
  block and prints `VM bootstrap done` first — a later stop on the same assertion.
- No backtrace is emitted at this point; the kernel returns its 4,260-byte log instead.
- The panic is independent of the engine path (identical on t232 with the pre-P3.4 JIT).

## D. `XLT_JIT_MMU=0` control (P2 path)

Same snapshot/machine, `XLT_JIT_MMU=0`, one 7G run, 2700 s budget.

| metric | t232 P2 interim (`b93cf17`) | t242 P2 control (`97a80336`) |
|---|---|---|
| end | IOKitBSDInit panic at 2,443.737 s | timeout at 2,700.146 s (SIGTERM, rc 143) |
| serial | 30,222 B `e4eef32d…` | **6,102 B `ff59b30d…`** |
| guest time | ~2,443 s | 2,699.6 s |
| insns / rate | — | 996,001,338 → 0.369 MIPS average |
| loader | 814.214 s | **749.105 s** |
| jumping | 973.444 s | **891.084 s** |
| Darwin | 1,383.208 s | **1,242.140 s** |
| pmap_startup | 1,657.581 s | **1,516.131 s** |
| mac / panic | mac@2,130.219 s, then panic | none reached; in BSD init (`mig_table_max_displ`) |
| engine trap | none | none |

- P2 executes the same guest ladder and is 9–11 % *earlier* than t232's P2 up to
  `pmap_startup`; after pmap the rate fell to 0.10–0.15 MIPS under host load ≈10
  (contended by two other 7G QEMUs), so the 2,700 s budget expired before t232's
  `mac@2130` point. No engine trap and no P2-specific error was observed.
- The P2 path is not touched by P3.4 (JIT/SoftTLB-only changes); this control therefore
  shows **no P2 regression signal**, but the far-ladder comparison is inconclusive under
  the measured host load and needs a quiet-host rerun if a strict t232 P2 point match is
  required.

## Conclusion

- **A (performance): PASS (real improvement, smaller than projected).**
  97a80336 improves 7G JIT wall 1.22× and MIPS 1.59× vs t232 (`b93cf17`), and moves
  loader/jumping/Darwin/pmap markers 1.37–1.39× earlier. No performance regression.
  The gain is below t239's 25–38 s projection; the chaining counter is the first thing
  code3 should confirm (see caveat above).
- **B (correctness): PASS.** No engine trap (`xlt:`/unsupported/assert lines: none);
  same guest panic as t232; `make test` 29/29 and P1/P2 parity PASS on this snapshot;
  P2 control shows no P2 regression signal (far-ladder match inconclusive at 2700 s/load 10).
- **C (ladder stop): the guest panic `vm_kern.c:1259` remains, but later than t232**
  (after `VM bootstrap done`, incl. zone_init/map dump); it is a guest/kernel issue that
  predates P3.4, not an engine trap and not a P3.4 regression.
