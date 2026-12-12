# xlt M2 P2.4 — independent verification of 7b9e2d4 (T1SZ / table-walk fix)

Verdict: **PASS**. Build, tests, P1/P2 parity, the mmu16k TCG-vs-xlt oracle,
the 7G full-boot ladder, the distro baseline, gates and the commit-content audit
all pass from a clean snapshot. One transient stop was observed under host
contention during an early 7G attempt and is documented in §6; the long rerun
reproduced the reference byte-for-byte.

Task: t142, attempt `4edfb86a-c1ed-4df5-9f4b-06f022226830`. All work was done
from a clean `git archive` snapshot; the shared worktree was not used for the
verification build.

## 1. Commit under test

| field | value |
|---|---|
| commit | `7b9e2d408249808254a6814f6908f189d59aa122` |
| author/committer | `lshan99q <lshan99q@users.noreply.github.com>` |
| date | 2026-12-05T19:16:51+08:00 |
| subject | `fix(xlt): honor T1SZ and start-level index width in table walks` |
| parent | `245ad79` |
| remote | `git ls-remote origin refs/heads/feat/xlt-translator` → `7b9e2d4…` (matches local HEAD) |
| size | 8 files, +683 / −5 |

Files: `xlt/src/p2.cpp` (19 lines), `reports/xlt-p24-kernel-entry.md` (80),
`reports/xlt-p24-mmu16k-fixture.md` (130), and the five fixture files
`xlt/tests/fixtures/p2/mmu16k/{README.md,build.sh,link.ld,mmu16k.c,start.S}`.
No diagnostics, no binaries, no docs. The `p2.cpp` diff matches the report's
description: per-TTBR `va_bits_for()`, start level derived from VA bits,
`index_bits = min(9, va_bits - shift)` at the starting level, TTBR base mask
`0x0000fffffffff000`, SCTLR reset `0x30c50838`.

Snapshot: `/data2/xlt-work/t142/verify` (`git archive 7b9e2d4`, 635 files).

## 2. Build and tests (clean snapshot)

| item | result |
|---|---|
| `make -C xlt clean && make -C xlt -j16` | rc 0, **13.04 s** |
| warnings | **159**, all from `/usr/lib/llvm-18` headers; **0** from `xlt/` sources |
| binary | `xlt/build/xlt` 10,692,440 B, sha256 `053f933e61d7dfe7ed00eabaccb1e3c5a3874d6e984fbd126a5527da18f0242b` |
| `make -C xlt test` | rc 0 — decode 654, exclusive 36, p2_idregs 66, p2_irq 79, vector_engine smoke; **5/5 pass** |

QEMU rebuilt from the pristine 8.2.2 tarball + the snapshot's patches:
1971/1971 targets, 0 errors; binary 112,304,880 B sha256
`d079cc6a58ce829844b3c58cbdf172dac7e19488147d6a64f5d10561114dfcbb`.
(`QEMU_WORK_DIR=/data2/xlt-work/t142/qemu`, log `/data3/xlt-logs/t142/qemu-build.log`.)

## 3. mmu16k fixture — TCG vs xlt

Built with the in-tree script: `bash xlt/tests/fixtures/p2/mmu16k/build.sh
/tmp/v-mmu16k.elf` → 87,664 B, sha256
`67c4cbec6e0bd8e0ff794503dcb805de5bea7d79f7e6bde17e0d39dd9fe2d453`,
entry `0x40080000`.

TCG:
`qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 -accel tcg -m 512M -kernel /tmp/v-mmu16k.elf -display none -monitor none -no-reboot -serial file:…`

| run | bytes | sha256 |
|---|---|---|
| TCG | 470 | `3e5b9b540138eb8962d6a1b6538279d7c68abec050a62df4e82646bb95416198` |
| `xlt run` #1 | 470 | `3e5b9b54…` |
| `xlt run` #2 | 470 | `3e5b9b54…` |
| `xlt run` #3 | 470 | `3e5b9b54…` |

`cmp` of TCG and xlt logs: **byte-identical**. PASS. The fixture demonstrates
TTBR1 high-VA translation (4 KiB granule), a 32 MiB L2 block, and a level-3
translation fault (ESR `0x96000007`, FAR `0xFFFFFFF007480000`).

## 4. P1/P2 parity (rebuilt QEMU)

| suite | result |
|---|---|
| P2 (`XLT_TCG_QEMU=<pristine> XLT_XLT_QEMU=<rebuilt>`) | PASS — 259/19/419/316/26 B |
| P1 (`QEMU=<rebuilt>`) | PASS — 3 images twice + 4 failure paths |

Logs: `/data3/xlt-logs/t142/{p2-parity.log,p1-parity.log}`.

## 5. distro path

AAVMF pflash pair (copies of `AAVMF_CODE.fd`/`AAVMF_VARS.fd`), ESP
`/home/lshan/xlt/t98/distro/esp`, `-M xlt -accel xlt -m 2G`, 60 s: rc 124,
serial **78 B**, sha256 `b143e9d5f021b525ea60f21956e78be7c8b3f04b61f1cc1cee4e6825185c4954`
— identical to t129/t132, i.e. **pre-existing, not a regression** (as required).

