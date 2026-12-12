<!-- SPDX-License-Identifier: MIT -->
# xlt P2.4 — TCG reference for the real payload-chain boot (EDK2 → XNULOADER → Darwin)

Task: t133 (exp), attempt `3c22c8af-7849-41f0-aa93-6e22c6734274`.
Date: 2026-12-05. Host: 2x Xeon E5-2698B v3, 32 threads, Linux 7.0.0-42-generic.
QEMU: pristine `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64` (upstream 8.2.2 + no xlt patches),
sha256 `efe5cd1f05838bb96534eb08d76a1ac87f7e5d5eef17c155364f51e68a3f84fe`.

This is the reference for t132 (code's payload-chain attempt on `-M xlt`). The reference uses the
same input set that [xlt/qemu/p2/BOOT-BASELINE.md](../xlt/qemu/p2/BOOT-BASELINE.md) §3 specifies, i.e. the `p2-fixtures` ESP and the
`0xF0000000` loader payload, plus the t112 DEBUG firmware pair with a **fresh VARS copy per run**.
The CPU starts in pflash (firmware path): no `-kernel`, no `-dtb`, no ramfb, serial only.

## 1. Inputs (sha256)

| input | path | bytes | sha256 |
|---|---|---|---|
| DEBUG firmware | `/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd` | 67,108,864 | `2b7fa1f7c487616537a0dc83cc3857d8e42f40dcd0d153b21d7e30ca61ce5b11` |
| VARS seed (copied fresh per run) | `/home/lshan/xlt/edk2-debug/QEMU_VARS_64M.fd` | 67,108,864 | `1b48a28501c746199b144895ee2c2a5e256b8b36cdc902886d29af6e8a72246d` |
| ESP (vvfat dir) | `/data2/xlt-work/t133/esp` | — | copied from `/data3/xlt-work/p2-fixtures/boot/esp` |
| ESP loader | `esp/EFI/BOOT/BOOTAA64.EFI` (XNULOADER) | 70,656 | `90635665281d979de65cc178bb20b409a54ab395d1a0ac0f6d533090b489643a` |
| ESP payload | `esp/EFI/hakios/payload.bin` | 25,601,640 | `8e918e04dc9bf0e719915ae367d5b4fecee0d82dbbc6714bebdbb4a3dc555ff9` |
| ESP startup.nsh | `esp/startup.nsh` (`fs0:\EFI\BOOT\BOOTAA64.EFI`) | 29 | `7da73d5c619b7bbcbbc9d20b894b62fae55ef5dabe9f4775911cd753fe38e3c8` |
| loader payload | `/data3/xlt-work/p2-fixtures/boot/images/payload.bin` | 19,969,368 | `74a987b8e6f9f3aec34129f2801463669c287683e4c565403736ad9f1198d9c6` |
| TCG QEMU | `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64` | 101,960,008 | `efe5cd1f05838bb96534eb08d76a1ac87f7e5d5eef17c155364f51e68a3f84fe` |

The loader payload's embedded cmdline is
`loader_return_after=1440 epoch=1795883523 virtio_input=1 cpus=4 fb_beat=0`.
The ESP's 25.6 MB `payload.bin` is the XNULOADER-side image; its embedded cmdline is older
(`loader_return_after=40 epoch=1794830459 ...`) — see §7.

## 2. Exact command line

Identical for both topologies except `-smp`; run under `timeout 900`:

```sh
/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64 \
  -M virt,gic-version=3 -accel tcg,tb-size=1536 -cpu cortex-a76 -smp 1 -m 12G -net none \
  -drive if=pflash,format=raw,readonly=on,file=/home/lshan/xlt/edk2-debug/QEMU_EFI_64M.fd \
  -drive if=pflash,format=raw,file=<fresh-copy-of-QEMU_VARS_64M.fd> \
  -drive file=fat:rw:/data2/xlt-work/t133/esp,format=raw,if=none,id=esp0 \
  -device virtio-blk-device,drive=esp0 \
  -device loader,file=/data3/xlt-work/p2-fixtures/boot/images/payload.bin,addr=0xF0000000,force-raw=on \
  -display none -serial file:<serial.log> -monitor none -no-reboot
```

The harness is `/data2/xlt-work/t133/run_one.py` (`--smp 1|4 --tag <tag> --timeout 900`); it copies
a fresh VARS file per run and writes `command-<tag>.txt`, `err-<tag>.log`, `rc-<tag>.txt` and a
20 ms serial-size poll into `timeline-<tag>.tsv`. Marker extraction: `/data2/xlt-work/t133/analyze.py`.

## 3. Runs (serial bytes, sha256, wall)

| tag | smp | rc | wall | serial bytes | serial sha256 | prefix* bytes | prefix sha256 |
|---|---|---|---|---|---|---|---|
| smp1-r1 | 1 | 0 | ~9 s (not instrumented) | 57,203 | `36dd11ee8aee7c741ccca14e96b338b62e9d7a2f8b4a4e33ceec5066241dec50` | 26,656 | `6723e21de7726f9312fd1d76d4bf9c5bcf5b70fa3b925e9737ca05b21a25afb4` |
| smp1-r2 | 1 | 0 | 8.946 s | 57,193 | `3d1938a93d31b2d4555fa3faa67220e3dc62014d8dedcbb1ce613a04818263f7` | 26,656 | `6723e21de7726f9312fd1d76d4bf9c5bcf5b70fa3b925e9737ca05b21a25afb4` |
| smp1-r3 | 1 | 0 | 9.247 s | 57,160 | `5dc3a9f57b7cfda0e39a2e663eeb746c12a5d7b56202f3caf6490e584cf57f52` | 26,656 | `6723e21de7726f9312fd1d76d4bf9c5bcf5b70fa3b925e9737ca05b21a25afb4` |
| smp4-r1 | 4 | 0 | 9.188 s | 60,095 | `94e6f52e53c665cd7c854db1c81fd08ea19ce57f7b12b78f7cc4204cc5271451` | 26,662 | `f4f17227b4ac2d0b94c34abc863bfcb56d7a907178a1210e2936b8b76f35cb2e` |
| smp4-r2 | 4 | 0 | 8.863 s | 60,084 | `c4c98f412701a8152ec70bc97018624ffda77717094defcc73bf78f62309f42d` | 26,662 | `f4f17227b4ac2d0b94c34abc863bfcb56d7a907178a1210e2936b8b76f35cb2e` |
| smp1-icount-r1 | 1 | -9 (aborted) | 743.6 s | 24,835 (stalled in Bds) | — | — | — |

\* prefix = bytes `[0, end-of-Darwin-version-line)`: the serial through
`Darwin Kernel Version 22.5.0: ... DEVELOPMENT_ARM64_BCM2837\r\n`, i.e. everything up to the kernel
handoff. Within one topology this prefix is **byte-identical across runs** (smp1 3/3, smp4 2/2).

Determinism statement:

- Full serial logs are **not** byte-identical across runs and cannot be: XNU seeds its KASLR/zone
  layout and prints timing-dependent values after handoff. smp1-r2 vs smp1-r3 differ in 642 lines,
  all at/after `pmap_startup() init/release time: <microsec>` — kernel timing digits, randomized
  zone ranges (`compressor`/`zones`/`kmem_*` addresses differ) and panic stackshot register values.
- The deterministic artifact for grading/reproduction is the **26,656 B prefix** above
  (smp1) / 26,662 B (smp4), whose sha256 is stable and identical for the same topology. The marker
  **offsets** in §4 are also stable across runs (only numeric contents differ after 26,691 B).
- A deterministic full-log attempt with `-icount shift=0,sleep=off` was not viable: UEFI `Stall()`
  loops consume virtual nanoseconds proportional to instructions, so the boot sat in the Bds phase
  at 24,835 B after 12.4 min (killed). Use the canonical command and compare the prefix hash plus
  the marker table; do not gate on full-serial byte equality.

## 4. Marker ladder — smp1 = authoritative for "EDK2 → XNULOADER" (t132 topology)

Offsets are identical in smp1-r1/r2/r3; times are from smp1-r2's 20 ms timeline (wall, host-load
dependent: ±0.1–0.3 s between runs).

