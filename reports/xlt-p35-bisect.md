# xlt P2.5 — P3.5 bisect: the 7G regression starts at commit 1 `8750e30` (t258)

**Answer: C1 = `8750e30` (dedup intra-block SoftTLB probes + coalesce Q/pair vector memory) is the flip point. The pre-P3.5 baseline `b0c6486` still reaches launchd and SIGFPEs (2/2), while C1 早停 3/3, with no launchd and no SIGFPE.**

C2 (`53d4902`) and C3 (`06b1155`) inherit the failure. So code2 should isolate/revert the SoftTLB probe-dedup or the Q/pair memory coalescing in commit 1, not the patch slots (C2) or lazy-flags/hot-register paths (C3).

Date 2026-12-08 · logs `/data3/xlt-logs/t258/` · scratch `/data2/xlt-work/t258/`

## 1. Builds

| Id | Commit | Meaning | xlt sha256 | libxlt sha256 | QEMU sha256 |
|---|---|---|---|---|---|
| C0 | `b0c6486` | pre-P3.5 baseline | `1afea4984404969ea481cb926bd4abc8576166373c58f37683ea24f21ba206d3` (t248 build) | `72eed286fc580d6eacc5b91bd3d4af93afd76314318fe6349cded3014c1c46c2` | `c3682a958fba62b10b63887e5bf6cec72f7783cebf4605e1e5b7f7068331246c` |
| C1 | `8750e30` | + commit 1 | `928074e1b00aab9543d7e6cb537bc3feb3d3801254641331f84a954cc7cfd82d` | `8842571ef5b503a93a52513fe659e0337d7c789eead6de2bc38e6f5bc2cd0607` | `439b7b463dd7833592d9b3e098bee22820b50dd2290435a67dc90b2e6500a82f` |
| C2 | `53d4902` | + commit 2 | `9363b116f5df0751f5d273df984bb28e336950e58d936903582cd64e464c4549` | `4c0f7df8f9e15aa8e8db72f3789c071fd107cf47a02ad7e933a236425fa2177d` | `e6a2ff7355750b12302ea016fe8588747b8738cb303845bc05a9338f5028c909` |
| C3 | `06b1155` | + commit 3 | `c66dbf7a74ba1d7598c2df54dd36b1d7755a94e17940e4c6d3d3dbda493b5d3d` (t257 A) | `f219c83d0898c72a194c67e71b7208d6b669fa1c26714250f02aa5ee73d199a5` | `f9f059b8e4e9127e9a106387f31022b3d3949f596f734089743b3968e35f6dfc` |

C1/C2 were built from their exact commit archives; QEMU was relinked from the t253 build tree with each side's `libxlt.a`, so only the engine differs. Same assets/command as t253/t257: `-M xlt -accel xlt -cpu cortex-a76 -smp 1 -m 7G`, fresh `vars-base.fd`, ESP `/data2/xlt-work/t133/esp`, `payload@0xF0000000`, `bench.sh --timeout 2700`, `XLT_CACHE_STATS=1 XLT_STATS_INTERVAL=10 XLT_HB=1 XLT_HOST_PROF=1`, `-no-reboot`.

## 2. Runs

| Side/run | rc | wall s | serial B | serial sha256 (prefix) | launchd | SIGFPE | engine t s | stop |
|---|---|---|---|---|---|---|---|---|
| C0 r1 | 248 | 120.915 | 8,690 | `534e9674…` | **yes** | **yes (rc 248)** | ~89.9 (mtime) | launchd load attempt, then SIGFPE |
| C0 r2 | 248 | 120.891 | 8,690 | `25ad535f…` | **yes** | **yes (rc 248)** | ~89.6 | same |
| C1 r1 | 0 | 111.805 | 24,116 | `9e91ac7c…` | no | no | ~67 | fetch abort pc=lr=`0x580` |
| C1 r2 | 0 | 112.787 | 24,020 | `0c9c1b3f…` | no | no | 68.084 | fetch abort pc=lr=`0x8` |
| C1 r3 | 0 | 110.286 | 24,009 | `7a065ea4…` | no | no | 66.078 | fetch abort pc=lr=`0x10624dd3` |
| C2 r1 | 0 | 126.116 | 24,041 | `112c081d…` | no | no | 77.760 | fetch abort pc=lr=`0x0000118283a8dd8f` |
| C2 r2 | 0 | 114.312 | 22,867 | `e3f3c752…` | no | no | 69.007 | panic `machine_routines.c:2168 ml_get_interrupts_enabled()==FALSE` |
| C3 r1–r3 | 0 | 112.3 / 112.3 / 112.0 | 24,015 / 24,109 / 24,011 | `770e4ad6…` / `608f0d55…` / `1ab0f023…` | no | no | ≈67.7 / 67.600 / 67.392 | fetch abort at `0x10624dd3` / `0xfffffff31fc0ef70` / `0xfffffff6c6fb2d30` |

Marker ladder identical on all sides (loader ≈33–37 s, jumping ≈34–39 s, darwin ≈37–43 s, pages ≈39–45 s); C0's extra `mac@74 s` marker reflects that only C0 gets past `pages`.

## 3. Judgment

- C0 (2/2) → launchd + SIGFPE, serial 8,690 B, rc 248. The baseline is healthy on this exact recipe.
- C1 (3/3) → early kernel fetch abort at random corrupt targets, 24 KB, rc 0, no launchd/SIGFPE.
- Therefore the flip is **commit 1 `8750e30`**; C2/C3 failing is expected inheritance, not independent evidence.
- The corrupt target `0x10624dd3` appears in C1-r3, C3 runs and in the earlier t251 dump (`x6`), and C2 shows a DAIF assertion — consistent with guest state/memory corruption rather than a deterministic branch bug.

## 4. Recommendation

1. Revert or split `8750e30` first: its two changes are (a) intra-block SoftTLB probe dedup and (b) Q/pair vector-memory coalescing. Test each half with C0's recipe (2–3 fresh runs) — C0 is the oracle (must reach launchd; SIGFPE is expected and out of scope).
2. Until then, C2/C3 bisect points are not independent; do not chase patch slots or lazy flags yet.
3. Keep `next == 0` fatal-halt handling on the separate engine-robustness list.

## 5. Gates & artifacts

- Provenance clean; check-links 57/433 baseline. No binaries committed.
- Reproduce: `bash /data2/xlt-work/t258/runC1.sh t258C1 <n>`, `runC2.sh t258C2 <n>`, `runC0.sh t258C0 <n>` (C0 uses the t248 build).
- Logs: `/data3/xlt-logs/t258/{C0,C1,C2}-r*-serial.log`, `C*-r*-summary.txt`, `attempts-t258*.tsv`, `cmd-t258*.txt`.