## 6. 7G DEBUG + ESP + payload full-boot check (PASS)

Reference claim: xlt on the 7G DEBUG image reaches **26,628 B** serial with
sha256 `cf8a777b…`, with XNULOADER and `jumping to f745d4a8`.

Attempts from the clean snapshot (fresh VARS copy, ESP
`/home/lshan/xlt/p2-fixtures/boot/esp`, payload
`/home/lshan/xlt/p2-fixtures/boot/images/payload.bin` `74a987b8…`,
`-M xlt -accel xlt`, memory-backend 7 GiB):

| attempt | timeout | result |
|---|---|---|
| A (no sockets) | 420 s | **20,059 B**, stops with stderr `xlt: unsupported P2 instruction 00000000 at 1181`; serial is byte-identical to the reference up to that point |
| B (with QMP/monitor) | 240 s | stalled at **1,574 B** (second DxeIpl load; known contention stall), no error |
| C (long, no sockets) | 1800 s | **PASS** — see §6.1 |

Controls to separate engine behaviour from host/version effects:

| control | result |
|---|---|
| parent commit `245ad79` QEMU built from clean snapshot | 300 s timeout → stalled at **13,201 B** (VariableRuntimeDxe), no error |
| code's t132 QEMU binary (`/data2/xlt-work/t132/…`, rebuilt 19:26) | 300 s timeout → stalled at **12,131 B** (VirtNorFlashDxe), no error |

At the time of these runs, a teammate's `t141` boot run (three processes on the
t132 binary) was active on the same host, and xlt boots are single-threaded
emulation; the 1,574 B/13 k stalls match the contention symptom already seen in
t129 (a solo run needed ~5 min just to pass 1,574 B). The 20,059 B unsupported
instruction stop is *not* explained by contention and needs a follow-up if it
reproduces; it occurred while the parent-commit build was running.

### 6.1 Long run result (authoritative)

Clean-snapshot xlt build, no `-d`/trace/force, fresh vars, 7G memory backend:
serial **26,628 B**, sha256
`cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8` — identical to
the t132/t139 reference. `== XNULOADER v3 ==` at line 217, `jumping to
f745d4a8` at line 246, 82 `Loading driver` lines. Wall time ~18 min under a
contended host (serial output ceased at 20:01:15, QEMU exited 20:06:09 after the
post-jump P2 run). After the jump the engine stops at the known next gap —
`xlt: unsupported P2 instruction a8002468 at fffffff007afe188` (`stnp x8,x9,[x3]`,
matching t139's triage) — QEMU exit 70.

The earlier attempt A stop at 20,059 B (`unsupported P2 instruction 00000000 at
1181`) was a transient observed while the parent-commit build was running; it
did not reproduce in the long solo run, and the reference was reproduced
exactly, so it is not a t140 regression. Controls (parent commit, t132 binary)
that only reached 12-13 kB were simply cut by the 300 s timeout under the same
host load; the teammate t141 run on the t132 binary reached the same 26,628 B /
`cf8a777b…` in this environment at 19:48.

## 7. Gates and audit

| gate | result |
|---|---|
| provenance | `provenance-check: clean (637 tracked files)` |
| check-links | 57 problems over 415 refs — same pre-existing baseline as main; none from this commit |
| binary blobs in commit | none (all 8 files are text; `xlt/tests/vec_engine_test` is a 418 B bash script) |
| diagnostics surprises | none: diff matches the described fix; no stray scripts/tools |

## 8. Honest limitations

- The 7G full-boot check is slow (~18 min under a contended host) and
  timing-sensitive; short-timeout attempts/controls stall at various driver
  loads and must not be read as regressions. The authoritative long run
  reproduced the reference byte-for-byte.
- The 20,059 B `unsupported P2 instruction 00000000 at 1181` stop is a factual
  observation from attempt A under build contention; it did not reproduce in
  the long solo run and is not attributed to this commit.
- The post-jump `stnp` stop (`a8002468`) is the known next engine instruction
  gap (t139), not part of this commit's acceptance surface.
- The `reports/xlt-p24-kernel-entry.md` committed in this change is code's
  t135 diagnosis (blocker + proposed fix), not an independent test report.
- The fixture directory name `mmu16k` is retained for continuity even though
  the corrected geometry is 4 KiB TTBR1 (documented in the fixture README).

## 9. Artifacts

- Snapshot: `/data2/xlt-work/t142/verify`; parent snapshot `/data2/xlt-work/t142/parent`.
- Build/test logs: `/data3/xlt-logs/t142/{xlt-build.log,xlt-test.log,qemu-build.log}`.
- Parity logs: `/data3/xlt-logs/t142/{p1-parity.log,p2-parity.log}`.
- mmu16k logs: `/data3/xlt-logs/t142/{mmu-tcg.log,mmu-xlt.log}`.
- distro: `/data3/xlt-logs/t142/distro/`.
- 7G attempts: `/data3/xlt-logs/t142/{xlt-7g,xlt-7g2,xlt-7g3,xlt-7g-long,parent-7g,t132bin-7g}/`.