| marker | offset | end | elapsed |
|---|---|---|---|
| first `Loading driver` | 3,474 | 3,488 | 0.463 s |
| last `BdsDxe: starting Boot` | 25,094 | 25,115 | 5.951 s |
| `== XNULOADER v3 ==` | 25,206 | 25,224 | 5.951 s |
| `hello hakios-kernel!` | 25,452 | 25,472 | 5.971 s |
| `Darwin Kernel Version` | 26,516 | 26,537 | 7.056 s |
| `pmap_startup` | 26,656 | 26,668 | 7.117 s |
| `vm_page_bootstrap` | 26,754 | 26,771 | 7.117 s |
| `MAC Framework successfully` | 31,051 | 31,077 | 7.438 s |
| `panic(cpu` | 32,391 | 32,400 | 8.302 s |
| `** Stackshot Succeeded **` | 35,277 | 35,302 | 8.343 s |
| `== END OF LOG ==` | 57,175 | 57,191 | 8.423 s |

`Loading driver` count: **84**. Serial: 57,193 B, `3d1938a9…` (r2). No `EDK II` banner string appears
in the serial (the first firmware output is driver loading); use the `Loading driver`/Bds markers.

## 5. Marker ladder — smp4 = payload/XNU topology (`cpus=4`)

Same order and offsets shifted by +6 B from the Darwin line onward (the first `Darwin Kernel Version`
occurrence is at 26,522; EDK2 output before XNULOADER is identical). From smp4-r2:

