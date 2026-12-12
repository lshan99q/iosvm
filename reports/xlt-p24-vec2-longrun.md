# t156: 7G long run — SIMD batch (t154) kernel progress

Status: **PASS for the task goal** — the SIMD batch moved the kernel past the
`ingcache_zone+0x24` `orr v0.16b` stop; execution now proceeds 16 bytes further and
stops at a new, different instruction (`uminv b1, v0.16b`, vectorized `strlen`). The
run still does **not** reach `pmap_startup`/Darwin/panic; the new blocker and a minimal
repro are below.

## Build under test

| item | value |
|---|---|
| repo | `/home/lshan/iosvm&o`, branch `feat/xlt-translator` |
| HEAD | `8aaefe867ce48e11012b7b54583543a3bc70a5bb` (`docs(xlt): record MMU fix, FP/SIMD batches and kernel-entry milestone`, parent `172d195`) |
| worktree | dirty by design (t154 SIMD batch + t158 scalar-multiply fix + fixtures): 53 changed paths; `M xlt/qemu/build-xlt.sh`, `M xlt/src/{decode,jit,lift,p2,xlt_insn}`, `M xlt/tests/decode_test.cpp`, `A xlt/tests/fixtures/p2/el2trap/*`, untracked `vec.cpp/vec.h`, new fixtures |
| xlt binary | `/home/lshan/iosvm&o/xlt/build/xlt`, sha256 `d1ca3eb1f7378f3b6026d91cb7a27050ccb4877c29ce3c6874ac4c411df5b652` (green tree reported by code; same sha recorded at run start) |
| QEMU | `/data2/xlt-work/t124/qemu-8.2.2-xlt-build/qemu-system-aarch64`, sha256 `79512cba74a2a8ed4692107ca9ec4849548102c1a477459d0978883c5e5f1791`, 112,852,072 B (code-provided green build) |
| host load at start | 7.07 8.01 7.32 (single run, no other xlt QEMU of ours) |

Run start/state: `/data3/xlt-logs/t156/start-green.txt`.

## 7G run

Command (single run, `timeout 1500`, `XLT_HB=10`, 20 ms serial poll):

```
XLT_HB=10 python3 /data2/xlt-work/t156/run_7g_code.py --smp 1 --tag t156-7g3 --mem 7G \
  --timeout 1500 --logdir /data3/xlt-logs/t156
```

QEMU args: `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G -net none`,
DEBUG pflash pair (`QEMU_EFI_64M.fd` + fresh vars), vvfat ESP
(`/data2/xlt-work/t133/esp`), payload `-device loader,file=payload.bin,addr=0xF0000000,force-raw=on`.

| item | value |
|---|---|
| exit code | **70** (engine stop, not timeout) |
| wall | **1101.592 s** |
| serial | **26,628 B**, sha256 `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8` — byte-identical to the deterministic TCG prefix |
| `== XNULOADER v3 ==` | present (25,206 B offset class) |
| `jumping to f745d4a8` | present, line completes at **692.3 s** (serial 26,628 B; timeline `692.297 26628`) |
| heartbeat | 110 × `XLTHB`; flush loop `pc=0xa1005510`, insns **710,457,428 → 728,482,408** over 1060→1090 s; 1100 s at `pc=0xa1005504` (loop exit) |
| stop | **1101.225 s**, `total=735,280,594` P2 instructions (XLTPCDUMP) |
| kernel output | none: no `Darwin Kernel Version`, no `pmap_startup`, no panic |

## Stop analysis (new blocker)

stderr:

```
xlt: unsupported P2 instruction 6e31a801 at fffffff0074655f4
XLTPCDUMP t=1101.225 total=735280594 samples=0 dxe=0000000000000000 kernel=0000000000000000
```

- `0x6e31a801` = **`uminv b1, v0.16b`** (ASIMD across-vector unsigned minimum, byte lanes).
- VA `0xFFFFFFF0074655F4` − kernel image base `0xFFFFFFF007004000` = **kernel +0x4615F4**.
- Nearest Mach-O symbol: **`_strlen+0x34`** (`_strlen` at `0xFFFFFFF0074655C0`); this is the
  vectorized `strlen` zero-byte scan (`uminv` folds 16 bytes, then `fmov`/compare).
- This is 16 bytes past the previous blocker `0xFFFFFFF0074655E4` (`0x4ea11c00`
  `orr v0.16b, v0.16b, v1.16b`, t152 stop), so the t154 SIMD batch **did** clear the
  `ingcache_zone+0x24` stop and advanced kernel PC by 0x10 before hitting the next
  unimplemented vector op.

## Minimal repro

`/data2/xlt-work/t156/uminv/{start.S,link.ld,build.sh,uminv.elf}` (simple asm ELF,
CPACR_EL1.FPEN=3, semihosting print; vector `{05 03 07 11 20 03 40 01 09 0a 0b 0c 0d 0e 0f 10}`,
`uminv b1,v0.16b`, check `b1 == 0x01`):

