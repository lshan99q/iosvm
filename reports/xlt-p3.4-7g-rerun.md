# P3.4b 7G re-measure after the chaining fix (t245)

Independent re-measure of the t244 commit on a clean `git archive` snapshot:
`7cf7b9ce2dcbc7d0789f00b3bc93a8cf89f1b9c1` (`cca657b` chaining/heartbeat/final stats +
`7cf7b9c` cold chaining/hot 256; 8 files, +335/−81). `git ls-remote` matched the
remote branch at `7cf7b9c`.

## 0. Inputs / build

| Item | Value |
|---|---|
| commit | `7cf7b9c` (`97a8033..7cf7b9c`, 8 files +335/−81) |
| snapshot | `/data2/xlt-work/t245/verify` (clean `git archive`) |
| xlt build | 21.4 s, 187 warnings (LLVM headers only), 0 from `xlt/src` |
| xlt binary | 14,942,704 B, sha256 `2f16671b…` (build-path DWARF differs from code3's `a4dd742b…`; behaviour measured here) |
| `make test` | PASS 29/29 (30.5 s) |
| QEMU | from-scratch build, 1971/1971, 116,501,648 B, sha256 `010b19ad…` (code3's `1e015cf7…`, same path caveat) |
| logs | `/data3/xlt-logs/t245/{serial-p34b.log,xlt-stderr-p34b.log,bench-p34b-a*.log,attempts-p34b.tsv}` |
| runner | `/data2/xlt-work/t245/run_7g.sh` (bench.sh `--timeout 2700 --label p34b-7g`, fresh vars per run) |

Run environment (default JIT):

```
XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=10 XLT_HB=1 XLT_HOST_PROF=1 XLT_TRACE_LIMIT=0 \
  qemu-system-aarch64 -M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none \
  -drive if=pflash,…efi64.fd -drive if=pflash,…vars.fd \
  -drive file=fat:rw:/data2/xlt-work/t133/esp,… -device loader,file=payload.bin,addr=0xF0000000 …
```

## A. Two fresh-vars runs (determinism)

| metric | run 1 | run 2 |
|---|---|---|
| wall (bench) | **79.729 s** | **79.287 s** |
| serial | 10,319 B `a57ce5d8…` | 10,319 B `0dd4b223…` |
| loader | 35.608 s | 35.330 s |
| jumping | 36.452 s | 36.455 s |
| Darwin | 40.621 s | 40.353 s |
| pmap_startup | **42.567 s** | **42.292 s** |
| engine `t` at final | 53.574 s | 53.382 s |
| engine insns (TPCDUMP) | 1,591,752,508 | 1,607,245,939 |
| engine MIPS (reported) | 29.7 | 30.1 |

Wall difference **0.55 %** (< 10 %): deterministic. The two serial files have the same
size and marker ladder but a different sha256; the kernel message-buffer timestamps
(`[290…]`) and `VM bootstrap … holes` (501 vs 499) vary between boots, so the sha
difference is guest-timestamp nondeterminism, not a semantic difference. The stop point
is unchanged: guest panic `vm_kern.c:1259` (caller `0xfffffff007aed1c0`) right after
`VM bootstrap done` (kernel log 4,354 B).

## B. Final accel `XLTCACHE final=1`

Run 2 (the final line is printed at engine exit by the t244 patch):

```
XLTCACHE t=52.745 pc=00000000a1006070 lookups=4,291,007 l1_hits=4,282,523
  l2_hits=3,726 misses=4,757 recompiles=133 promotes=205 epoch_flushes=4
  live=73 reclaimed=4,889 translate_ns=1,339,215,435 opt_jit_ns=32,743,057,182
  softtlb_hits=156,086,522 softtlb_misses=1,681,195 fills=189,647 flushes=23,611
  ptw=190,439 p2_steps=7,447 sync_faults=0
  chains=238,474,387 chain_misses=154,995 chain_gen=23,644 tier0=140,581
  d_opt_ms=1,850.1 final=1
```

- `chains` is **non-zero in every interval** (cumulative): t=10 → 4,423,827;
  t=20 → 8,260,993; t=30 → 77,374,999; t=40 → 237,107,764; t=50 → 238,172,616;
  final 238,474,387. Per-interval deltas (`d_chains`) are also non-zero.
  Chaining is now active under the 7G accel path.
- Compile split per interval (`d_opt_ms`): 8,303.8 / 8,640.7 / 2,942.6 / 4,639.6 /
  6,366.3 / 1,850.1 ms → 32.74 s total `opt_jit_ns` (30.4 % of the 107.5 s
  `opt_jit_ns` in t242).
- `chain_misses=154,995` (0.065 % of chains), `chain_gen=23,644`, `tier0=140,581`
  cold-block interpretations.

## C. SIGPROF top-15

`XLT_HOST_PROF=1` produced 43,562 samples but **all in QEMU's main thread**:

```
XLTHOSTPROF total=43562 sampled=43562 jit=0.0% llvm=0.0% xlt=0.0% other=100.0%
rank=1 pct=99.97% samples=43547 sym=ppoll
rank=2 pct=0.03% samples=13   sym=[libc.so.6+unmapped]
rank=3 pct=0.00% samples=1    sym=[libglib-2.0.so.0+unmapped]
rank=4 pct=0.00% samples=1    sym=[qemu-system-aarch64+unmapped]
```

Only four ranks exist; the engine runs in QEMU's vCPU thread, while `ITIMER_PROF`
signals land in the main loop (parked in `ppoll`). The profiler therefore does **not**
attribute compile time in the accel configuration; the `d_opt_ms` XLTCACHE deltas above
are the usable compile-cost breakdown. (t243's SIGPROF results were measured in the CLI
process, where the engine runs on the sampled main thread.)

## D. Comparison with t242 (chaining off / sampling on)

| metric | t242 (`97a80336`) | t245 (`7cf7b9c`) | ratio |
|---|---|---|---|
| wall | 132.936 s | **79.729 s** | 1.67× faster |
| loader | 72.966 s | **35.608 s** | 2.05× |
| jumping | 75.203 s | **36.452 s** | 2.06× |
| Darwin | 84.658 s | **40.621 s** | 2.08× |
| pmap_startup | 88.255 s | **42.567 s** | 2.07× |
| engine `t` (stop) | 106.730 s | **53.574 s** | 1.99× |
| `opt_jit_ns` (compile) | 81.992 s | **32.743 s** | 2.50× lower |
| residual (engine t − compile) | 24.74 s | 20.64 s | 1.20× |
| lookups | 59.6 M | **4.29 M** | 13.9× lower |
| promotes | 2,181 | **205** | 10.6× lower |
| missed blocks | 6,246 | 4,757 | — |
| SoftTLB hit | 98.88 % | 98.93 % | — |
| PTW | 189,295 | 190,439 | +0.6 % |
| p2_steps | 7,868 | 7,447 | −5.4 % |
| chains | 0 | **238,474,387** | now active |

**Where the wall drop comes from**: the engine-time saving is 53.2 s
(106.7 → 53.5 s). Compile time fell by 49.2 s (82.0 → 32.7 s) while residual execution
fell by only ~3.9 s (24.7 → 20.8 s). So **≈ 92 % of the saving is compilation cost**,
≈ 8 % execution; the constant ~26 s QEMU process/7G-RAM setup outside the engine
(79.7 s wall vs 53.4 s engine `t`) is unchanged. In t242, the engine executed all its
guest instructions in ~15 s; the new run executes more recorded instructions
(1.6 B vs 786 M — the counter now includes chained hops, so MIPS is not directly
comparable) in ~20.6 s including the new cold-chaining path, i.e. execution speed is not
the bottleneck any more.

The projected 22–29 s was not reached: wall is 79.7 s because ~33 s of JIT compile and
~20 s of execution remain, plus ~26 s of QEMU setup.

## E. Gate judgement

- Reaches `pmap_startup` (42.6 s) and `VM bootstrap done`; no engine trap; guest panic
  unchanged (`vm_kern.c:1259`), so the **performance gate is PASS**.
- Determinism: two fresh-vars runs differ by 0.55 % wall (same serial size and markers).
- Chaining is active (`chains=238 M`, per-interval non-zero), and the wall reduction is
  predominantly from compile-time (92 %), exactly the t243 hypothesis.

## Limitations

- Binary sha256 values differ from code3's by build-path DWARF (xlt) and link path
  (QEMU); behaviour is measured on this snapshot.
- Serial sha varies between boots (guest timestamps / `holes` count) even though the
  ladder and size match; sha equality is not a valid determinism test here.
- MIPS/insns counter semantics changed with cold chaining; compare wall and
  `opt_jit_ns`, not MIPS, against t242.
- SIGPROF top-15 is unusable under QEMU accel (main-thread `ppoll`); `d_opt_ms`
  intervals are the compile breakdown.
