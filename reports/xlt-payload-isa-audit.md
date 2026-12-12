# Payload ISA audit: LSE, PAC, BTI, SVE

Status: audit complete (2026-11-29). Scope: `prebuilt/hakios-kernel` and the on-disk
System-volume executables the HakiOS boot path reaches; read-only, nothing committed.

This resolves decision (1) of `xlt/qemu/p2/SMP-PLAN.md`: whether a full LSE/CASP lifter is
a hard prerequisite for P2.5. **It is not.** The payload is an ARMv8.0 `arm64` target;
LSE, PAC, BTI and SVE do not occur in any audited code path.

## 1. Verdict

| Feature | Present in payload | Needed by xlt for P2.5 | Action |
|---|---|---|---|
| LSE atomics (LDADD/…/CAS/CASP) | no (0 of 2.58 M instructions) | no | do not build a full lifter; add an illegal-instruction trap → helper fallback, implement in P3 only if a future image needs it |
| CASP (pair CAS) | no | no | same as LSE |
| Exclusives (LDXR/STXR/LDXP/STXP) | yes (2,232) | yes — already scoped as SMP-0/§4 | keep the exclusive-monitor work, it is the real requirement |
| LDAR/STLR acquire/release | yes (438) | yes | already in the P2 lifter; keep per-size forms |
| PAC (PACIA/AUTIA/…) | no | no | decode as NOP if ever seen in arm64e code; no keys needed |
| BTI | no (2 `bti c` hints, dyld only) | no | treat `bti` as NOP |
| CRC32 / dot-product | no | no | out of scope |
| SVE | no | no | out of scope |

So SMP-PLAN decision (1) becomes: **no LSE lifter before P2.5; the exclusives +
acquire/release set SMP-0 already plans is sufficient.** LSE stays a trap-to-helper
safety net, not a milestone.

## 2. Method

Disassembly used LLVM 18.1.3. Note the tool quirk found on this host:
`llvm-objdump-18 --macho -d <macho>` prints only the section header, and
`--macho -D` disassembles data as well; the reliable invocation is

```sh
llvm-objdump-18 --triple=aarch64-apple-ios -d <binary>
```

which disassembles `__TEXT_EXEC,__text` (kernel) or `__TEXT,__text` (userland). Each
objdump line is split on the tab before the mnemonic and classified with family regexes;
data-in-text false positives were reviewed by hand (§4). Sample: the kernel and the
boot-relevant on-disk executables. System dylibs
(`libsystem_kernel`, `libdispatch`, `libobjc`, UIKit) are not files on the APFS volume —
their code lives in the split dyld shared cache, which is out of scope here (§6).

## 3. Results

| Binary | Bytes | Instructions | LSE | Excl. | PAC | BTI | CRC/dot | LDAR/STLR | Boot role |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| `prebuilt/hakios-kernel` | 15,771,648 | 2,214,548 | 0 | 2,142 | 0 | 0 | 0 | 415 | kernel |
| `/sbin/launchd` | 52,088 | 1,134 | 0 | 0 | 0 | 0 | 0 | 0 | PID 1 |
| `/usr/lib/dyld` | 922,912 | 111,443 | 0 | 58 | 0 | 2 | 0 | 17 | loader |
| `/System/Library/CoreServices/SpringBoard.app/SpringBoard` | 112,048 | 4 | 0 | 0 | 0 | 0 | 0 | 0 | UI (stub) |
| `/usr/libexec/UserEventAgent` | 84,016 | 2,331 | 0 | 0 | 0 | 0 | 0 | 0 | early daemon |
| `/usr/sbin/distnoted` | 94,688 | 4,180 | 0 | 2 | 0 | 0 | 0 | 0 | early daemon |
| `/usr/sbin/cfprefsd` | 53,232 | 4 | 0 | 0 | 0 | 0 | 0 | 0 | daemon (stub) |
| `/usr/sbin/mDNSResponder` | 1,456,704 | 233,111 | 0 | 30 | 0 | 0 | 0 | 6 | networking |
| `/usr/sbin/ioreg` | 75,008 | 3,989 | 0 | 0 | 0 | 0 | 0 | 0 | tool |
| `/bin/ps` | 88,752 | 4,387 | 0 | 0 | 0 | 0 | 0 | 0 | tool |
| **total** | | **2,575,131** | **0** | **2,232** | **0** | **2** | **0** | **438** | |

Kernel exclusives by mnemonic: `ldxr` 800, `stxr` 768, `stlxr` 144, `ldaxr` 128,
`stlxrh` 52, `ldaxrh` 50, `ldxrh` 37, `stxrh` 35, `stxrb` 26, `stxp` 25, `ldxp` 24,
`ldxrb` 24, `ldaxrb` 15, `stlxrb` 14. Kernel acquire/release: `ldar` 275, `stlr` 79,
`stlrb` 31, `ldarh` 19, `ldarb` 9, `stlrh` 2. Kernel top mnemonics look like ordinary
code (mov 380,785; ldr 252,619; add 223,699; bl 172,065; adrp 148,214), so the section
really was code, not padding.