| marker | offset | end | elapsed |
|---|---|---|---|
| first `Loading driver` | 3,474 | 3,488 | 0.463 s |
| last `BdsDxe: starting Boot` | 25,094 | 25,115 | 5.990 s |
| `== XNULOADER v3 ==` | 25,206 | 25,224 | 5.990 s |
| `hello hakios-kernel!` | 25,452 | 25,472 | 5.990 s |
| `Darwin Kernel Version` | 26,522 | 26,543 | 7.075 s |
| `pmap_startup` | 26,662 | 26,674 | 7.135 s |
| `vm_page_bootstrap` | 26,760 | 26,777 | 7.135 s |
| `MAC Framework successfully` | 31,200 | 31,226 | 7.597 s |
| `panic(cpu` | 32,585 | 32,594 | 8.240 s |
| `** Stackshot Succeeded **` | 35,702 | 35,727 | 8.281 s |
| `== END OF LOG ==` | 60,066 | 60,082 | 8.361 s |

`Loading driver` count: **84**. Serial: 60,084 B, `c4c98f41…` (r2).

## 6. Topology answer

- `-smp 1` reaches `== XNULOADER v3 ==` (5.95 s), the hakios handoff line and the full
  `Darwin Kernel Version 22.5.0` banner (7.06 s). Minimum topology for **EDK2 → XNULOADER → Darwin**
  is therefore **1 vCPU**; no SMP-specific output or panic appears before Darwin.
- `-smp 4` (which matches the loader payload's `cpus=4`) does **not** get further: both topologies
  end at the same post-Darwin launchd panic ~8.3 s after boot (see §7). The launchd failure is not
  CPU-count-driven.
- Neither topology reaches the home screen (`frames`/`home` not present); this ladder is serial-only
  and ends at the panic. Per [BOOT-BASELINE.md](../xlt/qemu/p2/BOOT-BASELINE.md), `cpus=4` matters only for the later P2.5
  home-screen parity, not for the EDK2→XNULOADER gate.
- Authoritative ladder for t132 (`-M xlt`, `max_cpus=1`): **smp1** §4. For a future xlt SMP run:
  smp4 §5.

## 7. Panic (post-gate, expected on this input set)

Both topologies print the same XNU panic after the Darwin banner and MAC Framework init:

```
panic(cpu 0 caller 0xfffffff007831858): Process 1 exec of /sbin/launchd failed, errno 8 @kern_exec.c:7161
Debugger message: panic
=== START OF PANIC LOG ===
...
** Stackshot Succeeded **
== END OF LOG ==
```

Kernel: `Darwin Kernel Version 22.5.0: Fri Nov 20 12:35:43 CST 2026;
lshan:xnu-8796.121.2[xnu-8796.121.2-dirty]/BUILD/obj/DEVELOPMENT_ARM64_BCM2837`.

The failure is `ENOEXEC` on `/sbin/launchd` from the ESP's 25.6 MB `payload.bin` (whose embedded
cmdline is the older `loader_return_after=40`), not a CPU-count or firmware issue. t132 should gate
on the EDK2→XNULOADER→Darwin ladder (markers §4), not on getting past this panic.

## 8. Diff guide for code (t132 xlt vs this reference)

- xlt cannot match TCG serial bytes: xlt shifts module load addresses (e.g. DxeCore
  `0x4795E000` vs TCG `0x4785F000` at 2G) and memory size differs (12G vs t132's 7G/2G), so
  `Loading driver at 0x…`, DxeCore base lines, HOB addresses and `add-symbol-file` addresses will
  differ. Compare **marker strings, their order, and the byte offsets/timings after normalizing
  addresses**, not the whole serial.
- Expected first markers and order (smp1, 12G reference): first `Loading driver` (any address) →
  84 total → `BdsDxe: starting Boot` → `== XNULOADER v3 ==` → `hello hakios-kernel!` →
  `Darwin Kernel Version` → kernel log (`pmap_startup`, `vm_page_bootstrap`, `MAC Framework`).
- The first TCG-vs-xlt structural divergence (if any) shows up before these markers; report the
  last matched marker + serial offset, as in the earlier t95/t114 oracles.
- Reference prefix hashes for "unchanged up to kernel handoff": smp1 26,656 B
  `6723e21d…` (3/3); smp4 26,662 B `f4f17227…` (2/2).

## 9. Reproduce

```sh
# smp1 (authoritative for EDK2->XNULOADER)
python3 /data2/xlt-work/t133/run_one.py --smp 1 --tag my-smp1 --timeout 900
python3 /data2/xlt-work/t133/analyze.py \
  /data3/xlt-logs/t133/serial-my-smp1.log /data3/xlt-logs/t133/timeline-my-smp1.tsv
# smp4 (payload cpus=4 topology)
python3 /data2/xlt-work/t133/run_one.py --smp 4 --tag my-smp4 --timeout 900
```

Raw logs: `/data3/xlt-logs/t133/serial-smp{1,4}-r*.log`, timelines, `err-*.log`, `rc-*.txt`,
`command-*.txt`. The aborted `-icount` run's log is `serial-smp1-icount-r1.log`.

## 10. Gates

- `python3 tools/provenance-check.py --root .` — see run log (this report only).
- `python3 tools/check-links.py` — pre-existing baseline, unrelated to this report.
