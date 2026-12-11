# TCG ground truth: launchd-exec window, `halt -5`, and BSD-root continuation (t359)

Purpose: TCG reference for the two new xlt stops on `a31aeb3` — (a) 12G `-smp 1` hang at
`hakios: exec pid=1 path=/sbin/launchd`, (b) 7G/12G smp4 early passes (`halt -5`,
`IOKitBSDInit.cpp:1042`). TCG = `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64`
(pristine 8.2.2), harness `xlt/qemu/p2/boot.sh` from the t357 snapshot.

## 1. 12G TCG `-smp 1`: launchd-exec window is **not** silent

Run: `boot12g` recipe, pristine APFS image sha `3c5c5300…`, private sparse RAM image,
`-M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 12G -accel tcg,tb-size=1536`, 1800 s cap.

| marker | wall |
|---|---|
| loader | +10 s |
| darwin/pages/mac | +13 s |
| `hakios: exec pid=1 path=/usr/appleinternal/sbin/launchd.development` / `/sbin/launchd` | ≈ +90 s (between mac and lsd) |
| lsd | +108 s |
| frames | +95 s (first non-black frame: 12,653 B, lit 0.0107) |
| **home** | **+993 s**, 259,448 B, lit **0.4091** (`shot-t993.png`) |
| serial | 436,719 B sha256 `126c7768094fbde8…` |

Exec-window probe (QMP `stop` → `info registers` → `cont`, 40 samples × 2 s, 85.1 s total,
starting at the first `/sbin/launchd` exec line):

- 40/40 samples show a live PC. Kernel PCs dominate (`_…+0x…`: `0xfffffff00759a174`,
  `0xfffffff007459080`, `0xfffffff007405590`, `0xfffffff0074644a8/450c`), interleaved with
  userland PCs (`0x00000001a31268f0`, `0x00000001f4063e04`, `0x00000001b75914e0`).
- Serial grew in **every** 2 s interval: first ten deltas 1,751 / 1,241 / 845 / 3,179 /
  2,675 / 1,306 / 2,183 / 5,618 / 6,012 / 4,737 bytes (86,077 → 204,123 B in the window;
  final 436,719 B).
- `-d int` slice over the same 85.1 s: **17,498 IRQ exceptions ⇒ ≈206 IRQ/s**, 0
  synchronous exceptions; the whole run logged 57,850 IRQs.

**Conclusion:** TCG executes continuously through the exec window and reaches home ~900 s
after the launchd exec line (frames/logo within ~5 s). There is no "exec then long silence"
window on TCG; xlt's 12G smp1 hang is xlt-specific (no panic, no END OF LOG, serial frozen
at 9,285 B while the vCPU burned 95–97 % host CPU).

## 2. 12G TCG `-smp 4`: `halt -5` is generic, `IOKitBSDInit` is not

TCG 12G smp4 reference (t341, same binary/recipe; home PASS +817 s, serial 541,531 B
`aeae48de…`, home shot 301,855 B lit 0.4320): *this run was not repeated* because
`/data3` hit 100 % and both `ram.img` images would risk SIGBUS (see §4); the serial is a
complete, same-binary TCG 12G smp4 capture.

- `cpu N failed to halt with error -5: halt not supported for this configuration` **does
  occur on TCG** — three lines (cpu 0/2/3) at serial line 4971, but only **after userland
  is fully up**, while handling a `Ticket spinlock` timeout panic on cpu1
  (`caller 0xfffffff0072eacd4`), followed by `Debugger synchronization timed out; waited
  4800000 nanoseconds` and `!! debugger synchronization failed, no stackshot !!`.
  So the `-5` message is a QEMU/XNU panic-path artifact, **not xlt-specific**.
- `IOKitBSDInit.cpp:1042` occurs **0 times** in the TCG smp4 serial: TCG reaches home and
  only later panics in a spinlock, whereas xlt (t357) panics at IOKitBSDInit at mac+74 s
  with **no frames/home**.
- Caller `0xfffffff007aed1c0` in the xlt panic is `_panic_with_options+0x0` per
  `kernel.syms` — it is the panic entry frame, not the assertion site; the assertion site
  is inside IOKitBSDInit code and must be symbolized from the xlt-side PC, not this caller.

## 3. 7G TCG `-smp 4`: continues far past BSD root

7G TCG smp4 (boot.sh `--machine virt --smp 4 --mem 7G`, private sparse image, 120 s cap;
serial 94,527 B sha256 `d9b01bc130bb05a0…`, screenshot 14,316 B lit 0.0985):

- `4 of 4 processors are running`, then `BSD root: md0`, then **24 exec lines** including
  `/sbin/launchd`, `/usr/appleinternal/sbin/launchd.development`, `powerd.bundle/powerd`,
  `/redwood/bin/var_store`, `/redwood/bin/net_test`, xpcproxy and SBRendererService
  (12G-style launchd activity); `hakios-cpu` / `hakios-hostcpu` accounting lines continue.
- No panic and no END OF LOG inside the 120 s window; the run was cut while userland was
  active (lsd/frames/home markers are 12G-only milestones and do not apply to 7G).
- So TCG 7G smp4 is already in userland at a point where xlt (t357) is stuck at
  `BSD root: md0` with 8,507 B serial and no further output.

## 4. Environment note (why no fresh 12G smp4)

`/data3` reached 100 % during this task (12 GiB memory-backend files + screenshots); one
earlier smp4 attempt died with QEMU **SIGBUS** at 256 s (serial 241,208 B `a7b51106…`,
boot.sh summary `总线错误`) before frames — consistent with a file-backed RAM image on a
full filesystem. The smp1 run used `/data2` and completed; images were deleted after use.
The 12G smp4 numbers above therefore use the t341 capture (identical TCG binary + recipe)
rather than a fresh run, and this is stated explicitly.

## 5. Artifacts

`/data3/xlt-logs/t359/`:
- `12g-tcg-smp1/` — serial.log (436,719 B `126c7768…`), shot-t993.png (home), out,
  command; `exec-window.json` (40 QMP samples, int-log offsets);
  `int.log` (QEMU `-d int`, 82 MB, 57,850 IRQ total);
- `7g-smp4/` — serial.log (94,527 B `d9b01bc1…`), shot-final.png (lit 0.0985), out;
- `12g-smp4/` — failed SIGBUS attempt (serial 241,208 B `a7b51106…`) kept as evidence;
- reference t341: `/data3/xlt-logs/t341/smp4/` (serial 541,531 B `aeae48de…`, home shot);
  kernel symbols `/data3/xlt-logs/t264/kernel.syms`.

Commands in `12g-tcg-smp1/command.txt` / boot.sh `--out` manifests; QMP sampling via
`/data2/xlt-work/t359/watch_exec.py`.