`SpringBoard` (112 KB) and `cfprefsd` (53 KB) are thin stubs: their `__text` is 4 bytes
(a branch into a shared library); the real UI/daemon code lives in the shared cache.
That is expected on iOS and is called out in §6.

## 4. False positives reviewed

- Kernel: 19 lines contain `z` register operands, all from data embedded in
  `__TEXT_EXEC` (e.g. bytes `04 03 02 01` at `0xfffffff00744e230` decode as
  `subr z1.b, p0/m, z1.b, z16.b`; nearby ASCII decodes as `fnmls z5.h`). No `ptrue`,
  `whilelo` or `ld1w` exists in the kernel.
- dyld: 5 SVE-looking instructions at `0x661b8`–`0x66284` are the SHA-256 round
  constants (`0x428a2f98`, `0x71374491`, …) stored after `_ccdigest_update` in the code
  section, not SVE code.
- dyld's two `bti c` (`0xd503245f` at `0x283c` and `0x67510`) are genuine hints at
  function entry; two hints in 111 K instructions are a curiosity, not an ABI
  requirement. No other binary contains `bti`.

## 5. Why: the payload is an ARMv8.0 `arm64` build

All audited Mach-O headers say `cputype arm64` (0x0100000c) with
`cpusubtype ALL` (0), not `arm64e` (subtype 2), built for iOS 16.5
(`LC_BUILD_VERSION platform ios minos 16.5 sdk 16.5`; mDNSResponder minos 15.2). The
main dyld shared cache header and a subcache both begin `dyld_v1   arm64` — not
`arm64e`. Apple's `arm64` slice must run on A7–A10, i.e. ARMv8.0, so it cannot legally
emit LSE (ARMv8.1), CRC/dot-product (v8.1/8.2), or SVE; PAC and BTI belong to the
`arm64e` ABI. The counts above match that constraint exactly.

The project's jailbreak notes agree: `tools/mk-jb.sh:73` records that shipped tweak
libraries are fat `arm64` + `arm64e` and the **arm64 slice runs on this phone's Qualcomm
chip**, i.e. the running ABI here is `arm64`.

QEMU's `cortex-a76` model does advertise LSE (ID_AA64ISAR0.ATOMIC = 0b0010) even though
the guest never uses it, so an unexpected image could still reach it — hence the trap
fallback rather than an assumption.

## 6. What we could not audit

The dyld shared cache: `userland/system.apfs` has 45,052 files and 2.48 GB, but the
boot-critical libraries are not among them. `/System/Library/Caches/com.apple.dyld` is a
symlink to `/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld`, and the cache is
split: a 393,216-byte main `dyld_shared_cache_arm64` (header only: 1 mapping at
`0x180000000`, `imagesCount = 0`) plus ~30 subcaches of ~114 MB (`.01` … ≈3.4 GB total).
Auditing it means extracting ~3.4 GB and parsing the image/text table; that is a
separate job and was deliberately not attempted. The cache architecture is already
`arm64`, which bounds the LSE/PAC expectation but does not prove the library bodies.

## 7. Top unknowns and the commands that close them

1. **LSE inside the cache images** (`libsystem_kernel`, `libdispatch`, `libobjc`, UIKit).
   Extract one subcache and disassemble a bounded window, then repeat:

   ```sh
   python3 tools/apfs/apfs.py cat userland/system.apfs \
     /System/Cryptexes/OS/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64.01 \
     > /tmp/isa/dsc.01
   llvm-objdump-18 --triple=aarch64-apple-ios -h /tmp/isa/dsc.01
   llvm-objdump-18 --triple=aarch64-apple-ios -d \
     --start-address=<text-start> --stop-address=<text-start+0x800000> /tmp/isa/dsc.01 |
     grep -cE '\b(ldadd|ldclr|ldset|ldeor|cas|swp|ldxr|stxr|ldar|stlr)'
   ```

2. **Could an arm64e image ever run?** Confirm no arm64e cache exists by scanning the
   extracted subcaches for the other magic, and check the booted process ABI:

   ```sh
   grep -l 'dyld_v1   arm64e' /tmp/isa/dsc.* ; llvm-objdump-18 --macho -p \
     <any arm64e candidate> | grep -i subtype
   ```

3. **Kernel/userland build flags.** The ARMv8.0 claim rests on the `arm64` ABI, not on a
   build log that was found in the trees. Locate the exact compile line:

   ```sh
   grep -rn -- '-march\|-mcpu\|ARCHS\|arm64e' \
     xnu-src/xnu-8796.121.2/makefiles xnu-src/xnu-8796.121.2/makedefs 2>/dev/null | head
   ```

## 8. References

- [SMP-PLAN.md](../xlt/qemu/p2/SMP-PLAN.md) §2–§4 — state split, scheduling, exclusive
  monitor and the LSE list this audit feeds.
- [ARM-DETAILS.md](../xlt/qemu/p2/ARM-DETAILS.md) — trap/ESR path used by the fallback.
- [BOOT-BASELINE.md](../xlt/qemu/p2/BOOT-BASELINE.md) — the audited TCG boot baseline.
- [MACHINE-SPEC.md](../xlt/qemu/p2/MACHINE-SPEC.md) — `-cpu cortex-a76` / `-smp` contract.
