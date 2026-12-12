# xlt P2.5 integration verification — merged tip `5f60c1b` (t349, final)

Clean-snapshot independent verification of the merged `feat/xlt-translator` tip
`5f60c1b1e6a53339eed57d4e7ecf310f9fe92988` (= `af13e23` + p25 line `8cd11c3`, t348 merge).
All runs used a fresh `git archive` tree, the branch-patched QEMU and fresh NVRAM copies.
Scope note: the guest boot path exercises **one core** (PSCI CPU_ON is never called on
this path, t338); multi-core home-screen parity remains a documented open item.

## 1. Build identity

| item | value |
|---|---|
| snapshot | `git archive 5f60c1b` → `/data2/xlt-work/t349/verify` (883 files) |
| xlt | `xlt/build/xlt` 256-bit sha256 `11b71be1eda92f2c76069804e5eada113bbd16d50a762c806748d584f3ed4eee` |
| warnings | 191 total, all `llvm-` headers, **0 non-LLVM** |
| tests | `make -C xlt test` → **38/38 PASS** |
| QEMU | pristine 8.2.2 + repo patches 0001–0004, `QEMU_WORK_DIR=/data3/xlt-work/t349/qemu`; binary 118,015,128 B sha256 `7d755acf42dfb98a6766da76b90a70af29b123d5b26e4b4ac3ea873f10f05e3b` |

## 2. Regressions (all PASS)

- **P1**: `xlt/qemu/p1/run.sh` PASS (parity, determinism, four failure paths).
- **P2** (`XLT_TCG_QEMU`/`XLT_XLT_QEMU` pointed at the two builds): six fixtures byte-identical —
  `p2-mmu 259 B`, `p2-semihost 19 B`, `p2-exc 419 B`, `p2-irq 316 B`, `p2-exc-off 26 B`,
  `p2-uaddlp 759 B`; runner `PASS`.
- Fixtures (TCG vs xlt, byte-identical):
  | fixture | bytes | sha256[:16] |
  |---|---|---|
  | mmu16k | 470 | `3e5b9b54…` |
  | lazy (EL1t, scratch t344) | 231 | `d528e50f…` |
  | nested (EL1t, scratch t344) | 122 | `89629db4…` |
  | satshift | 561 | `1d4a12fc…` |
  | uaddlp | 759 | `3313d214…` |
  | mmu-neg (t333 scratch) | — | present, not in-tree |
- **distro** (AAVMF 64 MiB pflash, t344 vars seed, no ESP): 1,354 B, rc 124, last line `Shell>`.
  sha256 `d476c2f9…` — the byte count matches the t343/t348 reference; sha differs from
  `df7c6c32…` only because the NVRAM seed differs (t344 already recorded seed dependency
  `c80f7506…` vs t185 `b3b855c5…`).

## 3. 7G (fresh vars, branch QEMU, `-smp` 1/4/2)

| run | rc | wall | serial | result |
|---|---|---|---|---|
| smp1-1 | 124 | 600 s | 127 B `26b27545…` | **flake**: `Synchronous Exception at 0x00000001FF845F80` in early firmware, no engine trap |
| smp1-2 | 0 | 107 s | 34,497 B `fffab2f4…` | launchd `errno 8 @kern_exec.c:7161` panic; MAC init; `exec /sbin/launchd` attempted |
| smp4-1 | 124 | 600 s | 15,223 B `8218ef4f…` | kernel **nested panic** (entry count ≥2), stalls mid-`kmem_large_ranges`, no END OF LOG |
| smp2-1 | 124 | 600 s | 17,938 B `c5ef004d…` | kernel **nested panic**, stalls mid-`kmem_datae_meta` |

`qemu.err` is 0 B in all four runs (no engine trap). smp1 reproduces the gate shape
(errno 8, no nested); smp4/smp2 still hit the multi-core nested-panic path (t344 shape).
`MACH_PORT_VALID` / `ipc_entry.c:247`: **0 occurrences** in any 7G serial.

## 4. 12G `-smp 1` xlt (t349 step 4)

