# TCG IOKit matching/notification reference (t230)

SPDX-License-Identifier: MIT

## Status and scope

Short reference only. Captain message m13163 (2026-12-07 19:45) says code2's t225
call-hook already established the root cause of the IOKit `waitForMatchingService`
stall: the guest asks for a real 30 s wall-clock wait while xlt is ~2 orders of
magnitude slower, so the matching thread is not lost in the engine. The sequence
below is therefore **not** a required oracle for t225; it is recorded for the P2.5
timeline and as evidence about what the boot firmware/kernel actually does in this
payload.

One 7G TCG run (plus two discarded attempts while fixing the breakpoint method) was
already made before that message. No further 7G runs were started.

## Reproduce

- TCG: `/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64` (101,960,008 B).
- Command: `-M virt,gic-version=3 -cpu cortex-a76 -smp 1 -m 7G -accel tcg,tb-size=1536`,
  DEBUG 64M pflash (`/data3/xlt-work/p2-fixtures/boot/images/efi64.fd`), fresh vars copy
  from `/data2/xlt-work/t169/vars-7g-d2.fd`, vvfat ESP `/data2/xlt-work/t133/esp`,
  payload `/data3/xlt-work/p2-fixtures/boot/images/payload.bin` at `0xF0000000`,
  `-serial file:... -gdb tcp:127.0.0.1:12651 -S -no-reboot`.
- Guest: kernel entry `0xFFFFFFF00745D4A8` (payload Mach-O `__start`), no KASLR slide.
- RSP client: `/data2/xlt-work/t230/rsp_iokit.py` (gdb's g packet was rejected by this
  QEMU build with `Truncated register 37`). Breakpoints are software `Z0` patched by
  physical address until the kernel enables the MMU, then by full kernel VA; each hit
  is stepped over (`z0; s; Z0`) because QEMU re-reports the same PC otherwise.
- Artifacts: `/data3/xlt-logs/t230/hits.jsonl`
  (sha256 `80dfde1879b1acff56f04c5efa29f6b7962752141d9a9c263019ba6369622e65`),
  `/data3/xlt-logs/t230/serial.log`
  (32,258 B, sha256 `5e09639d9ef7201b7b144fc0217c1d24ac70907dcf435aa77a510732b9e9a8b4`).

Guest serial timeline of this run: `pmap_startup()` and `vm_page_bootstrap` at
~7.86 s, `MAC Framework successfully initialized` ~8.3 s, then
`panic(cpu 0 caller 0xfffffff007831858): Process 1 exec of /sbin/launchd failed,
errno 8 @kern_exec.c:7161` and stackshot/`== END OF LOG ==`. That is the same early
launchd failure as the t133 1-vCPU/12G TCG runs (this payload never reaches BSD root).

## Observed sequence (host time from client start; kernel entry at t=7.86 s)

| t (s) | function | notable arguments |
|---|---|---|
| 58.5–59.3 | `IOService::start` ×4 | nested platform/boot-device starts (`x0` = service, `x1` = provider) |
| 59.74 | `StartIOKitMatching` | `x0=0x7020010`, `x1..x3` contain ASCII `PE_lockdown`; called from `kernel_bootstrap_thread` (LR `0xfffffff007312c94`, after `PE_lockdown_iokit`) |
| 59.98 | `IOPlatformExpertDevice::startIOServiceMatching` | `x0` = `IOPlatformExpertDevice`; calls `IOWorkLoop::workLoop()` and arms the work loop |
| 60.25, 60.48 | `IOService::matchPassive` ×2 | `x0=IOPlatformExpertDevice`, `x1` = personality dictionary |
| 60.73 | `IOPlatformExpert::start` | `x0=IOPlatformExpert`, `x1=IOPlatformExpertDevice` |
| 60.9–62.5 | `IOService::start` ×5 | platform expert and children; nested matching |
| 62.14 | `IOService::serviceMatching(char*)` | `"IOPMPowerSource"` (static string at `0xfffffff00716b521`) |
| 62.79 | `bsd_init` | `x0=0`, `x1=0xfffffff007090670` — called right after `StartIOKitMatching` in `kernel_bootstrap_thread` |
| 63.34 | `IOService::serviceMatching(OSString*)` | OSString object `0xfffffff4e882eaa0` |
| 63.55 | `IOService::waitForMatchingService` | `x0` = dictionary `0xfffffff31be55440`, `x1=0x5f5e100` = **0.1 s** |
| 63.80 | `waitForMatchingServiceWithToken` | same dictionary, token `0` |
| 64.0, 64.2, 64.75 | `IOService::matchPassive` ×3 | matching attempts for that dictionary |
| 65.03 | `IOService::serviceMatching(char*)` | `"IOPlatformExpert"` (`0xfffffff00716d66c`) |
| 65.28 | `IOService::waitForMatchingService` | same dictionary, `x1=0x6fc23ac00` = **30 s** |
| 65.52 | `waitForMatchingServiceWithToken` | same dictionary, token `0` |
| 65.86–66.43 | `IOService::start` ×3 | further device starts while the 30 s wait is pending |

## What this says about the engine's stall

- The 30 s wait is a real guest-side timeout (`IOService::waitForMatchingService`
  `x1 = 0x6fc23ac00` ns), entered at host t≈65.3 s in this run. The guest continues
  starting other services while the wait is pending; the kernel panics on launchd
  exec before that timeout can expire (serial panic at t≈69 s host). The call does
  not "go missing": the same dictionary/token path is visible in
  `waitForMatchingServiceWithToken`.
- There is **no separate matching thread** in this path. `StartIOKitMatching` ->
  `IOPlatformExpertDevice::startIOServiceMatching` arms an `IOWorkLoop`; matching
  (`matchPassive`) runs on that work-loop context, interleaved with
  `kernel_bootstrap_thread` (`bsd_init`).
- `IOServiceMatchingNotificationHandler` and `IOCatalogue::startMatching` were never
  executed before the launchd panic, so no notification/registerNotification
  reference can be produced from this payload. The launchd-side matching/notification
  sequence is unreachable because `/sbin/launchd` never executes (errno 8).
- This reference is consistent with t225's call-hook conclusion and adds nothing
  that would change it: xlt's 30 s wait is a real wall-clock wait, dominated by the
  engine being ~2 orders of magnitude slower per unit of guest work.

## Limits

- Return values were not captured: the observed methods tail-dispatch through
  `blr`/`br` or block while waiting, so LR breakpoints never fired.
- Only one run's host timestamps are shown; TCG 7G boot timing varies with host load
  (the discarded attempts booted the same payload but were used only to fix the
  breakpoint method).
- No xlt 7G run was made for this reference (per captain's no-competing-7G rule).
