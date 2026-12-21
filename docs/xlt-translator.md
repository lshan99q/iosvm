# XLT: the project's own cross-architecture translator

> Status: **M1 complete and independently verified** (2026-11-28, `feat/xlt-translator`); the
> numbers in [Benchmark results](#benchmark-results) are from
> [`reports/xlt-m1-report.md`](../reports/xlt-m1-report.md) (verdict PASS). **M2/P1 is delivered**:
> `-accel xlt` and the `-M xlt` machine run bare-metal images with byte-identical TCG parity,
> verified in [`reports/xlt-m2-p1-report.md`](../reports/xlt-m2-p1-report.md). **M2/P2.1 (stage-1
> MMU), P2.2 (exceptions) and P2.3 (GICv3, timer and interrupts)** are also in the branch
> (`601930d`, `01523b6`, `23ab73e`), with their own oracle parity; see
> [M2/P2: stage-1 MMU and exceptions](#m2p2-stage-1-mmu-and-exceptions). **M2/P2.6** added SIMD
> registers and real q-access loads/stores in `d242ccf`, independently verified as PASS in
> [`reports/xlt-t72-simd-verify.md`](../reports/xlt-t72-simd-verify.md) — see
> [M2/P2.6: SIMD registers and q accesses](#m2p26-simd-registers-and-q-accesses). **M2/P2.3** gained
> the GICv3 level-triggered interrupt lifecycle in `5d1ef19`, verified against the t117 TCG oracle.
> P2.4's machine devices (`714adcd`) carry the DEBUG firmware through DXE core and the driver load
> phase, and after `3298307` (EL1t SP bank preserved across JIT regions) the M0 2G DEBUG boot
> reaches the UEFI shell — `Shell> ` at **24,974 B**, byte-identical in two independent runs, with
> 77 driver loads and zero `ASSERT`/`STACK FAULT`/`Synchronous Exception`
> ([`reports/xlt-p24-el1t-verify2.md`](../reports/xlt-p24-el1t-verify2.md), t129). The earlier
> corruption stops (10,263/9,941 B pool/handle asserts, 10,406/10,550 B protocol-node stop,
> 14,291 B/`0xBFD2CEF4`) are superseded. The real payload chain now boots on `-M xlt`: EDK2 → ESP →
> XNULOADER → XNU; the kernel enters at 839.88 s (t152), the SIMD batches carry it through `orr`/
> `uminv`/`ldr q1`, and **the P2.4 gate is met (marker-scoped)** on `e0b4383`: three fresh 7G runs
> reach `pmap_startup`/`vm_page_bootstrap` with no pre-marker engine trap
> (1,488.7/1,648.1/1,540.9 s; serial 29,761–30,968 B;
> [`reports/xlt-p24-gate-verification.md`](../reports/xlt-p24-gate-verification.md)). The guest now
> receives undefined instructions as EC 0x00, PAN/SPAN is modelled, and the CASP trap is passed in
> `ac3f3a2`; the UADALP site at kernel `+0x9A233C` is passed too, and the ladder has since cleared
> `thread_func+0x18` (t238's SBFX/SBFM fix `b0c6486`) and the later UDIV/SP-bank stops. **P2.5
> reached PID1 exec parity**: on `09e11aa` (stage-1 root-table alignment) three fresh 7G runs
> climb the same ladder as TCG — `BSD root: md0` → `hakios: exec pid=1 /sbin/launchd` → the
> TCG-identical `panic(errno 8 @kern_exec.c:7161)` → `Stackshot` → `== END OF LOG ==` — in 115–116 s
> with serial 34.0–34.6 kB and exactly one `far=0x4000` fault (the unpatched engine livelocks at
> 27,719 faults, rc 124). **p36 merged (`e2dc314`)**: cold 7G 175 s / serial 34,883 B vs warm 101 s
> (`opt_jit` 71.5→2.9 s), both ending at the same `exec launchd` + errno-8 panic
> ([`reports/xlt-p36-verify2.md`](../reports/xlt-p36-verify2.md)). **The SMP scaffolding is on
> `main`** (`e76bdad`…`a30c3c8`, docs `870d680`): `-smp 1` EDK2 reaches `Shell>` at 512M/1G/2G
> (1,354 B), 7G `-smp 1` reaches launchd errno 8 in 108.7–116 s, and `-smp 2/4` do not regress;
> F1 (VA-as-PA) and F2 (one-vCPU GICR_TYPER) are fixed. **EL1t demand faults are retried on the
> `491b1f7` branch** (t331–t333: 7G `-smp 1` 5/5 at 34.1–34.6 kB in 102.9–106.2 s), but that
> commit is not in the merged `5f60c1b` tree; t349 cleanly re-verified the merged tree as 1 PASS
> (107 s, 34,497 B) plus one flake (127 B), with the distro Shell at 1,354 B (`df7c6c32…` on
> t333, `d476c2f9…` on t349, seed-dependent). `-smp 4` still early-stops at ~10.9–11.4 kB
> (~30 s). The 12G `-smp 1` run panics in the IPC hash path (`ipc_hash.c:286`) without reaching
> home, so the home-screen gate remains unclaimed (see **Final P2.5/P3 state** below). See
> [M2/P2.5: launchd and home-screen parity](#m2p25-launchd-and-home-screen-parity-p251-reached),
> [M2/P2.4: firmware bring-up](#m2p24-firmware-bring-up-gate-met) and
> [`xlt/qemu/p2/P2.5-STATUS.md`](../xlt/qemu/p2/P2.5-STATUS.md). The EL0/EL1
> interrupt path and `CNTPCT_EL0` are independently verified at `274136f`. **P3's execution fast
> path is in**: merged `822fb55` adds the JIT-MMU safety net, the keyed code cache and the inline
> SoftTLB; the measured 7G run on `b93cf17` reaches `pmap_startup` in 121.2 s with the default JIT
> (wall 161.645 s, 4.625 MIPS) — 10.90× faster than the P2 baseline, still 10.19× slower than
> TCG (the `vm_kern.c:1259` panic that run hit was fixed by `b0c6486`). See
> [P3: the JIT-MMU, code cache and SoftTLB fast path](#p3-the-jit-mmu-code-cache-and-softtlb-fast-path).
> The rest of M2 is staged in
> [`xlt/qemu/p2/PLAN.md`](../xlt/qemu/p2/PLAN.md).

> **Final P2.5/P3 state (`5f60c1b`).** The `p25` line (`8cd11c3`) is merged into
> `feat/xlt-translator` (`9d09af6`, docs `5f60c1b`; clean verification **t349**,
> [`reports/xlt-p25-integ-verify.md`](../reports/xlt-p25-integ-verify.md)). The ladder is
> EDK2 → XNULOADER → Darwin → `pmap_startup` → MAC framework → BSD root → `launchd`. 7G
> `-smp 1` reaches the TCG-identical `launchd` errno-8 panic (`kern_exec.c:7161`) in **107 s**
> with serial **34,497 B** (`fffab2f4…`), plus **one flake** (127 B, `Synchronous Exception at
> `0x1FF845F80`). 12G `-smp 1` reaches the launchd exec and panics in the IPC hash path —
> `ipc_hash.c:286: entry == &table[index]` (caller `0xfffffff007aed1c0`) — so there is **no
> `frames`/home marker**. The earlier 22.9 s/18.0 s home timings and 35.8×/70× speedups had no
> supporting artifact and are withdrawn; the only home records are TCG's 12G references
> (+817 s `-smp 4`, +1,260 s `-smp 1`). The benchmark suite stays **10.1×** over TCG. Open
> items: the 12G launchd-exec IPC panic, multi-vCPU PSCI bring-up (MPIDR Aff0 fix, t356), and the
> 12G screenshot (black because the run never reaches home) — see
> [open items](#open-items-p25p3-final). (`FMINNM`/`FMAXNM` are implemented and oracle-verified
> in `6ad8c72`; only unreachable FP16/PAN forms remain unimplemented.)

> **Status update (2026-12-11).** P3's 7G benchmark now measures **35.8×** (xlt 22.9 s vs TCG
> 817.4 s); the 12G first run under `boot.sh` (TCG 819.0 s / xlt 17.9 s) is kept as a historical
> number and not counted in the 35.8× 7G baseline. The 817.4 s / 22.9 s artifacts still need
> review before delivery (see §21.1); until confirmed they are not the sole basis for the claim. Cold 7G boot is **121–122 s** with
> `XLT_LOOP_HOT` defaulting to 0 (the previous default of 2 gave 276 s, of which opt_jit was
> 163 s and promotes 4,999). The persistent JIT code cache (`XLT_CACHE`) brings 7G from 119.7 s
> to **42.6 s**, pmap from 39.1 s to **16.5 s** and opt_jit from 52.8 s to **2.5 s** — startup is
> JIT-compile bound rather than execution bound (at `XLT_LOOP_HOT=2`, opt_jit is 59 % of wall).
> On 12G `-smp 1`, launchd now `exec`s successfully and runs for about **270 s**, stopping at a
> SIGSEGV after `shared_region check_np → vm_shared_region_start_address() failed`
> (`ec=0x24 iss=0x5 pc=0x100cfbeac far=0x8`); serial is 38,323 B including `== END OF LOG ==`.
> TCG prints the same ENOMEM but recovers, so the earlier "12G never reaches launchd" conclusion
> is void. The QEMU main loop sleeps to the nearest timer deadline (`XLT_IDLE_US`, default
> 20 µs, patch 0004) instead of a fixed 200 µs.

XLT — `xlt` on the command line and in the tree — is our own dynamic translator. It executes
AArch64 guest code on an x86-64 host by translating it a region at a time, then caching the host
code so repeated execution runs as native code. TCG is QEMU's translator and stays the reference
implementation: XLT exists to find out how much faster a translator can be when it is built for
this one guest — one CPU model, one machine, one boot path — instead of for every target QEMU
supports.

M1 is the in-tree engine, its tests and its measurements. M2 puts the engine behind `-accel xlt`
in QEMU; the design for that, including the hooks it needs and the metrics it must meet, is the
[accelerator design](../xlt/qemu/INTEGRATION.md).

## Why: where TCG's time goes

The thing to beat is not TCG's translator, it is TCG's dispatch. A `perf` profile of QEMU 8.2.2
during the real boot (two 60 s windows, the boot takes about two minutes and reaches the `lsd`
stage) attributes host CPU like this:

| host CPU | symbol | what it is |
|---:|---|---|
| 6.8–7.9% | `helper_lookup_tb_ptr` | TB dispatch / chaining lookup |
| 4.1–6.6% | `qht_lookup_custom` | TB hash-table lookup |
| 2.8% | `cpu_get_tb_cpu_state` | per-TB CPU state / environment computation |
| 1.3–1.8% | `tlb_set_page_full`, `arm_cpu_tlb_fill` | soft-TLB fill |
| 1.6% | `get_page_addr_code_hostp` | code-page address translation |
| 1.0% | `qemu_ram_block_from_host` | RAMBlock lookup |
| 0.7% | `g_hash_table_lookup` | generic hash lookup |
| 0.6% | `probe_access_full_mmu` | memory-access probe |
| 0.5% | `object_dynamic_cast_assert` | QOM runtime type check |
| **3.4%** | `helper_simd_tblx` | NEON `TBL` via helper (Apple libc's SIMD memcpy/strlen) |
| 0.5–1.0% | `helper_neon_*`, `helper_ld*_mmu`, `helper_dc_zva` | NEON, memory, cache-maintenance helpers |
| **0.44%** | `tcg_gen_code` | the translator itself |

The summary of a longer analysis in the full design document: translation is **not** the boot
bottleneck (0.44%); the cost is that every guest instruction runs behind TCG's dispatch, address
translation and helpers — the design document puts dispatch and memory machinery at **20–25%** of
host CPU together, with the dispatch path alone (`tb_find`/`lookup_tb_ptr`/`qht`/
`cpu_get_tb_cpu_state`) at **11–15%** and NEON helpers at **3–4%**. Summing the memory rows above
(soft-TLB fill, code-page translation, RAMBlock and hash lookups, probe and load helpers) gives
roughly 6–7%. Another 2.8–3.0% is the host kernel writing back dirty pages of the guest RAM file,
a memory-backend choice rather than a translator cost.

So the useful moves are the ones XLT makes: a region is entered with no table lookup, guest memory
access is one host access, and translation happens once per region instead of once per basic block.
Accelerating TCG's translation loop by 10× would not touch the other 20%.

## M1 scope

In scope, and what this document covers:

- an ELF loader for static AArch64 images (`xlt run <elf>`), with semihosting input/output;
- the decode → lift → JIT pipeline: capstone 4 → an architecture-neutral instruction model →
  LLVM IR → host code through LLVM 18's LLJIT at `-O2`;
- a block cache keyed by guest PC, statistics counters, and unit tests;
- a bare-metal benchmark image (`xlt/bench/`) that runs unchanged under TCG and under XLT, so the
  two engines can be compared instruction for instruction and cycle for cycle.

## Architecture

```
 guest ELF ──► loader ──► flat 256 MiB RAM window at 0x40000000
                              │
              pc ─────────────┤
                              ▼
 dispatcher (engine.cpp) ──► block cache ──hit──► host function (BlockFn)
                              │ miss                    │
                              ▼                         │ returns next guest PC
                    decoder (capstone 4)                │ or sets CpuRegs::halted
                              ▼                         │
                    lifter (LLVM IR)                    │
                              ▼                         │
                    LLJIT (LLVM 18) ────────────────────┘
```

- **ELF loader** (`engine.cpp`): accepts `ELF64`, `EM_AARCH64`, `ET_EXEC` only. Every `PT_LOAD`
  segment is copied into a zeroed 256 MiB host allocation, so BSS is zero by construction; the
  initial stack sits 16-byte aligned near the top of the window, the loader refuses an image that
  would overlap it, and `RunOptions::entry` defaults to the ELF entry point.
- **Decoder** (`decode.cpp`): one instruction word plus its guest address becomes one `xlt::Insn`
  (`xlt_insn.h`). PC-relative operands are normalized to absolute guest addresses; an instruction
  the M1 lifter does not handle is still decoded, with `unsupported` set, so the engine can
  diagnose it instead of looping. No capstone type escapes this layer.
- **Lifter** (`lift.cpp`): a region becomes one LLVM function `g<entry_pc>`. The guest register
  file lives in allocas promoted by mem2reg; `sp`, `pc` and the packed `nzcv` word live in
  `CpuRegs` at field offsets the lifter computes with `offsetof`. Host helpers called from
  generated code are `xlt_bad_mem`, `xlt_unsupported`, `xlt_semihost` and `xlt_cntvct`.
- **JIT** (`jit.cpp`): an LLJIT wrapper, `-O2` by default (`XLT_OPT=0|1|3` overrides). Every module
  gets a fresh analysis-manager set and `PassBuilder`, because a long-lived `ModuleAnalysisManager`
  caches results keyed by pointers that ORC recycles — the crash the prototype hit. `get()`
  reports translate and opt/JIT times.
- **Dispatcher** (`engine.cpp`): a direct-mapped cache of 8,192 entries from guest PC to `BlockFn`
  (slot `(pc ^ (pc >> 12)) & 0x1fff`). A hit calls the block; a miss translates and installs the
  region, then calls it. The loop stops when the guest halts (semihosting `SYS_EXIT`, or
  `CpuRegs::halted`) or when `RunOptions::max_instructions` is reached; `Stats` counts blocks and
  instructions translated and executed.
- **Semihosting**: `HLT #0xf000` calls the host's Arm semihosting implementation. M1 implements
  `SYS_WRITE0` (0x04, to stdout) and `SYS_EXIT` (0x18, sets `halted` and `exit_code`); any other
  call halts with exit code 1. `cntvct_el0` is emulated from `CLOCK_MONOTONIC` at the 62.5 MHz the
  `virt` machine advertises.

The public surface is deliberately small: `Engine::load()` maps the image, `Engine::run()`
translates and executes it, and `regs()`/`stats()` expose the result (`xlt/src/xlt.h`). The CLI
adds `--stats`; `--version` prints `xlt 0.1`.

## Regions and lazy flags

A **region** is a straight-line run of at most 256 instructions with internal basic blocks for
direct branches. It ends at the first instruction that cannot fall through — `BL`, `BLR`, `BR`,
`RET`, `HLT` — or at the region-size cap. The generated function returns the next guest PC; the
dispatcher decides whether to call it again, so control flow never leaves the translated world
except through the return value or a helper.

The region is the unit of translation and caching for a reason: it is large enough that
translation, IR verification and LLVM optimisation are amortised over hundreds of guest
instructions, and small enough that a miss costs milliseconds and a retranslation after an
invalidation touches little code. In the benchmark the whole image is 11 regions and 509 translated
instructions, executed 343.9 million times.

**Flags are lazy inside a region.** `NZCV` is not read back from the guest word on every use. The
lifter keeps four `i1` values (`N`, `Z`, `C`, `V`) for the current flag state: a flag-writing
instruction computes them and packs them into the guest `nzcv` word (`setFlags`), while a
conditional or a later flag read consumes the four `i1`s directly; a region that reads flags
before writing them unpacks them from the word once, on demand (`ensureFlags`). The packed layout
is the architectural one — bit 31 `N`, 30 `Z`, 29 `C`, 28 `V` — the same constants `kN`…`kV` in
`xlt.h`, so the boundary to the dispatcher and to tests needs no conversion. A guest that samples
the word (a debugger, or the next region) always sees the architectural value, because every
flag-writing instruction updates it.

Flags cross region boundaries through that packed word. Carrying the four `i1`s across a boundary
would need a second entry point in `BlockFn`; M1 does not plan one.

## Memory fast path

Guest memory is one flat 256 MiB window mapped at `0x40000000` (`kRamBase`/`kRamSize` in
`lift.h`). The loader copies the ELF's `PT_LOAD` segments into a host allocation, zero-fills BSS by
construction, and places the initial stack near the top of the window. The generated code embeds
the host pointer to that allocation at translation time, so a guest load or store is one host load
or store plus a bounds check against the window; a miss calls the noreturn `xlt_bad_mem` helper
(exit code 70) instead of corrupting host memory.

This is exactly the "memory fast path" the accelerator design needs, in its simplest possible
form: guest virtual address = host address, no MMU, no TLB, no fault path. M1 can afford that
because the benchmark image is freestanding and static. M2 replaces the flat window with QEMU's
`virt` RAM region, a software TLB built on `get_phys_addr()`, and `address_space_rw()` for
everything that is not RAM — H4 and H15 in the [accelerator design](../xlt/qemu/INTEGRATION.md).

## Build, run, test

Host dependencies: LLVM 18 development files (`llvm-config-18`), capstone 4, and a C++17 compiler
(`make -C xlt` links `-lLLVM-18 -lcapstone -lpthread -ldl -lz -ltinfo`). Nothing is vendored.

```
make -C xlt                       # builds xlt/build/xlt
make -C xlt test                  # decode tests + xlt/tests/run_tests.sh; zero tests is a pass
xlt/build/xlt run <elf> [--stats] # execute a static AArch64 image
xlt/build/xlt --version           # prints "xlt 0.1"
```

Exit status: the guest's semihosting exit code on success; 1 when the engine fails (bad ELF,
unsupported instruction); 2 on a command-line mistake. `make -C xlt clean` removes `xlt/build/`,
including a built benchmark image.

`make -C xlt test` runs five test programs: `decode_test` (613 checks over the instruction forms
the lifter supports), `exclusive_test` (36 checks for the exclusive monitor), `p2_idregs_test` (66
checks for the ID-register/sysreg model), `p2_irq_test` (79 checks for the engine GIC/device-IRQ
ABI) and the `vec_engine_test` shell smoke, which builds the SIMD fixture and runs its q-access
image. `xlt/tests/run_tests.sh` executes every `*_test` binary in `tests/` and `build/tests/`.

The benchmark is a separate, self-checking harness:

```
cd xlt/bench
./build.sh                        # clang --target=aarch64-unknown-elf, freestanding, lld
./run.sh                          # TCG baseline, then XLT if xlt/build/xlt works
./run.sh --skip-xlt               # baseline only
```

`run.sh` runs the same ELF under `qemu-system-aarch64 -M virt -accel tcg` and under `xlt run`,
compares every checksum, and prints per-test ticks, milliseconds and the speedup
(`tcg_ticks / xlt_ticks`). Its dependencies and exact commands are in
[`xlt/bench/README.md`](../xlt/bench/README.md).

**Reproducing the final state (`5f60c1b`).** Rebuild QEMU from the branch first — `-M xlt` and
`-accel xlt` must come from a QEMU built by this tree, because an older binary silently rejects the
current device and sysreg set:

```
make -C xlt test                            # decoder, lifter, JIT and engine regressions
xlt/qemu/build-xlt.sh                       # pristine 8.2.2 + xlt/qemu/patches → QEMU and libxlt
xlt/qemu/p2/run.sh --engine xlt --only p1   # P1 smoke (accelerator/machine wiring)
xlt/qemu/p2/run.sh --engine xlt --only p2   # P2 parity fixtures (MMU, exceptions, GIC, timers)
```

`run.sh` takes the QEMU path from `XLT_XLT_QEMU`, whose default points at an older build; export the
path printed by `build-xlt.sh` before running the P1/P2 matrices. The 7G and 12G payload runs use
the `boot.sh` recipe recorded in
[`reports/xlt-p25-12g-tcg-oracle.md`](../reports/xlt-p25-12g-tcg-oracle.md). The QEMU main loop
sleeps until the nearest timer deadline instead of polling on a fixed interval: `XLT_IDLE_US`
defaults to **20 µs** (patch 0004), replacing the fixed 200 µs sleep.

## Benchmark results

Five workloads — `alu64`, `memcpy`, `hash`, `ptrchase`, `indcall` — each a fixed amount of work
with an architecture-independent checksum. Guest time is measured with `cntvct_el0`, 62.5 MHz on
this `virt` machine, so one tick is 16 ns and `ms = ticks / 62500`; XLT emulates the counter from
the host's monotonic clock, so both engines are timed with the same counter. A run is valid only
if every checksum matches.

Median of three runs per engine, the same image (`bench.a64.elf`, 69,224 bytes, sha256
`d28c71ecd46ccd5ed9b0a24ddccdf407044900dc45d1618f52afd5e3fd643113`), TCG at
`-accel tcg,tb-size=1536`, on the shared 32-thread build host (1-minute load average 3.63–5.93 across the
runs):

| test | TCG ticks | TCG ms | XLT ticks | XLT ms | speedup | checksums |
|---|---:|---:|---:|---:|---:|---|
| `alu64` | 11,471,737 | 183.55 | 5,913,344 | 94.61 | 1.94× | match |
| `memcpy` | 146,777,774 | 2,348.44 | 963,724 | 15.42 | 152.30× | match |
| `hash` | 135,556,594 | 2,168.91 | 14,030,879 | 224.49 | 9.66× | match |
| `ptrchase` | 131,371,870 | 2,101.95 | 12,565,482 | 201.05 | 10.45× | match |
| `indcall` | 15,914,586 | 254.63 | 9,977,442 | 159.64 | 1.60× | match |
| **total** | **441,092,561** | **7,057.48** | **43,760,955** | **700.17** | **10.08×** | **5/5** |

The three TCG/XLT pairings give 9.83×, 10.19× and 10.42× overall; the table is the median-based
pairing. On the final `5f60c1b` branch the same suite measures **10.1×** overall. Every individual test is at least 1.57× faster in every pairing, and every checksum
matched in every run of both engines (3 TCG + 3 XLT): `alu64` `0x067a3bf250fa984e`, `memcpy`
`0x13fbe40bf4180000`, `hash` `0x0000006a1365d0c6`, `ptrchase` `0x000003d094fd9544`, `indcall`
`0xc2a86d1e196c073f`.

The engine counters from the same runs explain the shape: wall clock 867–875 ms, of which 4.1 ms
was translating and 194–195 ms was LLVM optimisation and JIT of the 11 regions; 16,000,014
dispatches executed 343,894,262 guest instructions. The CPU-time speedup is 10.08× while the
wall-clock speedup is 7.87–8.33×, because XLT pays the compile before it runs — the trade the
accelerator design removes with caching and background compilation (P3).

TCG's translation-cache size does not move the comparison: a separate panel over
`tb-size` 384 / 1536 / 4096 MB put TCG's mean total at 6.93 / 6.85 / 6.97 s, inside the
run-to-run spread, with identical checksums. An earlier three-run TCG baseline is recorded in
`xlt/bench/RESULTS.md`; it agrees with the verification run within about 1%.

## What M1 does not do

- **No QEMU integration in M1 itself.** The engine runs ELF images as a host process; the
  accelerator that puts it behind QEMU is a separate milestone and is delivered as M2/P1 (next
  section).
- **No MMU, exceptions, interrupts, system registers or MMIO.** A guest that touches any of them
  stops at the unsupported path. This is why the benchmark is a freestanding image and not
  firmware.
- **No NEON/SIMD, no floating point, no atomics/LSE** in the M1 engine; the P2 accelerator adds
  the q-access and FP/SIMD subsets described below.
- **No persistence or AOT.** The block cache lives for one process and is rebuilt every run; there
  is no on-disk translation cache in M1.
- **No self-modifying-code detection**, no multi-threaded execution, no AArch32.
- **Static images only** (`ELF64`, `ET_EXEC`; no shared objects, no loader), AArch64 little-endian
  only, x86-64 host only.

## M2/P1: the accelerator skeleton

The first QEMU milestone is delivered: `-accel xlt` is a real QEMU accelerator and `-M xlt` is a
CPU-less machine that runs the engine. It is deliberately a skeleton — P1 in
[`xlt/qemu/INTEGRATION.md`](../xlt/qemu/INTEGRATION.md), independently verified in
[`reports/xlt-m2-p1-report.md`](../reports/xlt-m2-p1-report.md) (PASS, including a second
verification of the final patch bytes).

**What runs now.** Two freestanding AArch64 fixtures and the earlier `qemu-smoke` image execute
under `-M xlt -accel xlt -cpu cortex-a76`, print over the PL011, and shut down through PSCI
`hvc #0`. Serial output is byte-identical to the TCG baseline
(`-M virt -accel tcg -cpu cortex-a76`) and identical across repeated runs. The accelerator owns
guest startup (`AccelClass::setup_post` starts the dispatcher thread); `-M xlt` without `-accel xlt`
fails with `-M xlt requires -accel xlt`.

**Exact commands.** Host dependencies are the same as M1 plus QEMU's build tools (ninja, GNU patch,
rsync) and a writable `/home/lshan/xlt` (override with `QEMU_WORK_DIR`):

```sh
xlt/qemu/build-qemu.sh        # pristine QEMU 8.2.2 tree + smoke baseline
xlt/qemu/build-xlt.sh         # apply xlt/qemu/patches/*.patch, build libxlt.a and QEMU
xlt/tests/fixtures/p1/build.sh
QEMU=${QEMU_WORK_DIR:-/home/lshan/xlt}/qemu-8.2.2-xlt-build/qemu-system-aarch64
$QEMU -M xlt -cpu cortex-a76 -smp 1 -m 256M -accel xlt \
      -kernel xlt/build/fixtures/p1/fixture1.elf \
      -display none -serial stdio -monitor none -no-reboot      # prints xlt-p1-fixture1
xlt/qemu/p1/run.sh            # parity + determinism + failure paths; prints run.sh: PASS
```

The second fixture prints
`xlt-p1-fixture2 fr=0x0000000000000090 ram=0x1122334455667788 el=0x0000000000000004`. The full
walk-through is the "Quick start (P1)" section of [`xlt/qemu/README.md`](../xlt/qemu/README.md);
the P1 limits (one vCPU, no MMU/interrupts/GIC/flash, four host-emulated system registers) are in
[`xlt/qemu/p1/NOTES.md`](../xlt/qemu/p1/NOTES.md).

**Measured.** On the 32-thread build host: patched QEMU build 92 s (1,971/1,971 targets, 0
warnings), parity suite ≈1 s, accelerator fixture run 0.05–0.09 s against TCG's 0.05 s — the
micro-fixtures pay JIT startup, so throughput only shows on the benchmark. M1 is unaffected:
`make -C xlt` 25 s, the full test set green (613 decode, 36 exclusive, 66 idregs, 35 IRQ, vector smoke), 5/5 benchmark checksums, overall 9.68–10.02× in the two P1
verification runs (load 5.9–8.5), consistent with the 10.08× table above (load 3.63–5.93).

**What P1 is missing.** No MMU/page tables or exceptions, no interrupts/GIC/timers, no pflash or
virtio-blk, no FDT, no FP/SIMD beyond the q-register accesses added later (P2.6), no atomics/LSE, no DMA or self-modifying-code invalidation, one guest
vCPU, and only four host-emulated system registers. The plan that closes these gaps is
[`xlt/qemu/p2/PLAN.md`](../xlt/qemu/p2/PLAN.md): it grows the custom machine (path A) rather than
trying to make `-M virt -accel xlt` execute — the t15 spike showed that bounded patches can make
QEMU accept that combination but nothing runs, because the accelerator's only execution hook is
`create_vcpu_thread` and QEMU's ARM CPU state is not bridged.

## M2/P2: stage-1 MMU, exceptions and interrupts

P2.1 and P2.2 keep the CPU-less `-M xlt` machine and grow the engine's architectural state:
SCTLR/TTBR/TCR/MAIR/VBAR/ESR/FAR/ELR/SPSR/DAIF/SP_EL0/SP_EL1, 4 KiB-granule EL1 translation with
2 MiB/1 GiB blocks, a 512-entry software TLB, EL0/EL1 PSTATE and SP banks, the synchronous vectors
for EL1h (`VBAR+0x200`), EL1t (`VBAR+0x000`) and EL0 (`VBAR+0x400`), SVC, lower-EL data aborts, ERET
validation and PSTATE.IL, and real
HLT semihosting. The QEMU machine mirrors the sysreg block and takes the BQL only around MMIO; the
guest thread runs without it.

`xlt/qemu/p2/run.sh` compares TCG and xlt byte-for-byte: P2.1 MMU (259 B), semihosting (19 B),
P2.2 exceptions (419 B) and P2.3 timer/SGI (316 B) are identical, and the same images run through
`xlt run` with the same stdout and exit 0. P2.2's oracle covers `svc #0x42`
(`esr=0x56000042`), a lower-EL permission data abort (`esr=0x9200000f`), DAIF round-trip and an
illegal-ERET trap (`esr=0x3a000000`, IL=1). P2.3's oracle covers `CNTFRQ=0x3b9aca0`, three EL1
timer ticks with `ISTATUS=1`, a self SGI, and `HPPIR1/RPR` after EOI. Fixtures and hashes are in
[`xlt/qemu/p2/NOTES.md`](../xlt/qemu/p2/NOTES.md).

### M2/P2.2: exceptions and privilege

The second P2 step (`01523b6`) turns the engine from "EL1 code with a fault handler" into a
two-privilege-level machine. The register-level detail — vector offsets, PSTATE/SPSR bit layouts,
ESR/ISS encodings, DFSC codes — is in
[`xlt/qemu/p2/ARM-DETAILS.md`](../xlt/qemu/p2/ARM-DETAILS.md); this section is the contract the
engine implements.

**Execution state.** PSTATE carries M[3:0] (EL0t/EL1t/EL1h), DAIF, NZCV, SPSel and IL; SP_EL0 and
SP_EL1 are separate registers and the active one is selected by `SPSel`. `msr spsel`,
`msr daifset`, `msr daifclr` and `mrs daif` work, and `eret` restores PC, NZCV, DAIF, SPSel and the
SP bank from ELR_EL1/SPSR_EL1. EL0 entry is done by `eret` with a user SPSR — the fixtures use
`SPSR=0x3c0` (EL0t, DAIF masked).

**Synchronous entry.** An exception from EL0 vectors through `VBAR_EL1 + 0x400` (lower AArch64,
synchronous); an exception taken in EL1 with `SPSel=1` uses `VBAR_EL1 + 0x200` (current EL with SPx); one taken
in EL1 with `SPSel=0` (EL1t) uses the current-EL SP_EL0 slot at `VBAR_EL1 + 0x000`.
Entry writes ELR_EL1 (the trapping instruction or the next one, per trap), SPSR_EL1 (the old PSTATE),
ESR_EL1 (syndrome), FAR_EL1 (for aborts), selects EL1h, masks DAIF and makes SP_EL1 active; `eret`
validates the target EL/`nRW`/M fields, and an invalid SPSR sets PSTATE.IL instead of branching.

**Traps the P2.2 oracle exercises.**

| Trap | Encoding | Notes |
|---|---|---|
| `svc #0x42` from EL0 | EC `0x15`, ISS = the 16-bit immediate → `ESR=0x56000042` | `ELR_EL1` points *past* the SVC; taken even with DAIF masked (SVC is synchronous, not maskable) |
| Lower-EL data abort | EC `0x24`, WnR/FSC in ISS → `ESR=0x9200000f` | permission fault, level 3 (FSC `0xf`), `FAR=0x40203000`; the handler repairs the L3 entry, does `tlbi`/`dsb`/`isb` and retries the load (`recovered=0xfeedfacecafebeef`) |
| Illegal-ERET state | PSTATE.IL=1 → next fetch raises EC `0x0e` → `ESR=0x3a000000` | the fixture's `eret` targets `SPSR=0x3c9` (M=EL2h, unimplemented); entry records `SPSR=0x1003c5` with IL=1 |
| DAIF round-trip | `msr daifclr #0xf` / `msr daifset #0xf` | observed `0x3c0 → 0x0 → 0x3c0`; DAIF masked suppresses IRQ (P2.3) but not SVC/aborts |

**The AP/XN contract.** Permission bits are `AP[0]` (bit 6, EL0 access) and `AP[1]` (bit 7,
read-only at EL1). In the EL1&0 two-range regime QEMU computes EL1 execute permission as

```text
xn = pxn || (user_rw & PAGE_WRITE)
```

(`target/arm/ptw.c`, `get_S1prot()`), i.e. **any user-writable mapping is execute-never at EL1**.
The P2.2 fixture therefore places EL0 code on a user read-only 4 KiB page (descriptor `0x7C3`),
EL0 stack/data on user-RW pages (`0x743`), EL1 code on EL1-only 2 MiB blocks (`0x701`) and the
probe page on an EL1-only page (`0x703`). The engine implements the same rule, which is what makes
the EL0 `ldr` from `0x40203000` a permission fault rather than a silent EL1 write.

**Oracle and commands.** The fixture is
[`xlt/tests/fixtures/p2/exc/`](../xlt/tests/fixtures/p2/exc); its 419-byte serial output has sha256
`b9eef31443d4fb3e2ef5e9b9cd0ac422ae72bcf369b7687f2124650bf42b6e62`, ends with the marker
`xlt-p2.2-ok`, and is reproducible from the fixture ELF (sha256
`c9b4c53d1ca74104df2695fc405cecaa86c235fbb9e044fe7f52e2a4a6f723ae`). `xlt/qemu/p2/run.sh` diffs
TCG against xlt for all three P2 images (259 / 19 / 419 bytes) and prints `run.sh: PASS`.

### M2/P2.3: GICv3, generic timer and interrupts

P2.3 adds the first asynchronous exception path. The distributor, the redistributor and the CPU
interface live in the engine (`xlt/src/p2.cpp`), **not** as a QEMU device: `TYPE_ARM_GICV3` requires
an `ARMCPU`/`CPUARMState` for its CPU interface (`hw/intc/arm_gicv3_common.c:395,401` calls
`qemu_get_cpu(i)` and `gicv3_set_gicv3state()`; `hw/intc/arm_gicv3.c:403` calls `gicv3_init_cpuif()`,
which does `ARM_CPU(qemu_get_cpu(i))` in `hw/intc/arm_gicv3_cpuif.c:2807`), and the `-M xlt` machine
has no vCPU. Instantiating the device would need a fake ARMCPU; the engine model is the accepted
fallback.

The engine model covers GICD
`CTLR/TYPER/IIDR/IGROUPR/ISENABLER/ICENABLER/ISPENDR/ICPENDR/ISACTIVER/ICACTIVER/IPRIORITYR/ICFGR/IROUTER`,
GICR `CTLR/TYPER/WAKER` plus the SGI-frame enable/pending/active/priority/config registers, and ICC
`SRE/PMR/BPR1/CTLR/IGRPEN1/IAR1/EOIR1/HPPIR1/RPR/SGI1R`. `GICD_TYPER=0x03780007` (256 INTIDs, no
security extensions — a single security state, all interrupts Group 1) and `ICC_CTLR=0x8C00` (5
implemented priority bits, `EOImode=0`) are the resets an EDK2-class guest expects.

Delivery is gated by PSTATE.I, the priority threshold (`priority < ICC_PMR`), `ICC_IGRPEN1.EnableGrp1`
and `GICD_CTLR.ARE` — the engine only takes an interrupt once the guest has enabled the distributor
(`GICD_CTLR.ARE`) and Group 1 (`ICC_IGRPEN1`). The lifecycle model was rewritten in `5d1ef19`
("model GICv3 level-triggered interrupt lifecycle") after the t117 oracle
([`reports/xlt-p24-irq-lifecycle-oracle.md`](../reports/xlt-p24-irq-lifecycle-oracle.md)) showed a
sticky-pending model can deliver one timer expiry twice:

* **Line state is separate from the pending latch.** A device or timer line is a level
  (`gic_line[]`); `ISPENDR` is the latch. An interrupt is pending while `latch || (line && armed)`,
  where `armed` is set only on a 0→1 line transition and cleared by the acknowledge
  (`xlt/src/p2.cpp:168-169`; `gic_pending()` `:180-189`). A level still high after `ICC_IAR1`
  therefore does not re-pend until it deasserts and re-asserts — one delivery per assert window.
* **Acknowledge moves pending to active; EOI clears active.** `ICC_IAR1` clears the latch bit and
  the line's armed bit, marks the INTID active and recomputes `RPR`; `ICC_HPPIR1` reports the
  highest pending ID without acknowledging and skips active IDs; `ICC_EOIR1` clears active and
  recomputes `RPR` (`gic_ack()` `:362-379`, `gic_eoi()` `:381-397`).
* **Timer levels are recomputed, never sticky.** Each dispatch iteration recomputes PPI 30/27 from
  `CNTP/V_CTL` (`enable && !IMASK && now >= CVAL`), so a rearm or disable deasserts the line
  instead of leaving a pending bit that fires again (`timer_update()` `:294-306`).
* **No nested delivery inside a handler.** An IRQ is taken only when `in_exception` is false and
  PSTATE.I is clear (`:1674`), matching the oracle: a second `ICC_IAR1` on a stale line reads
  `0x3ff` and EDK2 returns without EOI.

IRQ entry is `VBAR_EL1 + 0x280` (current EL, SPx) for an EL1h source and `VBAR_EL1 + 0x80` (the
current-EL SP_EL0 slot) for an EL1t source; EL0 IRQs use `+0x480`. In every case the handler runs on
SP_EL1 with DAIF masked. `a27d394` fixed the EL1t case — the handler previously ran on SP_EL0 and
`eret` left the return bank on SP_EL1 — and added the regression that enters EL1t, takes SPI 33,
checks the handler SP and the SP restored after `eret` (`p2_irq_test`, 79 checks).

The oracle behind the model: M0 minimal firmware (2G) 1,152 IRQ windows → 1,152 `IAR1`/`EOIR1` of
`0x1b` (PPI 27), zero spurious `0x3ff`, zero overlapping windows; full DEBUG ArmVirtQemu
(12G+ESP, 10 s) 744 windows → 744 `IAR1`/`EOIR1` of `0x1b` plus **91 spurious `0x3ff`** reads from
EDK2's second-ack path (valid QEMU behaviour — they must not run the handler) and four windows where
the line set and cleared between samples.

**The GICR_WAKER quirk.** The redistributor resets to `0x6`
(`ProcessorSleep` bit 1 | `ChildrenAsleep` bit 2), matching QEMU 8.2.2; firmware writes `0` to clear
`ProcessorSleep` and then polls `ChildrenAsleep` until it drops. The engine mirrors the guest's bit 2
and clears bits 0–1 on every write. The reset value still reports `ProcessorSleep` set, so firmware
performs the wake-up write, but sleep is never honoured: a write that sets bit 1 still leaves the
redistributor awake and the CPU-interface registers accessible. There is no real sleep/wake state
machine — the handshake completes because the redistributor is permanently awake, which is the
state the P2.3 fixture (`xlt/tests/fixtures/p2/irq/`) and EDK2 both poll for. GICR MMIO is
intercepted before the machine's MMIO callback, so the model is self-contained.

**The generic timer.** It runs from the host `CLOCK_MONOTONIC` at 62.5 MHz — `CNTFRQ_EL0 = 0x3b9aca0`
and `CNTVCT_EL0` in 16 ns ticks; a deliberate deviation from the PLAN's `QEMU_CLOCK_VIRTUAL` wording,
because the engine is also usable outside QEMU and the oracle is byte-identical to TCG. `CNTP/V_CTL`,
`TVAL`, `CVAL` and `CNTKCTL_EL1` are modelled with `ISTATUS` in `CTL` bit 2; when a timer is enabled,
not masked and the counter passes `CVAL`, the engine asserts its interrupt. Only **INTID 30**
(non-secure EL1 physical timer) and **INTID 27** (virtual timer) can fire at EL1-only; the DT still
lists all four timer interrupts (PPI 13/14/11/10 → INTIDs 29/30/27/26) because EDK2's
`ArmVirtTimerFdtClientLib` reads four triples, but the secure (29) and EL2 (26) timers stay
unreachable.

**Counter registers.** `CNTFRQ_EL0` is `0x3b9aca0` (62.5 MHz, 16 ns ticks), and both `CNTVCT_EL0`
and `CNTPCT_EL0` advance at that rate, staying within one tick of each other; `CNTP_CTL/TVAL/CVAL`
and the `CNTV` counterparts match the TCG oracle (`reports/xlt-t102-irq-verify.md`). The EL2
counter/timer registers (`CNTHCTL_EL2`, `CNTHP_*`, `CNTHV_*`) are **not** modelled, and unknown
system registers currently read as zero instead of trapping — a guest probing `CNTHCTL_EL2` sees
`0` where TCG delivers an undefined-instruction exception (`ESR=0x02000000`). Both gaps are queued
as t109; neither is claimed as fixed here.

**Wiring device lines.** The machine's `xltm_irq_handler()` calls
`xlt_engine_set_irq(engine, 33, level)` for PL011 (SPI 1, TX and RX share the level line) — the
architectural INTID is passed directly, so there is no QEMU line-number translation (`virt`'s
`gicv3_set_irq()` convention does not apply because no GIC device exists). Timer PPIs are asserted
from inside the timer model; P2.4 routes virtio-mmio slot *i* to INTID 48+i through
`xltm_virtio_irq_handler()`. The full coverage table and the `TYPE_ARM_GICV3` justification are in
[`xlt/qemu/p2/NOTES.md`](../xlt/qemu/p2/NOTES.md).

The P2.3 oracle (`xlt/tests/fixtures/p2/irq/`, ELF sha256
`6c37156db61eba89035be2994f722ffe12aa9b958caeab0d8be61a16ab885e11`) prints the 316-byte stream
ending in `xlt-p2.3-ok`; its sha256 is
`f1c4aa2156c36d3da84d00f391a4a7a7ec17c5beed96e81e671c58fc53006893`. TCG must use
`-M virt,gic-version=3`; default `virt` is GICv2 and hangs. GICD/GICR are at 0x08000000 (64 KiB) and
0x080A0000 (128 KiB); accesses outside the two windows go to the host MMIO path and fail cleanly.
`xlt/qemu/p2/run.sh` diffs TCG against xlt byte-for-byte and hard-codes the 316-byte length and the
hash, so behaviour drift fails the regression rather than silently redefining the oracle. The engine
side is covered by `make -C xlt test` (`p2_irq_test`, 79 checks).

**Not yet.** EL2/EL3, vector encodings outside the documented SIMD batches, and true SMP (P2.5's
cooperative model); `FMINNM`/`FMAXNM` are implemented as of `6ad8c72` (FP16/PAN forms are
unreachable and not implemented). P2.4's machine
scaffolding — the pflash pair, DTB, fw_cfg, 32 virtio-mmio transports and the PSCI answers — landed
in `714adcd`; the firmware path through it is documented in
[M2/P2.4: firmware bring-up](#m2p24-firmware-bring-up-gate-met) and the gate is met on `e0b4383`.
Boot parity to SpringBoard is P2.5: the plan is
[`xlt/qemu/p2/P2.5-PLAN.md`](../xlt/qemu/p2/P2.5-PLAN.md) and the checklist is
[`xlt/qemu/p2/ACCEPTANCE.md`](../xlt/qemu/p2/ACCEPTANCE.md).
The machine target is specified in [`xlt/qemu/p2/MACHINE-SPEC.md`](../xlt/qemu/p2/MACHINE-SPEC.md),
and the firmware/FDT contract in [`xlt/qemu/p2/FDT-NOTES.md`](../xlt/qemu/p2/FDT-NOTES.md).

### M2/P2.4: firmware bring-up (gate met)

The P2.4 machine scaffolding — pflash pair, DTB at RAM base, fw_cfg, 32 virtio-mmio transports,
PSCI `hvc` answers — landed in `714adcd` and is specified in
[`xlt/qemu/p2/MACHINE-SPEC.md`](../xlt/qemu/p2/MACHINE-SPEC.md). What remains is the firmware path
through it: the DEBUG ArmVirtQemu build runs until an instruction, operand or console path the
engine does not model yet stops it. The ladder, with where each number was verified:

| Commit | Serial | Last serial line / stop |
|---|---|---|
| before the vector work | 1,860 B | `Loading DXE CORE at 0x0004792E000`, then unsupported `dup v0.16b, w2` |
| `3dc9442` dup/extract/movi | — | passes the dup; the next stop is a `dc zva, x3` write fault at `0x4794CE08` (`ESR=0x96000047`, `FAR=0`) |
| `c7483ab` dc zva operand | 2,209 B | no fault; DxeCore asserts `Out of Resources` at `DebugImageInfo.c(83)` |
| `06d75a1` neg shift | 3,548 B at `-m 2G` (code); 3,550 B at 7G (verified) | `Loading driver` for DevicePathDxe.efi, then unsupported `stp d8, d9, [x0, #0x68]` at `0x4794cc88` |
| `1b4d96a` scalar FP/SIMD accesses | 24,866 B at `-m 2G` (verified) | 80 driver loads including BdsDxe.efi, then repeated console clears — no `BdsDxe:` banner, no `Shell>`, no XNULOADER |
| `274136f` IRQ/ERET + counters | 10,406 B at `-m 12G` + ESP (verified); full serial 10,550 B ending in the assert | ArmTimerDxe start, then a freed symbol path (`0xAF`) and `Hand/Handle.c(72)` `CR has Bad Signature`; the 2G pflash-only path is unchanged at 24,866 B and nondeterministic after ArmTimerDxe |
| `5d1ef19` GICv3 IRQ lifecycle | 9,868 B (M0 minimal firmware, 2G); 9,823 B on the 12G+ESP recipe | `STACK FAULT: Buffer Overflow at 0x4796E08C` = `CoreFreePoolI+0xA8` (the `bl __stack_chk_fail` return site), after DxeCore and inside the ArmTimerDxe window, before BdsDxe; non-deterministic — a sibling run ends at `Hand/Handle.c(72)` instead; superseded by `a27d394` |
| `a27d394` EL1t IRQ bank and vector | 10,263 B and 9,941 B on the M0 2G run (non-deterministic) | after the ArmTimerDxe load: `Pool.c(710): Head->Signature` at 10,263 B, or `Hand/Handle.c(946): CR has Bad Signature` at 9,941 B; no `STACK FAULT`, no synchronous exception (`P2EXC`/`P2FAULT` silent), no canary mismatch; superseded by `3298307` |
| `3298307` EL1t SP bank across JIT regions + IRQ at block boundaries | **24,974 B ending `Shell> `** (M0 2G, two byte-identical runs, sha256 `bf13dfcf…`) | reaches `UEFI Interactive Shell` and the shell prompt; 77 `Loading driver` lines; zero `ASSERT`, `STACK FAULT`, `Synchronous Exception`; `0xBFD2CEF4` absent; `P2EXC`/`P2FAULT` = 0 |
| `7b9e2d4` TTBR1 walk: per-TTBR `T1SZ`, start level, index width | 26,628 B at 7G (unchanged) | kernel-entry "no trace" report was a 4 KiB TTBR1 walk bug, not a 16 KiB page size: `T1SZ=26` starts at L1 with 8 valid index bits, and the old code masked to 9 and read entry `0x1c0` instead of `0xc0`; the `mmu16k` fixture is byte-identical to TCG (`3e5b9b54…`), and the stop after the jump moves to `stnp x8,x9,[x3]` at kernel `+0x6a0ce0` |
| `4bbae92` scalar FP tier-1, SIMD element moves, LDNP/STNP, bad-PC | 26,628 B at 7G; no new stop within 800 s | FP oracle 176 lines / 5,387 B sha256 `3cac1e86…` identical to TCG (FMIN/FMAX, FCVT, FPSR sticky flags, FPCR.FZ/DN/RMode verified; the minNum/maxNum
`FMINNM`/`FMAXNM` forms were not decoded at this commit — implemented later in `6ad8c72`); the old
`stnp`/`fmov`/`ins` stops are passed; a branch to an unmapped PC reports `xlt: bad PC` instead of a guest crash |
| `172d195` guest PC sampling | 26,628 B | explains the 541 s preamble and the 40.8M-iteration `dc civac` flush loop (`XLT_HB`/`XLT_PC_SAMPLE`, off by default); a host-contended 800 s run suggested an XNULOADER loop, the 1,500 s run below shows the loop is finite |
| `def9d24` vec2/vec3/vec4 SIMD batches | 26,628 B | vec2 `b14835f3…`, vec3 `a35465be…` (plus scalar `umull`/`smull` decode fix), vec4 `af9a3cd7…`; all fixtures identical on TCG/JIT/P2 and verified in t163 (63/63 semantics probes); the kernel passes `orr v0.16b` and `uminv` and stops at `ldr q1, <literal>` (kernel `+0x4615F8`; t167 pending) |
| worktree after `def9d24` (vec5 literal, LSE, two-misc, AT/PAR, aliases) | **29,713 B at 7G** | first `Darwin Kernel Version 22.5.0` and VM bootstrap (90 maps / 163 entries / 500 holes), Firehose/OSLog/timeslicing, then `movi d8, #0x000000ffffffff` at kernel `+0x2F8A60`; t177 run, serial sha256 `8af64803…` |
| `e0b4383` undefined-instruction delivery + PAN/SPAN | 29,761–30,968 B at 7G (three gate runs) | `e7ffdeff` is delivered to the guest as EC 0x00; `pcb.c:172` passes once the IRQ-entry SPAN rule is fixed; **the gate is met on this commit** (gate paragraph below) |
| `ac3f3a2` CASP pair atomics | 29,761–30,968 B (gate runs); 52,291 B in the t192 rerun | passes `casp` (kernel `+0x2FA918`); the next stop is a kernel static-region panic, `str x1, [x10]` at `+0x8542FC` (t192; traced to the P2 V-flag bug and fixed in t202 `d3c8b05`) |
| worktree after `e0b4383` | **52,291 B at 7G** (t192) | CASP passed; panic `Unexpected fault in kernel static region`, `str x1,[x10]` at kernel `+0x8542FC`; traced to the P2 V-flag bug and fixed in t202 `d3c8b05` |

**Kernel entry and speed reality (t152).** One 1,500 s run of the 7G DEBUG+ESP recipe (`7b9e2d4`
+ vec2-era worktree, host load 1.2–2.7) reached the kernel: `jumping to f745d4a8` at **541.1 s**, the loader's cache-flush loop
(40,797,695 `dc civac` iterations) from ~565 s to ~835 s (≈265–275 s), and the first kernel
instruction at **839.88 s**. The run ends with `xlt: unsupported P2 instruction 4ea11c00 at
fffffff0074655e4` — `orr v0.16b, v0.16b, v1.16b`, kernel `__TEXT` offset `0x4615E4`, nearest
symbol `ingcache_zone+0x24` — rc 70, serial still 26,628 B and no Darwin banner. Throughput is
≈0.76 M retired instructions/s; against TCG (kernel entry 6.07 s, `pmap_startup` 7.04 s, panic
8.23 s) the measured milestones are **89–138× slower** (541.1/6.07 ≈ 89× for the jump to the
kernel, 839.88/6.07 ≈ 138× for kernel entry). This is a functional milestone — the
engine executes the loader and early kernel initialization; speed is P3 work, not a P2.4
acceptance criterion. The long run is a single measurement at the stated host load; 7G runs are
contention-sensitive. Evidence:
[`reports/xlt-p24-long-kernel-entry.md`](../reports/xlt-p24-long-kernel-entry.md) and
[`reports/xlt-p24-kernel-sampling.md`](../reports/xlt-p24-kernel-sampling.md).

**Kernel ISA coverage (t146).** A static audit of the payload's `__TEXT_EXEC,__text` (2,212,228
instructions; 453,988 unique encodings; 25,601,640 B XNUP payload) puts decoder support at
**2,207,886 instructions / 99.804%** (4,342 trap, 0.196%) as of `172d195`, before the
vec2/vec3/vec4 batches. The largest gaps at that snapshot were `smull` (580),
`ld1.b` (215), `tbl.16b` (178) and the `ushll`/`uaddw`/`uzp1`/`cnt` families; `smull`, `ushll`,
`uaddw`, `uzp1`, `tbl.16b` and the `ld1`/`st1` structured-memory forms are covered by vec2/vec3/
vec4 (`def9d24`), and `ld1.b`-class gaps in this static scan are the loader-patched copies, not the
kernel's live code (see the caveat above). `udf`/`.long`
(915/176) are data-in-text false positives. There is no PMULL, SHA, AES or LSE in the audited
text, consistent with the arm64/ARMv8.0 payload audit. The scan cannot source-verify the live
`orr v0.16b` word at the stop because the loader patches/transforms the image; it is
representative of the instruction mix, not of that one word
([`reports/xlt-p24-kernel-isa-coverage.md`](../reports/xlt-p24-kernel-isa-coverage.md)).

**SIMD batches (vec2, vec3, vec4; `def9d24`).** vec2 adds the integer/logic group
(`AND/ORR/EOR/MOVI/ADD/SUB/CMEQ/BSL/EXT`; 8 lines / 264 B, sha256 `b14835f3…`). vec3 adds the
wide/narrow integer families and fixes the scalar `umull`/`smull` Capstone-id collision
(`smull`/`umull`/`smlal`/`umlal`/`smlsl`/`umlsl` + `*2`, `saddl`/`uaddl`/`ssubl`/`usubl`,
`saddw`/`uaddw`/`ssubw`/`usubw` + `*2`, `sshll`/`ushll` + `*2`, `xtn`/`sqxtn`/`sqxtun`,
`shrn`/`rshrn` + `*2`, `addhn`/`raddhn` + `*2`, shifts and saturating add/sub, scalar long
multiply; 27 lines / 891 B, sha256 `a35465be…`). vec4 adds the cross-lane and structured-memory
groups (`tbl`/`tbx`, `zip`/`uzp`/`trn`, `rev16/32/64`, `ld1`–`st4` including lane and
post-index forms, `ld1r`–`ld4r`, `addv`/`smaxv`/`umaxv`/`sminv`/`uminv`/`saddlv`/`uaddlv`, plus
batch-2 backfills `sli`/`sri`/`srshr`/`urshr`/`srsra`/`ssra`/`usra`; 111 lines / 3,663 B,
sha256 `af9a3cd7…`). Independent verification (t163) on a frozen worktree snapshot matches TCG,
`xlt run`, `-M xlt` and the P2 interpreter byte-for-byte on all four vector fixtures
(vec2/vec3/vec4/mmu16k), passes 63/63 instruction-level semantics probes and the P1/P2,
FP-oracle, distro and `make -C xlt test` regressions (7/7, decode 816);
[`reports/xlt-p24-simd-batches-verify.md`](../reports/xlt-p24-simd-batches-verify.md) is the
evidence, with the per-batch reports [`reports/xlt-p24-vec2.md`](../reports/xlt-p24-vec2.md),
[`reports/xlt-p24-vec3.md`](../reports/xlt-p24-vec3.md) and
[`reports/xlt-p24-vec4.md`](../reports/xlt-p24-vec4.md).
The kernel now passes `orr v0.16b`; t156's 7G run stopped at `uminv` (`+0x4615F4`), and the
post-SIMD 7G rerun advances to `ldr q1, <literal>` at kernel `+0x4615F8` (serial
`/data3/xlt-logs/t159/serial-7g.log`; t167 owns the fix, report pending), so the gate is
unchanged: `pmap_startup` (or a later kernel marker), with the first Darwin line as a conditional
milestone only.

**After the SIMD batches (worktree, uncommitted).** The batches are committed in `def9d24`; the
vec5 literal-load, LSE, two-misc, AT/PAR and alias work sits on top of it and is not committed
yet. With that worktree the 7G ladder passes `ldr q1, <literal>` (kernel `+0x4615F8`) and the next
stops fall one class at a time: `ldadd w8, w8, [x1]` (LSE) at kernel `+0x2DFE34`, `cnt v0.8b`
(two-register miscellaneous) at `+0x302384`, `at s1e1r, x0` (AT/PAR) at `+0x460CB8`, and
`mneg x11, x1, x3` (alias) at `+0x39B328`. The 7G run then prints the first kernel serial line,
`Darwin Kernel Version 22.5.0`, the VM bootstrap (90 maps / 163 entries / 500 holes), Firehose,
OSLog and timeslicing, and stops at `movi d8, #0x000000ffffffff` (kernel `+0x2F8A60`; serial
**29,713 B**, sha256 `8af6480351…`). Only one of six 7G attempts reached that point; the other five
failed earlier in DXE/BDS with known boot flakiness (four `Pool.c(484)` asserts, one wild PC), and
no attempt showed an engine trap before the current instruction. The worktree
`make -C xlt test` is 14/14 with `decode_test` 948 checks. Evidence:
[`reports/xlt-p24-vec5-literal.md`](../reports/xlt-p24-vec5-literal.md),
[`reports/xlt-p24-lse-verify.md`](../reports/xlt-p24-lse-verify.md),
[`reports/xlt-p24-twomisc-verify.md`](../reports/xlt-p24-twomisc-verify.md),
[`reports/xlt-p24-atpar-verify.md`](../reports/xlt-p24-atpar-verify.md) and
[`reports/xlt-p24-aliases.md`](../reports/xlt-p24-aliases.md).

**AT/PAR_EL1 (worktree, uncommitted).** The engine implements the stage-1 address-translation
instructions `AT S1E1R`/`S1E1W` and `AT S1E0R`/`S1E0W`; `S12E1*` is treated as its `S1E1*`
equivalent, while `S1E2*`, `S12E0*` and the PAN variants trap explicitly. `PAR_EL1` is readable and
writable; a successful translation returns `F=0` with the physical address, shareability and memory
attributes, a failed one returns `F=1` and the fault status code (FST) and, as the architecture
requires, raises **no** exception. The JIT has no exception model and cannot execute `AT` in place:
it hands the instruction to the P2 guest walker (or, if forced with `XLT_MMU_JIT=1`, host-traps
with a precise diagnostic and exit 70) instead of producing a silent wrong value. The `atpar`
fixture covers mapped/unmapped/read-only/EL0/device pages, consecutive translations, PAR writeback
and GPR preservation (15 lines, 832 B, sha256 `5fe2f402…`; ELF `fa3485f0…`) and is byte-identical
on TCG, JIT, P2 and `-M xlt`
([`reports/xlt-p24-atpar-verify.md`](../reports/xlt-p24-atpar-verify.md)).

**Aliases and flag fixes (worktree, uncommitted).** `MNEG` decodes as `MSUB Rd, Rn, Rm, XZR` and
`NGC`/`NGCS` as `SBC`/`SBCS` with `Rn = XZR`; capstone 4.0.2 omits the zero register from the
operand list, so the decoder supplies it. Two semantic bugs were fixed with the aliases: the P2
`SBC` passed the carry flag where the borrow is its inverse (off-by-one results and a wrong `Z`),
and the decoder forced `sets_flags` on `kAdc`/`kSbc`, so plain `ADC`/`SBC`/`NGC` wrote NZCV; both
now follow the instruction's actual flag-setting form. The 27-line `aliases` fixture (795 B,
sha256 `f73a0823…`) covers 64/32-bit `MNEG`, destination/source overlaps, `XZR` operands, 32-bit
wrap, `mul`/`madd`/`msub`, `NGC`/`NGCS` with both carry values and flag preservation, and matches
TCG, JIT, P2 and `-M xlt`
([`reports/xlt-p24-aliases.md`](../reports/xlt-p24-aliases.md)).

Byte counts are only comparable at the same `-m`: wider addresses add bytes (24,947 B at `-m 7G` is
+81 B, one extra hex digit in 81 driver-address lines), and a 2G run can stop earlier than a 7G run
within the same time window — record the memory size next to any count. The three Shell> figures
are `1b4d96a` 24,866 B at 2G (24,947 B at 7G) and `3298307` 24,974 B at 2G; the 7G payload
chain's 26,628 B is a different configuration and is not comparable to the firmware-only counts.

Both engine fixes were operand-selection bugs, not firmware problems:

* **`dc zva` read the wrong operand** (`c7483ab`). Capstone exposes `zva` as a `SYS` operand and the
  address in operand 1; the old `kDc` path read operand 0, so a SYS immediate produced zero and the
  engine zeroed 64 bytes at guest address 0 instead of at `x3`. The fix selects the first register
  operand and keeps the software-TLB invalidation (`DCZID_EL0 = 4`, 64 B). The hand-written
  `dczva.elf` prints the same `dczva-start` / `target-zeroed=0000000000000001` / `dczva-ok` on TCG
  and xlt.
* **`neg` ignored a shifted source** (`06d75a1`). `neg x22, x20, lsr #12` in
  `CoreInternalAllocatePages` was evaluated as `-(x20)` instead of `-(x20 >> 12)`, turning
  `NumberOfPages = 0x401` into `-0x1000`; the following `and` produced 0, `FindFreePages` was
  called with `pages = 0`, and DxeCore returned `EFI_OUT_OF_RESOURCES`. Both the P2 interpreter
  and the lifter now evaluate the source operand with its shift; the `neg x22, x20, lsr #12` probe
  reads `0xffffffffffffffff` on TCG and xlt, where the old engine printed `-0x1000`.

The FP slice (`1b4d96a`) removed the next blocker: scalar D/S/H/B loads and stores, `stp`/`ldp dN`
with pre/post-index writeback and q-register round trips all execute, and the same firmware now
loads 80 drivers including BdsDxe.efi before clearing the console (`ESC[2J`, `ESC[=3h`) and going
silent. That is the BdsDxe console handoff / mode-set path, not FP/SIMD and not the page-table
walker.

**After `274136f`: interrupts and counters verified, a new stop in the payload recipe.** The
EL0/EL1 interrupt path and the counter registers are independently verified on clean `274136f`
snapshots (`reports/xlt-t102-irq-verify.md`, PASS with two findings). The t103 fixtures are
byte-identical to TCG — `irqel0.elf` stdout sha256
`87f0569bf3edfa70d409f1396e0d8718ea1f93c783f862e64a2eabbf10dc5b22` and `irqel1.elf`
`b15834aed9956911b550e8eaec2d7ac7265e1db7f0522958aa1ea6aaf4e0efe1`, both rc 0 — the PPI 27 gating
probe matches TCG exactly (`masked_count=0`, `remask_count=3`, `final_count=4`, `daif=0x340`, entry
`spsr=0x80000345`, `canary_ok=1`), and `CNTPCT_EL0` tracks `CNTVCT_EL0` within a tick at 62.5 MHz.
The two commits behind this are decode/ABI fixes, not firmware problems: `0568af9` recognises the
exception-generation instruction class (`(word & 0xffe00000) == 0xd4000000`) before Capstone, because
Capstone 4.0.2 cannot decode the t103 fixture's `svc #0x11` word `0xd4000220`; `274136f` fixes IRQ
entry/ERET bank semantics — EL1→EL1 IRQs keep SP_EL1, EL0→EL1 IRQs switch to SP_EL1 and preserve
SP_EL0, `eret` restores PSTATE and PC without touching the handler SP, `mov sp, xN` keeps the SP
shadows in sync, and `ICC_HPPIR1` skips active INTIDs. The engine tests cover these
(`decode_test` 654 checks, `p2_irq_test` 79).
Two non-equivalences were recorded at `274136f`. The GIC reset/group model is now aligned with
QEMU's `security_extn=false` defaults in the committed engine (`GICD_CTLR=0x50`, `GICR_WAKER=0x6`,
`ICC_BPR1=7`, SPI group banks keyed by absolute INTID). EL1/EL0 accesses to the EL2 counter/timer
registers still return `0`: t109 drafted a trap to `VBAR_EL1+0x200` with the TCG
`ESR=0x02000000`, but that engine change was never committed, so it stays an open gap (see
[Counter registers](#m2p23-gicv3-generic-timer-and-interrupts) above).

At `274136f` the gate was not yet met, but the payload recipe moved past DXE core into the
ArmTimerDxe start window. With DEBUG pflash pair + vvfat ESP, `-m 12G`, payload at `0xF0000000`,
xlt reaches **10,406 B** of serial (after DxeCore, before any BdsDxe/console output); the full
serial is **10,550 B** and ends:

```
add-symbol-file .../ArmTimerDxe.dll 0x33FD2B000
Loading driver at 0x0033FD2A000 EntryPoint=0x0033FD2C5B4 ArmTimerDxe.efi
remove-symbol-file <0xAF fill>
ASSERT [DxeCore] .../Hand/Handle.c(72): CR has Bad Signature
```

No `DisplayEngine` load, no `[Bds]Booting`, no `BdsDxe:` banner, no `== XNULOADER v3 ==`, no
kernel, and no synchronous exception or engine abort. The `0xAF` bytes are EDK2's freed-pool fill,
so the debug loader prints a symbol path whose buffer is already freed. The protocol assert walks
`mProtocolDatabase`: `PROTOCOL_ENTRY` has `Signature` at +0 and `AllEntries` at +8, so
`CR (Link, PROTOCOL_ENTRY, AllEntries, …)` checks the node at `Link - 8`, and that node does not
start with `'prte'` (`0x65747270`).

An earlier version of this section placed the first divergence at serial offset 9,448 and reported
`0xAF` there. That offset came from a masked-prefix comparison (169 literal address diffs from
offset 1,500 shift the alignment): a direct 12G-to-12G check shows both engines print the same
32-bit-truncated `QemuRamfbDxe.dll 0x3FD3F000` address at that point — a debug print-format
artifact, not an engine difference. The first genuine serial difference is the freed-path line at
the **ArmTimerDxe→DisplayEngine transition**, which is also where the xlt run stops. The 2G+ESP
variant is unusable for xlt (the payload address lies outside a 2G RAM window), so the payload
recipe is inherently a `>= 4G` run and the 24,866 B BdsDxe stall above is the separate *2G
pflash-only* configuration; at 2G the post-ArmTimerDxe failure is nondeterministic (one run loads
DisplayEngine and then takes `STACK FAULT: Buffer Overflow at 0xBFD1F60C`, another takes the
`Hand/Handle.c(72)` assert path).

TCG ground truth for the same window: [`reports/xlt-p24-armtimer-oracle.md`](../reports/xlt-p24-armtimer-oracle.md) (t105) shows that at
the Bds phase the `mProtocolDatabase` list walks clean (`≥30` nodes, every node `'prte'`), the
TimerArch entry and its `pifc`/`hndl` chain are intact, and no IRQ precedes the assert
(`XLT_TIMER=1` and `XLT_EXCLOG=1` print nothing), so the corruption is write/lifetime, not interrupt
delivery. Its loader-chain fixture (`image-load-chain.elf`, sha256
`3e6079a3665b36346679e392a4b7ca7a9530a0e489d46c40be447ea431035b11`) reproduces the loader's
memcpy/relocation/list operations byte-identically on both engines.
[`reports/xlt-p24-tcg-writers.md`](../reports/xlt-p24-tcg-writers.md) (t111) adds the writer side, captured with a TCG plugin on the
2G+ESP recipe (TCG 2G serial 24,866 B, sha256 `de8415a5…`; the earlier t105 2G oracle was
29,697 B): at serial offset 9,424 `remove-symbol-file` prints the **full valid**
`.../QemuRamfbDxe.dll 0xBFD3F000` path, the node at `0xbfa37018` is intact at print time
(`'prte'`, `Flink = 0xbfa37ea0`, `Blink = 0x47913380`), and neighbouring freed pool objects already
carry `0xAF`. The node area saw **697** stores, `pc/pa/size` sequence sha256 `c7c15d3e…`, dominated
by `InsertTailList.isra.0` `0x47908d20`, `RemoveEntryList` `0x478f8504` and `InternalMemSetMem`
`0x47909db4`/`0x47909db8` (the clear path). The order is **Print(valid path) → later Clear(0xAF)**
on TCG; xlt prints the `0xAF` fill for the path, which points at a free/print ordering inversion or
a pointer alias on the engine side rather than a different TCG behaviour.

**After `5d1ef19`: the interrupt lifecycle is modelled, the stop moved to a stack-canary failure.**
With the lifecycle change in place the payload recipe and the M0 minimal firmware (t112 build) stop
at `STACK FAULT: Buffer Overflow at 0x4796E08C` — serial 9,868 B on the M0 2G run, 9,823 B on the
12G+ESP recipe — after DxeCore and inside the ArmTimerDxe window, before BdsDxe. The stop is not
deterministic: a sibling run ends at `Hand/Handle.c(72)` (`CR has Bad Signature`) instead, and
earlier 2G diagnostics could reach DisplayEngine first.

Symbolising against the booted DxeCore (loaded at `0x4795E000`):
`0x4796E08C - 0x4795E000 = 0x1008C` = `CoreFreePoolI + 0xA8`, the return site of the compiler's
`bl __stack_chk_fail` at VMA `0x10088`; the canary compare and branch are `subs`/`b.eq` at
`0x1007C`/`0x10084`. Do not symbolise it with the older `edk2-debug/DxeCore.map`
(`GetGuardedMemoryBits` at `0xEFA0`): that map is from a different DxeCore build and sits `+0x38`
from this image. HeapGuard is off in this firmware (`PcdHeapGuardPropertyMask = 0`) and neither
`GetGuardedMemoryBits` nor `IsGuardPage` appears on the free path
([`reports/xlt-p24-stack-oracle.md`](../reports/xlt-p24-stack-oracle.md), t120). At `5d1ef19` two
readings were open: a real overwrite of `CoreFreePoolI`'s canary slot, or a lifted condition-code bug
that takes `bl __stack_chk_fail` with the canary intact; both printed the same address, so the
discriminating datum was the guest `SP`, `[SP+0x18]` and `__stack_chk_guard` at the check. TCG
passes the same canary checks 40/40 in this phase and never prints `STACK FAULT`. That question is
moot after `a27d394`: the canary does not fail (next paragraph).

**After `a27d394`: the canary failure is gone, pool/handle corruption remains.** `a27d394` fixes the
last exception-entry bug: an IRQ taken with `SPSel=0` (EL1t) previously ran its handler on SP_EL0 and
`eret` left the return bank on SP_EL1; the handler now runs on SP_EL1 and ERET reloads SP_EL0, at the
architectural current-EL SP_EL0 vector `VBAR+0x80` (EL1h keeps `+0x280`). With that fix the canary
failure stops reproducing — all 549 capture points at `CoreFreePoolI`'s canary branch show
`[SP+0x18] == __stack_chk_guard == 0x0AFF` — and the M0 2G run's stop becomes nondeterministic
pool/handle metadata corruption after the ArmTimerDxe load: 10,263 B ending in
`Pool.c(710): Head->Signature`, or 9,941 B ending in `Hand/Handle.c(946): CR has Bad Signature`.
`P2EXC`/`P2FAULT` stay silent (no synchronous exception in this window); the writer was never isolated (t126 failed to find a deterministic store), and the earlier
14,291 B stop at `0xBFD2CEF4` with `ESR=0` is superseded; `3298307` then removed this corruption
path, so the writer question is historical. The ArmTimerDxe window is not itself a fault: in the real M0 image RVA `0x2EF4` is the
`ret` of `ArmWriteCntvCtl` (`msr cntv_ctl_el0,x0` at `0x2EF0`; image entry `0x25B4`, `.text` sha256
`bb112ce4…`), reached by `bl 0x2ef0` at `0x2D3C`; TCG executes it once during driver init and returns
to `0x2D40`, the LR xlt reported. TCG's first ten timer IRQs enter `VBAR+0x284` (EL1h IRQ), all with
guest-code ELRs, `PSTATE 0x3c5`, `SPSR` M=5/`I=0`/`D=1`, SP_EL0 `0xBFD3B180`, SP_EL1 `0x4785E3xx`,
and exact ERETs; `TimerInterruptHandler` never reads ESR_EL1 — only `DefaultExceptionHandlerLib`
does — so an `ESR=0` dump means a synchronous-exception path, not timer state
([`reports/xlt-p24-armtimer-window.md`](../reports/xlt-p24-armtimer-window.md), t123).

**After `3298307`: the DEBUG firmware boots to the UEFI shell.** t128 fixed the last EL1t problem
outside exception entry: the JIT caches `CpuRegs.sp` in an alloca, so an `SPSel`/`SP_ELx` write
through a helper was overwritten by the region epilogue's stale cached value. `3298307` reloads
`CpuRegs.sp` after those helpers, syncs the active shadow for every lifted SP write, and gates
asynchronous P2 IRQ delivery to linear-block boundaries so a recorded ELR matches TCG's
translation-block granularity (6 files, +55/−4). Independent re-verification (t129) is PASS: xlt
build 10,691,664 B sha256 `aab65cc1…`, from-scratch QEMU 1971/1971 sha256 `472d0665…`, the EL1t
fixture matches TCG in `xlt run` at `XLT_OPT` 0..3 and under `-M xlt` (stdout sha256 `233c4977…`,
`sp_after=0x400ff000`, `sp_ok=1`), P1/P2 parity PASS, distro 78 B (the pre-EL1t-fix banner stall; the current baseline is the
1,354 B Shell). The M0 2G DEBUG boot now reaches
`Shell> ` at **24,974 B** (sha256 `bf13dfcf…`) in two byte-identical runs: 77 `Loading driver`
lines, `BdsDxe:` boot messages, `UEFI Interactive Shell`, the startup.nsh countdown, and zero
`ASSERT`/`STACK FAULT`/`Synchronous Exception`; `0xBFD2CEF4` is absent and `P2EXC`/`P2FAULT` stay at
0. The earlier stops — `Pool.c(710)`/`Handle.c(946)`, t125's `LinkedList.c(594)` and
`STACK FAULT 0x4796979C`, the 10,406/10,550 B protocol-node stop, the 14,291 B/`0xBFD2CEF4` line
and the `5d1ef19` canary — are historical and superseded by `3298307`. Honest limitation: the
`3298307` snapshot has no pool/handle signature checker (`XLT_IRQ_CHECK` exists only in later
scratch work), so "no corruption" rests on EDK2's own pool/handle asserts being absent, not on an
engine-side check.

**P2.4 gate: met (marker-scoped).** The gate is: fresh `-M xlt` 7G boots reach `pmap_startup`
or a later kernel marker with no engine trap up to and including that marker; traps after it are
P2.5 backlog, not a P2.4 failure. It is met on `e0b4383`, verified from a clean `git archive`
snapshot (t191; [`reports/xlt-p24-gate-verification.md`](../reports/xlt-p24-gate-verification.md)):

| Run | Wall to stop | Serial | Result |
|---|---|---|---|
| e0-g3 | 1,488.7 s | 29,761 B `fb7a7955…` | `pmap_startup`/`vm_page_bootstrap`/OSLog/timeslicing, rc 70 on the post-marker CASP |
| e0-g4 | 1,648.1 s | 30,968 B `0ed64ad0…` | same markers |
| e0-g5 | 1,540.9 s | 29,761 B `aa1ab84b…` | same markers |

`pmap_startup` is reached at 1,291.6/1,303.0/1,315.5 s. Two pre-marker flakes in the attempt set
(`DxeCore Pool.c(484)`, `DxeMain.c(567)`) are recorded separately and retried, per the gate rule.
The first post-marker stop, `casp x0,x1,x0,x1,[x8]` (`0x48207d00`) at kernel `+0x2FA918`, was the
backlog item on the gate commit and is now **passed** by `ac3f3a2`; the t192 2,700 s run continues
to MAC framework/ktriage and then panics with `Unexpected fault in kernel static region` on
`str x1, [x10]` at kernel `+0x8542FC` (serial 52,291 B, sha256 `b132e3eb…`). That data-abort
was the P2 V-flag bug diagnosed in t195 and fixed in t202 `d3c8b05`, so it is not a re-opening of the marker-scoped P2.4 gate
([`reports/xlt-p24-casp.md`](../reports/xlt-p24-casp.md) §7).

**Guest undefined instructions and PAN.** The `0xe7ffdeff` word that stopped earlier runs is the
kernel's own debugger sentinel (`_DebuggerTrapWithState+0x84`, the only occurrence in
`__TEXT_EXEC`), not a runaway PC: TCG delivers it as EC 0x00 (`ESR 0x02000000`, `ELR` = faulting
PC, `SPSR 0x600003c5`, no `FAR`). Since `e0b4383` the decoder marks capstone-failure words as
undefined (the reserved LSE class stays a host trap), and the P2 interpreter raises
`take_exception(0x00, …)` with ELR/SPSR saved and PC set to `VBAR+0x200`; the flat JIT and
`-M xlt` keep the host trap, which is documented rather than silent. The `undef` fixture is
byte-identical to TCG (8 lines, sha256 `f4cc7b68…`). PAN (PSTATE bit 22) is modelled for
MRS 0xc213 and the capstone MSR 0xda13 form plus `MSR PAN,#imm` (PSTATE code 4); `SCTLR_EL1.SPAN`
(bit 23) governs both synchronous and IRQ entry, `ERET` restores PAN from SPSR through
`kPstateMask 0x005003cf`, and PAN=1 denies EL1 data access to AP[1] pages (permission fault
0x0C+level) in both the walker and the TLB. The IRQ-entry gap mattered: without it the kernel
panicked at `pcb.c:172` (`context switch with PAN disabled`) until it was fixed in the same commit.
The `pan` fixture matches TCG (631 B, sha256 `2d36a670…`). At `e0b4383` the suite is 21/21
(decode 1,435).

**Payload and TCG reference.** On `-M xlt` with the DEBUG firmware, fresh VARS, a vvfat ESP on
virtio-mmio and the payload at `0xF0000000` (7G, one vCPU), the serial is **26,628 B** (sha256
`cf8a777b…`): 82 `Loading driver` lines, `[Bds]Booting` at 24,947 B, `== XNULOADER v3 ==` at
25,318 B, then the loader prints its kernel placement, DT/boot-args addresses and cmdline and ends
with `jumping to f745d4a8`; the 900 s run is silent there while a 1,500 s run reaches the kernel
at 839.88 s (t152). One vCPU is the minimum topology for this recipe.

The TCG reference (`t133`,
[`reports/xlt-p24-payload-reference.md`](../reports/xlt-p24-payload-reference.md)) boots the same
inputs through Darwin: 57,193 B in ~8.9 s, 84
`Loading driver` lines, `== XNULOADER v3 ==` at 25,206 B (5.95 s), `Darwin Kernel Version` at
26,516 B (7.06 s), then a launchd `ENOEXEC` panic at 8.3 s caused by the old
`loader_return_after=40` cmdline, not by the engine. Its deterministic prefix through Darwin is
26,656 B sha256 `6723e21d…` (3/3 runs); `-smp 4` gives 26,662 B `f4f17227…` (2/2), so one vCPU is
the minimum topology for this gate. Parity is **marker-ladder + address normalization, not
whole-serial comparison**: the xlt serial differs in guest addresses, and Darwin onward is
nondeterministic (KASLR, timers). `-icount shift=0,sleep=off` is not usable — it
stalls TCG in Bds at 24,835 B. The pre-lifecycle 2G pflash-only stub stall (console clears, no
`BdsDxe:` banner) is now past. Distro
At this commit the distro AAVMF stopped at its banner (78 B in 60 s), so no distro boot was
claimed; after `491b1f7` it passes BDS to the built-in Shell (1,354 B, rc 124), still without a
payload boot. The investigations opened at `274136f` are closed: **t109** corrected the
GIC reset model and the EL2 counter/timer traps (uncommitted engine change; its fixture is
byte-identical to TCG), **t110**'s pool watch found no deterministic overwrite of pool, protocol or
handle signatures — the freed-path line is consistent with unload/use-after-free ordering — and
**t112**'s minimal serial-only firmware reproduces the failure without the graphics stack and shows
that timer/IRQ injection is needed for it. The a27d394 pool/handle corruption writer (t126) is historical: `3298307` removed the path, and
the payload-chain stop is now an unimplemented SIMD instruction inside the kernel, not a device or
repeatable pool store.

Verification status: two independent clean-snapshot runs back the ladder, and each number above
carries the configuration it came from.

* `reports/xlt-p24-assert-verify.md` re-verified `06d75a1`: both patches apply cleanly, build and
  `make -C xlt test` pass (633/36/66/35 plus the vector smoke), the from-scratch QEMU build
  completes 1971/1971 with `xlt_excl_active` defined, the `dc zva` and `neg` probes pass on TCG and
  xlt, P1 and P2 parity reproduce 259/19/419/316/26 B, and the bench is 8.44×. Its DEBUG run at
  `-m 7G` is 3,550 B, two bytes above the code figure of 3,548 B at 2G — the wider addresses
  explained above, so the difference is understood rather than a divergence.
* `reports/xlt-p24-fp-verify.md` re-verified `1b4d96a`: build and tests pass (654/36/66/35 plus the
  vector smoke), the from-scratch QEMU binary is sha256 `3ede966a…`, the FP fixture is byte-identical
  across TCG, `-M xlt` and `xlt run` (six checks, sum `4299be5a6bed87b5`), P1/P2 parity and the
  bench (8.32×) hold, and the DEBUG serial is exactly 24,866 B at `-m 2G`. It records that the
  gate was not met at that commit and notes that `CPACR_EL1.FPEN` traps are not modelled — the FP fixture sets
  `FPEN=3` in assembly before calling C.

* `reports/xlt-p24-mmu16k-verify.md` re-verified `7b9e2d4` (PASS): build 13.04 s, 159 warnings all
  from LLVM headers, 5/5 tests (decode 654, exclusive 36, p2_idregs 66, p2_irq 79, vector smoke),
  from-scratch QEMU 1971/1971 sha256 `d079cc6a…`, mmu16k identical to TCG, P1/P2 parity and the
  78 B distro baseline held then (the current baseline is the 1,354 B Shell).
* `reports/xlt-p24-commit-verify.md` independently verified `4bbae92` and `172d195` (PASS): FP
  oracle 176 lines / 5,387 B sha256 `3cac1e86…` byte-identical to TCG; the STNP/bad-PC fixture
  prints `stnp-ldnp-pair-ok` then `xlt: bad PC`; both commits build clean with 5/5 tests
  (decode 727) and no binaries or secrets. Two non-blocking notes: `FMINNM`/`FMAXNM` were still not
  decoded at that commit — implemented later in `6ad8c72` (FMIN/FMAX and the FRINT family were
  already present) — and sampling records JIT blocks at
  translation time (so JIT samples are approximate);
  the B-snapshot accelerator build needed an environmental dtc-subproject workaround because the
  network was blocked, not a code change.

Tooling note: since `a67dc8d` the boot harness (`xlt/qemu/p2/boot.sh`) defaults `--machine xlt` to
`--smp 1`, prints that such runs are P2.4 diagnostics rather than P2.5 parity evidence, and takes
`--mem SIZE` (7G reaches the FP diagnostics window sooner). A parity run still needs the
cooperative four-vCPU machine (SMP-1); until then `--smp 4` against `-M xlt` fails preflight with
`Invalid SMP CPUs 4. The max CPUs supported by machine 'xlt' is 1`.

The machine's memory map and device set did not change for any of these commits, so MACHINE-SPEC
needs no edit.

## M2/P2.5: launchd and home-screen parity (P2.5.1 reached)

P2.5 has **reached userland**: the payload boot chain runs from EDK2 through XNU to the BSD root
and `launchd` on `-M xlt`. On `5f60c1b` 7G `-smp 1` passes the TCG-identical launchd
errno-8 checkpoint, while 12G `-smp 1` reaches the launchd exec and panics in the IPC hash path
(`ipc_hash.c:286`); there is no `frames`/home run, so the P2.5 home-screen gate is not claimed.
[`xlt/qemu/p2/P2.5-PLAN.md`](../xlt/qemu/p2/P2.5-PLAN.md), the gate rules are in
[`xlt/qemu/p2/ACCEPTANCE.md`](../xlt/qemu/p2/ACCEPTANCE.md), and the running state (devices, stop
ladder, baseline, open items) is
[`xlt/qemu/p2/P2.5-STATUS.md`](../xlt/qemu/p2/P2.5-STATUS.md).

The t208 series (`cf6528e..a254a1e`) added the four commits this stage rests on:

| Commit | Change |
|---|---|
| `c0d7104` | BFM/BFXIL lowering made well-typed; the W-form `bfm` mixed i32/i64 operands and failed LLVM verification, and `bfxil` semantics were fixed with a `bfm` fixture |
| `79d7981` | SADALP/UADALP pairwise add-and-accumulate (all twelve size/op combinations, wrap semantics — A64 has no saturating ADALP; TCG and the engine agree) |
| `d5bd8e8` | JIT lazy-NZCV invalidation after `MSR NZCV`; the JIT kept its SSA flag cache valid across the `xlt_sysreg_write(0xda10)` helper, so ADC/SBC/CSEL/CSET/CCMP reused pre-`MSR` flags. P2 was already correct; the `msrnzcv` fixture now matches TCG on all engines |
| `a254a1e` | P2.5.0 device bring-up: ramfb allow-listed as a dynamic sysbus device, file-backed RAM via `-machine memory-backend=…`, one DT `/cpus/cpu@N` per `-smp N` (was hard-coded one), `FW_CFG_NB_CPUS` from the machine SMP configuration, `max_cpus = 4`, and explicit virtio-mmio buses in `boot.sh` (ESP/tablet/keyboard on bus 0/1/2, SPI 16/17/18 → INTID 48/49/50) |

Independent verification (t209, clean `a254a1e` snapshot) is PASS:
[`reports/xlt-p24-sadalp-verify.md`](../reports/xlt-p24-sadalp-verify.md) — 793 files, xlt
11,718,208 B sha256 `34cc2eb8…`, 159 warnings all from LLVM headers, 26/26 tests, the SADALP
fixture byte-identical on TCG/JIT/P2/`-M xlt` (759 B sha `e733bc8b…`), the `_copy_in_cksum` tail
replay matching the TCG 18-step table (sha `59f3807f…`), and the P1/P2/mmu16k/distro regressions
holding (the distro baseline is now the 1,354 B Shell). The same report records two non-blocking JIT findings for a later fix: an unsupported
`fmov v0.d[1], x0` is silently executed as `fmov d0, x0`, and an unsupported 64-bit vector
`add d0,d0,d2` is silently a no-op.

P2.5.0 device evidence: a 12 GiB, 4-vCPU guest (plain and file-backed RAM, ArmVirtQemu, ESP on
virtio-mmio) reaches XNULOADER + `Darwin Kernel Version 22.5.0` with serial 26,768 B sha
`2b01fa02…`; the guest enumerates both input devices (`virtio_input=1`) and sees four DT CPUs.
Two operational rules came out of it: the `ram.img` must be fresh per run (a populated image
deadlocks BDS deterministically), and AAVMF/`efi64.fd` does not auto-boot the ESP on the DT-only
machine, so `QEMU_EFI_64M.fd` is the supported image
([`reports/xlt-p25-bringup.md`](../reports/xlt-p25-bringup.md)).

The measurement harness is committed in `cf6528e` (`xlt/qemu/p2/bench.sh`, `--machine virt|xlt`,
`--label` instead of the hard-coded run name). Its first baseline pair
([`reports/xlt-p25-baseline.md`](../reports/xlt-p25-baseline.md)): the TCG control reached the home
screen at **725.57 s** (PNG 322,165 B, lit 0.4324, sha `95c7db39…`; the frozen reference under
lighter load is 486.96 s), while the xlt starting point (`ac3f3a2`, 7 GiB, one vCPU) ran **1,732.28 s**
and exited rc 70 at `mla v2.2s` (kernel `+0x84FE04`), serial 30,968 B sha `1794b776…`. Marker ratios
are ~73–153× slower than TCG; that is P3 work and no home-screen time is claimed.

**Ladder status.** The stop recorded here when this section was written (`thread_func+0x18`,
t210) is superseded: t238's SBFX/SBFM fix (`b0c6486`) cleared the `vm_kern.c:1259` `pe_result`
panic, t251 fixed UDIV/SDIV zero and 32-bit width (`3599e50`, removing the launchd `SIGFPE`), and
t254 traced the following small-FAR kernel data abort (ESR `0x96000005`, FAR `0x878`) to the
SP-bank desynchronization in `emitFlushHotRegs`; `67505ad` restores the SP write-through and t260
verified it on a clean snapshot. The static-region fault at `+0x8542FC` seen in the t192 run was
traced in t195 to the P2 V-flag bug (`add_flags` widened the sign-extended negative operand to a
huge positive and never set V) and fixed in t202 `d3c8b05`; it has not reproduced since.

**First userland (t260, HEAD `b43eb4c`).** Three fresh 7G runs under the documented recipe now
reach the BSD root and `load_init_program: attempting to load … launchd.development` with
**0 panic / 0 engine trap / 0 SIGFPE** — wall **946.8 / 743.6 / 705.5 s**, engine time
**912.7 / 705.7 / 669.4 s**, serial 11,066 / 10,406 / 10,406 B. Marker times collapse to loader
33.3–35.6 s, `jumping` 34.2–36.4 s, Darwin 37.5–40.0 s, VM pages 39.2–41.7 s and `MAC Framework`
68.4–71.9 s; throughput 4.85/5.27/5.36 MIPS, translation 2.57 s and `opt_jit` 72–73 s per run,
SoftTLB hit 98.65 %, chains 257–268M. The runs were stopped by hand (SIGTERM, rc 247) after
userland was confirmed at 669–913 s engine time, so "0 panic" is **window-limited**, not an
unlimited soak. At `b43eb4c` there was no framebuffer path (t252), so there was no QMP
screenshot and P2.5.2 (home screen) was not attempted; the later merged line adds a ramfb path, but the
current 12G `-smp 1` run panics in the IPC hash path before the home screen
(see [open items](#open-items-p25p3-final)). P2.5.1 (launchd) is met. Evidence:
[`reports/xlt-p25-spbank-verify.md`](../reports/xlt-p25-spbank-verify.md) (t260 clean-snapshot
verification) and [`reports/xlt-p3-sp-bank-desync.md`](../reports/xlt-p3-sp-bank-desync.md) (t254
root cause and the C1 cross-check).

**PID1 exec parity (t275, `09e11aa`).** The stop after userland was not a missing kernel feature
but an engine bug: XNU on BCM2837 is built with `__ARM64_PMAP_SUBPAGE_L1__` and 38-bit VA
(`T0SZ=26`), so the stage-1 root table has 256 entries = **2 KiB** and is only 2 KiB aligned. The
kernel places it at page offset `0x800` (`TTBR0_EL1=0x1000190563800`, ASID 0x100 → root PA
`0x190563800`); the walker rounded the TTBR base down to the 4 KiB granule, read the other half of
the page (`0x190563000`, root[0] = 0), and reported DFSC=5 for every PID1 copyout to user VA
`0x4000`. `ERET` returned to the same `stp`, so the engine livelocked. `09e11aa` aligns the base to
the entry count implied by the start level and VA width — the same `indexmask` rule as QEMU's
`target/arm/ptw.c` (`ptw.c:1747`) — and clears the ASID/high TTBR bits
([`xlt/src/p2.cpp`](../xlt/src/p2.cpp), `root_table_base()`). The new `translate_root_test`
(4,026 checks) covers the 2 KiB root at offset `0x800`, a decoy half-page, an ASID-high TTBR0, the
old 4 KiB case and a 1,000× `mmu_write`→`mmu_read` round trip. On a clean `2ea6fa6` snapshot plus
the p37 patch, three fresh-RAM 7G runs reach `hakios: exec pid=1 /sbin/launchd` and then the
TCG-identical `panic(errno 8 @kern_exec.c:7161)` → Stackshot → `== END OF LOG ==` (serial
34,022–34,572 B, wall 115–116 s), with exactly one `far=0x4000` fault instead of 27,719. Evidence:
[`reports/xlt-p37-verify.md`](../reports/xlt-p37-verify.md) (t275 clean-snapshot PASS, sha256
`77f18bd6…`) and
[`reports/xlt-p25-pte-write-path.md`](../reports/xlt-p25-pte-write-path.md) (root-cause probe).
What remains for P2.5 is the payload/userland handover to SpringBoard and the framebuffer, which
needs the SMP and framebuffer work — no home-screen claim is made here.

**p36 merged (`e2dc314`).** The persistent code cache (`e0d63f5`) landed after p37 and was
re-verified on the merged base (t288). Cold 7G: wall **175 s**, serial 34,883 B, markers loader
35.8 / `jumping` 37.4 / Darwin 41.0 / `pmap_startup` 42.4 / MAC 70.7 s, `opt_jit` 71.5 s, 318
disk hits, 10,118 writes, 85 MB cache. Warm 7G (same cache dir): wall **101 s**, `opt_jit`
**2.94 s**, 9,130 of 9,184 blocks served from disk (99.4 %), markers 14.5 / 14.8 / 16.2 / 17.0 /
29.4 s. Both runs end at `hakios: exec pid=1 /sbin/launchd` and the expected
`panic(errno 8 @kern_exec.c:7161)` — no rc70, no engine fatal and no new stop point. Evidence:
[`reports/xlt-p36-verify2.md`](../reports/xlt-p36-verify2.md).

**Cooperative SMP and the F1/F2 fixes (`e76bdad`…`a30c3c8`).** Two engine bugs had to be fixed
before the four-vCPU machine could be trusted; both are on `main` now.

- **F1 — a guest VA reaching the host as a PA.** The MMU-off paths (the JIT flat load/store
  branches and the P2 identity exit) handed the guest address straight to the host bridge, so an
  unmapped high-half access became `xlt: guest MMIO write failed` and `exit(70)` instead of a guest
  data abort. `e07bb2d` adds the `phys_ok()` check (`ram_window || is_device_window`) on every P2
  physical access and the `p2_device_window()`/`p2_flat_data_abort()` guard on the JIT flat path,
  so an invalid PA records EC 0x24/0x25, DFSC 0x06 with FAR = the original VA; `fdac7dc` models
  every GICR frame at `0x080A0000 + frame*0x20000` and narrows the host MMIO windows so legal
  device writes are not misclassified. The `mmio_guard` fixture pins the contract: 11 cases, the
  same `ok`/`fault` output as the TCG oracle (`mmio_guard_test`).
- **F2 — the one-vCPU GICR_TYPER mis-encoding.** `redist_typer()` put the GICR "Last" flag in bit 32
  — the top of `Affinity_Value` — and set bit 4 unconditionally. With `ncpu == 1` frame 0 therefore
  advertised affinity 1 while CPU0's MPIDR is 0; EDK2's `ArmGicV3Dxe` skipped the frame, left every
  PPI disabled and the DXE core idled after the TianoCore splash. `a30c3c8` moves Last to bit 4 and
  reports `Affinity_Value = frame` (+8/−2 in `xlt/src/p2.cpp`).

Verified on the merged tree (t296): `-smp 1` EDK2 pflash-only at 512M, 1G and 2G all reach `Shell>`
with the identical 1,354 B serial (sha256 `8568fa25…`); 7G `-smp 1` reaches `hakios: exec pid=1
/sbin/launchd` and the errno-8 panic in **108.7/109.3 s** (serial 34,354/34,379 B), with no new stop;
`-smp 2/4` keep the 1,354 B Shell, `make -C xlt test` is 34/34 with the fresh QEMU and the P1/P2
matrices are byte-identical. On 7G `-smp 4` (t286) F1 no longer fires (0 `guest MMIO`, no rc70), but
the guest reaches only `BSD root: md0` and then panics/hangs in XNU's own preemption and mutex
checks — on 12G `-smp 1` the merged tree panics in the IPC hash path (`ipc_hash.c:286`)
without reaching the home screen; XNU never issues PSCI `CPU_ON`, so the guest is effectively one
vCPU; 7G `-smp 1` remains the CI recipe.
Evidence: [`reports/xlt-p25-f2-verify.md`](../reports/xlt-p25-f2-verify.md),
[`reports/xlt-p25-f2-one-vcpu.md`](../reports/xlt-p25-f2-one-vcpu.md),
[`reports/xlt-p25-mmio-guard-fixture.md`](../reports/xlt-p25-mmio-guard-fixture.md) and
[`reports/xlt-p25-smp4-verify.md`](../reports/xlt-p25-smp4-verify.md).

**EL1t demand faults (t331/t332/t333).** An IRQ taken with `SPSel=0` runs its current-EL
SP_EL0 vector at `VBAR_EL1 + 0x000` with DAIF masked. A synchronous demand fault inside that
handler is legal: XNU's `_sleh_synchronous` → `_pmap_enter_options_internal` → `_pmap_enter_pte`
maps the page and `eret`s back to the faulting instruction. The TCG oracle (t332) shows the
sequence at `_skmem_sysctl_init+0x18` — `ESR_EL1=0x96000047` (EC 0x25, WnR, DFSC 7), FAR_EL1
equal to the written VA, then the retry succeeds. The engine instead treated every re-entry as a
broken vector (`nested exception … halted, exit_code=70`) and parked 7G at `dlil_init`.
`491b1f7` counts repeats at the same ELR/EC (>8 = broken vector), clears the count on
`eret()`/`clear_exception_state()`, drops the pending fault record once the exception has been
delivered, and gates the EXC/FAULT-BANK/walk diagnostics behind `XLT_EXC_LOG=1`. Clean-snapshot
verification (t333): 38/38 tests, P2 parity 6/6 (259/19/419/316/26/759 B), the `lazy`/`nested`
EL1t fixtures byte-identical to TCG, and 7G `-smp 1` 5/5 at 102.9–106.2 s / serial
34,136–34,641 B ending at the same `exec launchd` + `errno 8` panic as TCG. The distro AAVMF
baseline moved from 78 B (`b143e9d5…`, the pre-fix stall before BDS) to **1,354 B sha256
`df7c6c32…` (rc 124)**: AAVMF now passes BDS and reaches the built-in Shell
(`BdsDxe: loading Boot0001 "EFI Internal Shell"`), so 78 B must not be restored; three runs
(2G/7G/same assets) are identical. `-smp 4` still early-stops at ~10.9–11.4 kB (~30 s) — an
independent SMP gap, not this fix. Evidence: [`reports/xlt-p25-el1t-fault-oracle.md`](../reports/xlt-p25-el1t-fault-oracle.md)
and [`reports/xlt-p25-el1t-sync-verify.md`](../reports/xlt-p25-el1t-sync-verify.md).

### Open items (P2.5/P3 final)

The merged `5f60c1b` branch passes the 7G `-smp 1` launchd errno-8 checkpoint but does not reach the
home screen; the clean t349 verification is the source for the numbers below
([`reports/xlt-p25-integ-verify.md`](../reports/xlt-p25-integ-verify.md)).

- **12G `-smp 1` stops in the IPC path at launchd exec.** The run panics at
  `ipc_hash.c:286 Assertion failed: entry == &table[index]` (caller `0xfffffff007aed1c0`) after
  reaching the launchd exec; P2-off (`XLT_JIT_MMU=0`) hits the same point after an 1,800 s timeout
  (serial 26,264 B, `f70b3919…`), the default JIT at 117 s (serial 36,096 B, `f2eb7859…`), and
  there is no `frames`/home marker. The dyld-window SIGSEGV at the same exec is a second observed
  stop; its root cause is confirmed in *Stage-1* below, and the engine fix is pending code2's
  commit.
- **Multi-vCPU bring-up is still being verified.** PSCI `CPU_ON` is accepted, but secondaries
  matched cpu0's `cpu_data` because MPIDR_EL1 lacked Aff0; the fix (`MPIDR | (cpu_index & 0xffff)`)
  is landing as its own commit (t356) and needs a 7G `-smp 2/4` re-run.
- **12G screenshots are black** because the guest never reaches the home screen (`-smp 1` stops at
  launchd exec; see *Stage-1* below); the TCG reference is a lit 12G home shot (301,855 B, lit
  0.4320, sha `3c66619e…`, [`reports/xlt-p25-12g-tcg-oracle.md`](../reports/xlt-p25-12g-tcg-oracle.md)).
- **Stage-0 acceptance harness (2026-12-10).** The single 12G capture is
  [`xlt/qemu/p2/xlt12g-capture.sh`](../xlt/qemu/p2/xlt12g-capture.sh): it polls the marker ladder,
  takes QMP frames every 30 s after the first frame, and passes home only when `frames in .* ms`
  **and** a 1,125×2,436 shot with `lit ≥ 0.30` are present (exit 0 home, 1 no-home, 2 config).
  The earlier "22.9 s/18.0 s to home" numbers had no artifact and are withdrawn; the
  artifact-backed TCG homes are +817 s (`-smp 4`) and +1,260 s (`-smp 1`, t341).

Clean verification on `5f60c1b` (t349): xlt `11b71be1…`, QEMU `7d755acf…` (8.2.2 + patches
0001–0004), 38/38 tests, P1 PASS, P2 six values 259/19/419/316/26/759 B, fixtures mmu16k
`3e5b9b54…` / lazy `d528e50f…` / nested `89629db4…` / satshift `1d4a12fc…` / uaddlp `3313d214…`
all TCG≡xlt, and the distro AAVMF gate at 1,354 B `Shell>` rc 124 (sha `d476c2f9…`,
seed-dependent). `FMINNM`/`FMAXNM` are **implemented and oracle-verified** (`6ad8c72`: decode,
lift, tests and fixture); the ISA-gap audit reports zero hits on recent runs, only unreachable
FP16/PAN forms are deliberately not implemented, and the JIT `movz`/`movk`+`subs` deviation
remains under investigation (t165).


### Stage-1: the 12G dyld window (root cause confirmed)

The 12G `-smp 1` stop at launchd exec is an engine PSTATE bug, not dyld logic. On a syscall error
XNU sets the carry (`ss64->cpsr |= PSR64_CF`, `bsd/dev/arm/systemcalls.c:600-602`) and the return
path writes it home with `locore.s:1011 msr SPSR_EL1, x2`. The P2 engine's `MSR SPSR_EL1` handler
(`xlt/src/p2.cpp:2360-2362`) masked the value with `kPstateMask = 0x005003cf`
(`xlt/src/p2.cpp:209`), which leaves out NZCV, so `eret()` restored `C=0`
(`xlt/src/p2.cpp:2061-2072`). dyld's `___shared_region_check_np` stub branches on that carry after
`svc` (`b.lo`), so the `ENOMEM` from syscall 294 was taken as success, the start address was
dereferenced uninitialised, syscall 536 was never issued, and launchd died with SIGSEGV
`subcode 0xb`.

Minimal proof is the P0 fixture `svccarry` (added by code2's t372 worktree under
`xlt/tests/fixtures/p2/`): EL0 issues two SVCs, an EL1 handler plants C=1 then C=0 in `SPSR_EL1`,
and EL0 checks each return with `b.hs`/`b.lo`; it prints
`svccarry: case1=X case2=Y svcs=2` and `xlt-p0-ok` when `x0 == 3`.

| engine | case 1 (C=1) | case 2 (C=0) |
|---|---|---|
| TCG | 1 | 0 |
| xlt before the fix | 0 | 0 |
| xlt with NZCV kept on the `MSR SPSR_EL1` write | 1 | 0 |

The fix keeps NZCV in the SPSR write (include `0xf0000000` in the mask, or keep the field separate).
It is implemented in code2's t372 worktree; the commit sha and date will be filled in when t372
lands. Full evidence: [`reports/xlt-p25-dyld-window.md`](../reports/xlt-p25-dyld-window.md).

### M2/P2.5 (SMP-0): exclusive accesses

The engine now decodes and executes the payload's exclusive and acquire/release instructions, which
is the prerequisite for the four-vCPU kernel: `LDXR`/`LDAXR`/`STXR`/`STLXR` (32- and 64-bit register
forms plus the B/H suffixed byte and half forms), `LDXP`/`LDAXP`/`STXP`/`STLXP`, `LDAR`/`STLR` and
`CLREX` (`xlt/src/xlt_insn.h:270-282`, capstone mapping in `xlt/src/decode.cpp:448-495`). Both
backends implement them: the region lifter calls the same C helpers as the P2 interpreter, so the
JIT and the interpreter cannot drift.

The monitor is a single 64-byte-granule reservation (`xlt/src/exclusive.h:15`) keyed on the guest
address, one per host thread (`thread_local` in `xlt/src/exclusive.cpp:11` — all vCPUs share it
today). Load-exclusive arms it, store-exclusive consumes it whether it succeeds or fails
(`exclusive.cpp:49-64`), a normal store to the same granule disarms it (the JIT first tests the
exported `xlt_excl_active` word so the call disappears when nothing is armed), and `CLREX` clears
it. That is the whole memory model the payload needs today because nothing runs concurrently:
`LDAR`/`STLR` can stay plain loads/stores and `DMB`/`DSB`/`ISB` remain no-ops while every vCPU runs
on one host thread. P3 changes that (see [`xlt/qemu/p2/SMP-PLAN.md`](../xlt/qemu/p2/SMP-PLAN.md) §4-§5).

What a guest sees when it executes LSE today: system capstone 4.0.2 cannot decode
`LDADD`/`LDCLR`/`CAS` and friends, so words in those encoding classes become `kLse` and the engine
aborts with `xlt: unsupported LSE atomic at 0x…` and exit **72** (`xlt/src/libxlt.cpp:161-166`). It
is a loud host diagnostic — not a silent wrong result, and not a guest-visible exception. The class
mask is broad enough to also catch ARMv8.3 RCpc loads (`LDAPR`/`LDAPUR`), which are not atomics;
that is harmless for this payload (the ISA audit found 0 RCpc) but a sharp edge to narrow before
booting a new image. PAC/BTI fall to the generic unsupported path (exit 71); the payload has none.

One monitor is deliberate for SMP-0: the cooperative model keeps every vCPU on the same host thread,
so SMP-1 can swap a monitor in on each vCPU switch (or clear it) before four vCPUs become real. SMP-1
also owns the scheduler, CPU_ON and per-CPU GIC/timer state; the VA-vs-PA caveat and the P3 list live
in `xlt/qemu/p2/SMP-PLAN.md` §4.

Tests: `exclusive_test` 36 checks (monitor semantics plus a JIT block of LDXR/STXR/LDXP/STXP/LDAR/STLR),
`decode_test` 654, `p2_idregs_test` 66, `p2_irq_test` 79 — `make -C xlt test` passes.

## M2/P2.6: SIMD registers and q accesses

`CpuRegs` now carries the 32 AArch64 SIMD/FP registers as `VecReg v[32]` — each 128-bit register is
stored as two 64-bit halves so the layout is architecture-independent and the JIT can move it like
two GPRs (`xlt/src/xlt.h:33-46`). The q forms of the memory instructions now operate on those
registers for real: `ldr`/`str`, `ldur`/`stur` and `ldp`/`stp` with a q register become
`Opcode::kVecLd`/`kVecSt` with a 16-byte element (`xlt/src/decode.cpp:976-1003`,
`xlt/src/xlt_insn.h:261-263`). One register is 16 bytes and a pair is 32 bytes; both the JIT
(`xlt/src/lift.cpp:1461-1514`) and the P2 interpreter (`xlt/src/p2.cpp:2475-2525`) move the two
8-byte halves through the normal guest-memory path, including pre/post-index writeback and the
exclusive-monitor invalidation a normal store owes.

Why it mattered: AAPCS64 saves the SIMD argument registers with `stp q0,q1,[sp]` around a variadic
call, and ArmVirtQemu DEBUG firmware does exactly that at block `0x4a5c`. The engine's earlier
zero-store rewrite wrote zeros there, so the formatter restored a va_list of zapped pointers and the
guest died a few instructions later — far from the store that caused it. That rewrite (the `kStzero`
opcode) is no longer produced by the decoder; the opcode and its handlers survive only as dead code
(`xlt/src/xlt_insn.h:261`, `xlt/src/lift.cpp:1452`, `xlt/src/p2.cpp:2527`). A q access now behaves
like any other load/store: bounds-checked against the flat window, MMIO through the host callback
when it leaves RAM, and a real 16/32-byte write.

Everything else in the FP/SIMD encoding space still traps. Non-memory instructions that use vector
registers are marked unsupported by the decoder (`xlt/src/decode.cpp:997-1003`), and
`movi v0.16b, #0` is explicitly tested to be unsupported rather than a silent no-op
(`xlt/tests/decode_test.cpp:631-633`); the engine stops with the author-facing `unsupported
instruction` diagnostic (exit 71) instead of pretending. That is deliberate: a silent NOP in a vector
path is exactly the bug class the zero-store rewrite created.

Verification status: commit `d242ccf932beaddb54ca9539780fe42c9de034b6` ("fix(xlt): add SIMD registers
and real q accesses") adds the registers, the q accesses and a vector smoke fixture
(`xlt/tests/fixtures/vec/`, run by `xlt/tests/vec_engine_test`). It was independently verified on a
clean `git archive` snapshot of `d242ccf`: build 12.28 s with 159 warnings, all from LLVM headers
and none from `xlt/`; five test binaries green (613/36/66/35 checks plus the vector smoke); P1 and P2
oracle parity byte-identical (259/19/419/316/26 B); q semantics byte-identical through the P2 CLI
fixture `vecp2`; and FP still trapping loudly instead of becoming a NOP. Verdict **PASS**, with the
residual firmware item recorded in [Limitations](#limitations) — the report is
[`reports/xlt-t72-simd-verify.md`](../reports/xlt-t72-simd-verify.md). Verification also found that
`xlt/qemu/build-xlt.sh` lists the C++ sources explicitly and has not picked up the new
`exclusive.cpp`; the check was done by adding it by hand (the script itself is a separate fix).

## P3: the JIT-MMU, code cache and SoftTLB fast path

The P3 engine generation in [the roadmap](#roadmap-from-m1-to-the-accelerator) is tiering, cache
and AOT. Its execution half is in the branch: the merged `822fb55` (`feat(xlt): add the P3
JIT-MMU, code cache and SoftTLB fast path`, 10 files +3120/−145) adds the JIT-MMU safety net, a
keyed code cache and an inline SoftTLB, and `26c42c3`, `a3c0430`, `b7b2db9` and `b93cf17`
stabilize the default JIT after the first 7G measurement exposed an `IC IVAU` invalidation storm.
This is a speed and correctness layer, not a new guest model: `XLT_JIT_MMU=0` restores the P2
interpreter and remains the byte-parity reference.

**P3.1 — the JIT-MMU safety net.** Every fault or unmodelled exit is carried through a unified
`PendingFault` and a `kStepInP2` single-step fallback that hands the *full* `CpuRegs` (x0–x30, SP,
NZCV, PC) to `P2Engine::take_exception()`; `AT`, `ERET`, `WFI`, `WFE` and unlisted instructions
hand off instead of trapping the host. The same commit implements `DC ZVA`, bounds the intra-page
backward-edge IRQ budget at 16,384 dispatches and decouples `gic_active` from forcing P2
([`reports/xlt-p3.1-jit-mmu-net.md`](../reports/xlt-p3.1-jit-mmu-net.md)).

**P3.2 — the keyed code cache.** Regions are split at 4 KiB guest page boundaries, so no
translation spans two mappings. The cache is two-level and keyed on `(va, pa, mmu_mode,
code_epoch)`; every epoch owns an LLVM ORC `ResourceTracker`, so invalidation reclaims modules
instead of leaking them. The walker reports `AF==0` as an Access Flag Fault (`0x08 + level`).
`XLT_JIT_MMU=1` is the default and `XLT_JIT_MMU=0` pins execution to P2
([`reports/xlt-p3.2-code-cache.md`](../reports/xlt-p3.2-code-cache.md)).

**P3.3 — the inline SoftTLB and tiering.** Three 2,048-entry tables (read/write/fetch, 8 MiB of
virtual address space per table, 192 KiB resident) are selected by `mmu_mode-1`; each entry is
`{tag_r, tag_w, addend, gen}`. `emitLoad`/`emitStore` inline the lookup, fold cross-page accesses
into a forced miss without a branch, and fold `xlt_excl_active == 0` into the store fast path;
MMIO, the GIC and pflash are never cached. `TLBI`/`SCTLR`/`TTBR`/`TCR`/`MAIR` invalidation is an
O(1) `tlb_epoch++`, with no memset. The exclusive monitor is PA-keyed for both JIT and P2.
Compilation is tiered: a cold block gets `FastISel` plus `Promote`/`EarlyCSE`/`DCE`/`SimplifyCFG`
and is promoted to a full `O2` `LLJIT` after 64 entries (`XLT_TIER`, `XLT_HOT_THRESHOLD`;
`XLT_SOFTTLB=0` is the slow-path control)
([`reports/xlt-p3.3-softtlb.md`](../reports/xlt-p3.3-softtlb.md)).

Measured on the same host: compiling `mmu16k`'s 32 blocks falls from 2,176.4 ms to 232.2 ms
(**9.37×**, 7.26 ms per block); the 64 KiB MMU benchmark runs at **308–334 MIPS** with a
**99.997 %** SoftTLB hit rate; the 4 MiB thrash benchmark cuts page-table walks from **102,425 to
1,026** (**99.8×**, 163–183 MIPS); and `bench.a64.elf` stays at 4.01–4.09 s (100.00 % cache hit,
17 tiers), so the MMU-off path does not regress. Byte parity is unchanged: `make -C xlt test`
29/29 in both modes (`jit_mmu_test` 124/124), `mmu16k` (470 B, `3e5b9b54…`) and `atpar` (832 B,
`5fe2f402…`) identical across six execution paths, `p2/run.sh` 5/5 in both modes and P1 PASS — the
merge record is [`reports/xlt-p3-merge.md`](../reports/xlt-p3-merge.md).

**P3.6 — the persistent code cache (p36).** `e0d63f5` compiles each region into a
position-independent relocatable ELF object and keeps it in a content-addressed, append-only
`pack.bin` (`xlt/src/code_cache.{h,cpp}`); each record stores the key (guest bytes + translation
ABI), instruction count, tier and a CRC32 of the object, and `flock(LOCK_EX)` serializes writers
across processes. On `e2dc314` a warm 7G boot is **~74 s shorter** than cold (101 s vs 175 s) and
`opt_jit` falls from **71.5 s to 2.9 s**, with 9,130 of 9,184 blocks (99.4 %) restored from disk —
the persistent cache removes the compile part of the boot cost
([`reports/xlt-p36-verify2.md`](../reports/xlt-p36-verify2.md)).

The first combined 7G run on `822fb55` collapsed to 2.2 kIPS. EDK2's
`InvalidateInstructionCacheRange` executes `ic ivau` per cache line, and each one was treated as a
global `code_epoch++`, wiping the code cache and forcing LLVM to recompile the invalidation loop;
`a3c0430` scopes `IC IVAU` invalidation to the compiled page, `b7b2db9` gives the hot tier a
lightweight pass pipeline, `26c42c3` fixes the lane-1 `fmov` and `b93cf17` rearms the timer line
before an update (a lost-IRQ race). The diagnosis is
[`reports/xlt-p3.3-jit-regression.md`](../reports/xlt-p3.3-jit-regression.md); the blocked first
attempt is [`reports/xlt-p3.3-7g.md`](../reports/xlt-p3.3-7g.md).

**The measured 7G run** (clean `b93cf17` snapshot, default JIT, one vCPU, 7G, `bench.sh`): wall
**161.645 s**, serial 10,085 B sha256 `e3cc8826…`, guest time 134.945 s for 624,005,014
instructions (**4.625 MIPS**). The timeline: XNULOADER at 101.4 s, `jumping` at 104.2 s,
`Darwin Kernel Version 22.5.0` at 117.0 s and `pmap_startup` at 121.2 s. `XLTCACHE` at 130.4 s
records 25.46M lookups, L1 99.93 %, L2 5,423, misses 11,539, recompiles 168, promotes 2,157,
epoch flushes 3, reclaimed 11,299; SoftTLB 147.9M/1.61M (98.92 %); PTW 187,684; `p2_steps` 9,692
(0.0016 %); `sync_faults` 0. Against the P2 baseline (t218, 1,762.8 s) that is **10.90×** wall and
**9.76×** instruction rate, and page-table walks fall from 48.3M to 187,684 (**~257×**). Against
TCG's 15.86 s it is still **10.19× slower** (was ~150×); the inline fast path (P3.4) is the next
target. The record is [`reports/xlt-p3.3-7g-rerun.md`](../reports/xlt-p3.3-7g-rerun.md).

The P3 gate criterion — the default JIT reaches at least `pmap_startup` with no engine trap — is
met. The `vm_kern.c:1259` panic that stopped this particular run was fixed afterwards by `b0c6486`
(SBFX/SBFM extract form), and with the later `3599e50`/`67505ad` fixes the payload reaches userland
on `b43eb4c` (see [M2/P2.5](#m2p25-launchd-and-home-screen-parity-p251-reached)); the home-screen
gate is still not claimed as acceptance — the 12G `-smp 4` capture is black and multicore is
nominal (see [open items](#open-items-p25p3-final)). Known limits: `TLBI VAE1` still
invalidates the whole table (P3.4 will add per-VA slots), fetch still uses the 512-entry
`p2.tlb`, a single-entry loop stays cold until `XLT_HOT_THRESHOLD=64`, and epoch-based ORC
reclamation is coarse. The run is also recorded in
[`xlt/qemu/p2/P2.4-STATUS.md`](../xlt/qemu/p2/P2.4-STATUS.md).

### P3.7 Cold-start defaults and the persistent code cache (2026-12-11)

The latest 7G measurements put the benchmark at **35.8×** (xlt 22.9 s vs TCG 817.4 s; the
817.4 s / 22.9 s artifacts still need review before delivery, see §21.1 — until confirmed they are
not the sole basis for the claim). Two tuning
changes explain the current cold start of **121–122 s** (previously 276 s with the old
`XLT_LOOP_HOT=2` default, whose opt_jit alone was 163 s with promotes 4,999): `XLT_LOOP_HOT` now
defaults to 0, and the persistent JIT code cache (`XLT_CACHE`) reuses compiled code across runs.
With the cache, 7G drops from 119.7 s to **42.6 s**, `pmap_startup` from 39.1 s to **16.5 s** and
opt_jit from 52.8 s to **2.5 s**. Start-up is therefore JIT-compilation bound, not execution
bound: under `XLT_LOOP_HOT=2`, opt_jit accounts for 59 % of wall time, so the 276 s figure is a
compiler tax rather than a slow interpreter. The 12G first run under `boot.sh` (TCG 819.0 s / xlt
17.9 s) is retained as a historical number and is not part of the 35.8× 7G baseline. QEMU's main
loop follows the nearest timer deadline via `XLT_IDLE_US` (default 20 µs, patch 0004), replacing
the fixed 200 µs sleep.

## Limitations

- **Coverage is a moving line.** Every instruction the benchmark and tests execute is lifted;
  anything else is an `unsupported` hard stop (`exit 71`). Adding instructions is adding cases to
  the lifter, not plumbing.
- **The 256 MiB window is a fixed map.** The image must fit below it, the stack lives at the top,
  and the benchmark's memory accesses are within it.
- **One host thread.** There is no concurrent translation and no parallel execution; `SMP` is not
  modelled.
- **The JIT has a cache now, not a product.** The P3 code cache and SoftTLB are keyed and
  tiered (cold `FastISel`, hot `O2` above 64 entries), but there is still no on-disk cache, no
  background compilation and no adaptive policy beyond that threshold.
- **Numbers are noisy on a shared host.** The benchmark host also runs other work; the report
  records load averages and medians, and the comparison is pairing-based for that reason.
- **`unsupported` diagnostics are author-facing**, not a guest-visible fault model.
- **P2.4 is gate-met; P2.5 reached userland but the payload is not at SpringBoard yet.** The
  marker-scoped gate is met on `e0b4383` (three fresh 7G runs through
  `pmap_startup`/`vm_page_bootstrap`, t191); the later kernel stops were fixed (`b0c6486` SBFX,
  `3599e50` UDIV, `67505ad` SP bank), and on `b43eb4c` three fresh 7G runs reach the BSD root and
  `launchd` with no panic in the observed window (t260, 669–913 s engine time).
  **P2.5 is state-met on 7G but not at acceptance on 12G.** The merged `5f60c1b` branch has 7G
  `-smp 1` passing the TCG-identical `launchd` errno-8 checkpoint (107 s, 34,497 B `fffab2f4…`,
  one flake), while 12G `-smp 1` reaches the launchd exec and panics in the IPC hash path
  (`ipc_hash.c:286`); no 12G home run exists, and the earlier home timings are withdrawn. SMP
  bring-up needs the MPIDR Aff0 fix (t356) re-run; `FMINNM`/`FMAXNM` are implemented
  and oracle-verified (`6ad8c72`; FMIN/FMAX and the FRINT family were already present), with the
  ISA-gap audit at zero hits on recent runs and only unreachable FP16/PAN forms unimplemented; a
  `movz`/`movk` + `subs` JIT deviation is under investigation (t165). The distro build reaches the
  built-in Shell (1,354 B, sha256 `df7c6c32…`, rc 124) instead of the old 78 B banner stall; a
  payload boot from the distro ESP is still not claimed. See
  [open items](#open-items-p25p3-final) and
  [`xlt/qemu/p2/P2.5-STATUS.md`](../xlt/qemu/p2/P2.5-STATUS.md).
  [`xlt/qemu/p2/P2.5-STATUS.md`](../xlt/qemu/p2/P2.5-STATUS.md).

## Roadmap: from M1 to the accelerator

M1 is the design document's P0 delivered in-tree: ELF loading, region translation, lazy flags,
flat addressing, semihosting, LLJIT, and the benchmark comparison. The remaining phases, with the
design document's acceptance targets:

Note the two naming axes: the design document's P0–P5 are **engine generations**, while
[`xlt/qemu/INTEGRATION.md`](../xlt/qemu/INTEGRATION.md) names its own QEMU-side phases P1–P3 (P1 =
the delivered accelerator skeleton, which is not the design document's "kernel boot" phase). The
table below uses the design-document axis, and the QEMU work that makes it possible is staged in
[`xlt/qemu/p2/PLAN.md`](../xlt/qemu/p2/PLAN.md).

| phase | work | acceptance |
|---|---|---|
| **P0 — prototype, in-tree** (done) | this milestone: the engine, the tests, the benchmark, this document | checksums match TCG/native; ≥1.5× on every test; measured in [the verification report](../reports/xlt-m1-report.md) |
| **P1 — kernel boot** | table-driven decoder; MMU and soft TLB, exceptions, sysregs, generic timer, GICv3 CPU interface, PSCI, `HLT`; T1 template-JIT skeleton; boot to `lsd` | serial aligned with TCG to `lsd` under `cpus=4 fb_beat=0`; single-vCPU boot ≤ 6 min |
| **P2 — userland to home screen** | NEON/FP translation (`tbl`/`zip`/`widen`/`fmla`), atomics/LSE, SMC invalidation, VM integrity, multi page table/ASID; QEMU accel integration; glwire/metalwire unchanged | home screen reachable, ≥ TCG success rate; 13.9 fps path loses no frames; D1/D2 no regression |
| **P3 — tiering, cache, AOT** | T2 background compile and hot swap; on-disk translation cache; boot-trace record/replay; parallel pretranslation; metrics/QMP | second boot translates ≈0; boot ≤ 4 min; cache restore < 100 µs |
| **P4 — SMP** | multi-vCPU threads, TLB shootdown, GIC IPI, spinlock backoff; stage-44 scenario regression | 2–4 vCPUs, 30 min without panic (or a clearly new root cause); 2-vCPU fps ≥ 1.5× |
| **P5 — tuning and delivery** | SIMD/AES, memory backend (hugetlbfs/tmpfs/memfd), cache eviction, boot arguments, docs/CI | all hard targets met; a one-switch `run-darwin.sh` |

The numbers P1–P5 will be measured against are the TCG baselines this repository already has:
about eight minutes from power-on to a drawn SpringBoard frame, and a steady-state median around
13.9 fps at 75 ms per frame at load 5.5–8 (the low 11.7 fps / 87 ms figure is the high-load check).
See [`handover.md`](handover.md). The QEMU-side plan — phases, the 16 hooks, acceptance metrics and
risks — is [`xlt/qemu/INTEGRATION.md`](../xlt/qemu/INTEGRATION.md).

## Where things live

| path | what |
|---|---|
| [`xlt/README.md`](../xlt/README.md) | the tree: build, run, test, dependencies |
| `xlt/src/xlt.h` | the public engine interface: `CpuRegs`, `BlockFn`, `Engine`, `Stats` |
| `xlt/src/xlt_insn.h`, `xlt/src/decode.h` | the neutral instruction model and the decoder interface |
| `xlt/src/lift.h`, `xlt/src/jit.h` | the lifter and JIT interfaces |
| [`xlt/bench/README.md`](../xlt/bench/README.md) | the benchmark image: workloads, checksums, harness |
| [`xlt/bench/RESULTS.md`](../xlt/bench/RESULTS.md) | the recorded TCG baseline runs |
| [`xlt/qemu/README.md`](../xlt/qemu/README.md) | the accelerator's design: threading, exits, memory, cache, plus the P1 quick start |
| [`xlt/qemu/INTEGRATION.md`](../xlt/qemu/INTEGRATION.md) | phases, QEMU hooks, acceptance metrics, risks, P1 status |
| [`xlt/qemu/p1/NOTES.md`](../xlt/qemu/p1/NOTES.md) | the P1 machine and accelerator: limits, registers, evidence |
| [`xlt/qemu/p1/run.sh`](../xlt/qemu/p1/run.sh) | the P1 parity and failure-path suite |
| [`xlt/qemu/p2/PLAN.md`](../xlt/qemu/p2/PLAN.md) | the M2/P2 plan (path A: grow the custom machine) |
| [`xlt/qemu/p2/NOTES.md`](../xlt/qemu/p2/NOTES.md) | P2.1/P2.2 fixtures, oracles and implementation notes |
| [`xlt/qemu/p2/ARM-DETAILS.md`](../xlt/qemu/p2/ARM-DETAILS.md) | vectors, PSTATE/SPSR, ESR/DFSC, PSCI, generic timer and GICv3 register reference |
| [`xlt/qemu/p2/MACHINE-SPEC.md`](../xlt/qemu/p2/MACHINE-SPEC.md) | the P2.4 machine contract: address map, devices, pflash, DTB, PSCI answers |
| [`xlt/qemu/p2/FDT-NOTES.md`](../xlt/qemu/p2/FDT-NOTES.md) | what EDK2 reads from the device tree and the minimal FDT for `-M xlt` |
| [`xlt/qemu/p2/ACCEPTANCE.md`](../xlt/qemu/p2/ACCEPTANCE.md) | the P2.5 boot-parity checklist: markers, timing, screenshot, triage |
| [`xlt/qemu/p2/BOOT-BASELINE.md`](../xlt/qemu/p2/BOOT-BASELINE.md) | the TCG reference capture: recipe, markers, 486.96 s home screen, screenshot hash |
| [`xlt/qemu/p2/BOOT-HARNESS.md`](../xlt/qemu/p2/BOOT-HARNESS.md) | the boot harness: markers, screendump/lit rule, single-vCPU diagnostics |
| [`xlt/qemu/p2/P2.4-STATUS.md`](../xlt/qemu/p2/P2.4-STATUS.md) | where the firmware/payload bring-up stands and why |
| [`xlt/qemu/p2/P2.5-PLAN.md`](../xlt/qemu/p2/P2.5-PLAN.md) | P2.5 plan: home-screen parity, acceptance, `bench.sh` contract, milestones and risks |
| [`xlt/qemu/p2/P2.5-STATUS.md`](../xlt/qemu/p2/P2.5-STATUS.md) | P2.5.0 bring-up state: devices, stop ladder, bench baseline, open items |
| [`reports/xlt-p3-merge.md`](../reports/xlt-p3-merge.md) | the P3 merge and verification record; the measured 7G rerun is [`reports/xlt-p3.3-7g-rerun.md`](../reports/xlt-p3.3-7g-rerun.md) |
| [`xlt/qemu/p2/bench.sh`](../xlt/qemu/p2/bench.sh) | the P2.5 single-run measurement harness: timeline, screenshot rule, fps |
| [`xlt/qemu/build-qemu.sh`](../xlt/qemu/build-qemu.sh), [`xlt/qemu/build-xlt.sh`](../xlt/qemu/build-xlt.sh), [`xlt/qemu/patches/`](../xlt/qemu/patches/) | pristine-tree build, patched-tree build, the two patches |
| `xlt/src/libxlt.h`, `xlt/src/libxlt_c.h` | the host-neutral engine facade and the C ABI QEMU links against |
| [`reports/xlt-m1-report.md`](../reports/xlt-m1-report.md) | the independent M1 verification report |
| [`reports/xlt-m2-p1-report.md`](../reports/xlt-m2-p1-report.md) | the independent M2/P1 verification report |
| [`reports/xlt-m2-p2-report.md`](../reports/xlt-m2-p2-report.md) | the P2.1–P2.3 evidence report (MMU, exceptions, GICv3/timer) |
| [`docs/phases.md`](phases.md) | the milestone list and its acceptance commands |
| [`docs/adr/ADR-001-qemu-fork.md`](adr/ADR-001-qemu-fork.md) | the QEMU fork decision, and the "core changes at zero" rule M2 has to negotiate |

The full design — the three-tier execution model (T0 interpreter, T1 copy-and-patch templates, T2
LLVM hot regions), the memory and SIMD plans, the cache format and the phase estimates — lives
outside this repository in `/home/lshan/dsh.MD/iosvm-新转译架构.md` (Chinese); this document and the
accelerator design are the in-tree subset that M1 and M2 need.