Harness: `xlt/qemu/p2/boot.sh` from the snapshot, pristine 12 GiB image (APFS sha
`3c5c5300…`), ESP copy `/data3/xlt-work/t349/esp` (with `startup.nsh` = `\EFI\BOOT\BOOTAA64.EFI`),
`-smp 1 --mem 12G --timeout 1800`, load ≈11–13, duration wall clock.

### 4.1 P2 mode (`XLT_JIT_MMU=0`)

```
/data3/xlt-work/t349/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64 -M xlt -accel xlt \
  -cpu cortex-a76 -smp 1 -m 12G -drive if=pflash,...efi64.fd -drive ...vars.fd \
  -drive file=fat:rw:/data3/xlt-work/t349/esp,... -device loader,file=payload.bin,addr=0xF0000000 \
  -device ramfb ... --ram-img ram12g.img --vars-fresh --timeout 1800
```
- markers: loader +714 s, darwin +1087 s, pages +1142 s, mac +1235 s; **frames/home never**;
  timeout 1800 s (serial 26,264 B sha256 `f70b3919…`).
- first exception/panic: `panic(cpu 0 caller 0xfffffff007aed1c0): ipc_hash.c:286 Assertion
  failed: entry == &table[index]` (serial line 145); `MACH_PORT_VALID`: **0**.
- no screenshots (boot.sh captures only after `frames`).

### 4.2 Default JIT

- markers: loader +41 s, darwin +45 s, pages +47 s, mac +69 s; **frames/home never**;
  duration 117 s, serial 36,096 B sha256 `f2eb7859…`; panic **same** `ipc_hash.c:286`
  (line 144), Stackshot, END OF LOG; `MACH_PORT_VALID`: **0**.

So on this merged tip, 12G `-smp 1` does **not** reach launchd/frames: it stops earlier at
`ipc_hash.c:286` (both P2 and JIT). `ipc_entry.c:247 MACH_PORT_VALID` (code2 t351) was **not**
reproduced here (0/2); the first kernel panic in this recipe is `ipc_hash.c:286`.

Command lines and serials: `/data3/xlt-logs/t349/12g-xlt{, -jit}/{command.txt,serial.log}`.

## 5. TCG 12G reference (previous t341, same host class)

- smp4: home +817 s, duration 821 s, serial 541,531 B `aeae48de…`, shots 8,061 B lit 0 →
  12,653 B lit 0.0107 → 301,855 B lit 0.4320 (home).
- smp1: home +1260 s, duration 1263 s, serial 449,293 B `ed91a5b2…`, home 308,329 B lit 0.4275.
xlt's 12G numbers above are far short of that: single-vCPU xlt reaches `mac` only.

## 6. Provenance of “22.9 s smp4 home / 18.0 s smp1 home”

**无证据.** Neither number appears in any report, run log or serial under my artifacts
(`grep -r` over `/data3/xlt-logs`, `/data3/xlt-work-t277`, `/data2/xlt-work` → no match), and no
run of mine ever reached home on 12G. The only homes on record are the TCG t341 ones above
(+817 s / +1260 s). The `t277` logs are 1 GiB short runs that only reached EDK2 screens
(800×600); they cannot support a 22.9 s home claim. The two numbers should be treated as
unsupported unless their source produces serial/markers/screenshot; docs should not use them.

## 7. Verdict

- Build/tests/P1/P2/fixtures/distro: **PASS** on `5f60c1b`.
- Single-core numbers are valid; multi-core guest boot still hits the PSCI/nested-panic open
  item (documented, not invested further per captain m19355/m19378).
- 12G `-smp 1` gate: **FAIL** at `ipc_hash.c:286` (both modes), below launchd/frames/home.
  This is the next engine gate after the 7G errno-8 stop.
- Flake to keep on record: smp1-1 early firmware `Synchronous Exception at
  0x00000001FF845F80` (127 B serial) with an otherwise identical configuration; smp1-2 passed.

## 8. Artifacts

`/data3/xlt-logs/t349/`: `xlt-build.log`, `qemu-build.log`, `tests.log`, `p1.log`, `p2.log`,
`distro-shell/`, `7g-smp1-1/`, `7g-smp1-2/`, `7g-smp4-1/`, `7g-smp2-1/`, `12g-xlt/`,
`12g-xlt-jit/`, `run_all.out`, fixture outputs/logs. Snapshot `/data2/xlt-work/t349/verify`.