| run | result |
|---|---|
| ELF | 66,608 B sha256 `e13b5ea24a309ba1211028a48533c8d93abcc2c58a6715d1a3425f3e5c4da7ec`, entry 0x40080000 |
| TCG | `uminv-start` / `uminv-ok` (b1 = 0x01) sha256 `45d5703d954b038ec644a3d9ee9713f0425cf7a5fd024cc8605a58f2a79d64d9` |
| xlt JIT | `uminv-start` then `xlt: unsupported instruction at 0x0000000040080024` (rc71) sha256 `9071db20db7a50ce41c311c3592342d6cab892db1bae504a38cd8fbcde389653`; stderr sha `60d807f8b7a2ecd7fd5be36b6c757eb02e870893ca3f7eaa1d09cff6698a4473` |
| repro command | `clang --target=aarch64-unknown-elf -O2 -ffreestanding -nostdlib -fno-pic -fno-stack-protector -march=armv8-a+simd -mno-outline-atomics -fno-asynchronous-unwind-tables -fuse-ld=lld -Wl,-T,link.ld -Wl,--build-id=none start.S -o uminv.elf` |

So the engine-side gap is exactly `uminv` decode/execute (vector reduction); no memory
corruption or timing issue is involved at this stop.

## Acceptance checklist

| criterion | result |
|---|---|
| serial passes 26,628 B prefix with sha `cf8a777b…` | **passed** (byte-identical) |
| kernel entry / `jumping` present | **passed**, line at 692.3 s |
| passes kernel `+0x4615E4` `orr v0.16b` | **passed** (next stop +0x10) |
| `pmap_startup` / Darwin / panic | **not reached** |
| new stop PC/encoding/disasm/offset | **reported**: `_strlen+0x34`, `6e31a801` `uminv b1,v0.16b` |
| minimal repro | **provided** (fixture above, TCG vs xlt) |

## Next for code

Implement ASIMD across-vector reductions used by the kernel's optimized libc:
`uminv`/`umaxv`/`sminv`/`smaxv` (B/H/S lanes) and likely `addv`, plus the
`fmov wN, bM` / `umov` extract they pair with (verify with the repro above and a
second fixture covering `umaxv`/`sminv`). After that the next 7G run should at least
pass `_strlen` and proceed into `pmap_startup`/first kernel print; rerun with the same
command once the tree is green.

## Artifacts

- `/data3/xlt-logs/t156/`: `start-green.txt`, `serial-t156-7g3.log`,
  `timeline-t156-7g3.tsv`, `err-t156-7g3.log`, `rc-t156-7g3.txt`,
  `command-t156-7g3.txt`; earlier interim build evidence `serial-t156-7g2.log`
  (15,197 B assert run, superseded by the green binaries), `start.txt`, `state.txt`.
- Repro: `/data2/xlt-work/t156/uminv/` (`uminv.elf`, `tcg.out`, `xlt.out`, `xlt.err`).
- Runner: `/data2/xlt-work/t156/run_7g_code.py` (7G, XLT_HB=10, `-M xlt -accel xlt`).
- Gates: `python3 tools/provenance-check.py --root .` → clean (652 tracked);
  `python3 tools/check-links.py` → 57 pre-existing problems over 416 refs (baseline).

## Appendix: t159 batch-3 QEMU 7G rerun (2026-12-06)

After the ASIMD batch-3 tree went green (new QEMU sha `a6abafef…`), code2 ran the
same 7G DEBUG+ESP+payload command again. The serial log of that run is
`/data3/xlt-logs/t159/serial-7g.log`:

| property | value |
| --- | --- |
| size | 26,628 B |
| sha256 | `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8` |
| mtime | 2026-12-06 11:30:49 +08:00 |
| XNULOADER | line 217 |
| `jumping to f745d4a8` | line 246 (last line of file) |
| `pmap_startup` / Darwin / panic | not reached |

The serial is byte-identical to the `t156-7g3` run above (same prefix hash and
the same 26,628 B end at the jump line), so the batch-3 QEMU does not change the
observable path: the kernel still has not produced any serial output after the
jump. Per code2's run report, the engine stop is the same instruction as in
`t156-7g3` — `xlt: unsupported P2 instruction 6e31a801` (`uminv b1, v0.16b`) at
kernel `+0x4615F4`. (The t159 directory only preserves the serial log; its
`err-7g.log` is empty, so the stop/rc detail comes from the detailed `t156-7g3`
trace above plus code2's run summary — the serial hash independently confirms the
identical boot prefix.) This keeps the blocker and next step unchanged: implement
the ASIMD across-vector reductions before the next 7G rerun.
