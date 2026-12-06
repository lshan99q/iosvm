# t176 — Exclusive-access alignment verification (independent)

**Task:** t176, attempt `9f83cb13-976a-46e8-97d4-37c829e950d8`.
**Verdict: PASS** (alignment semantics and regressions); 7G ladder below.

## 1. Frozen input and identity

| item | value |
|---|---|
| snapshot | `/data2/xlt-work/t176/verify`, 764 files, 2026-12-06T19:41:26+08:00 |
| HEAD | `82dd9fbacdd87756aa7e8d3abf69326d180d4626` (`docs(xlt): record AT/PAR, alias fixes and the Darwin ladder milestone`) |
| worktree | 71 dirty entries; `git diff` sha256 `0d0fe54b10c03ead3c0adeb6d66f03f89261152a89d1a737bba5f9f9dfd0ae79`; diffstat 12 files +1,837/−65 (incl. new `vecimm` batch WIP: vec.cpp +222, vec.h +40, xlt_insn.h +26, decode_test +347; `xlt/tests/fixtures/p2/vecimm/` + `vecimm_engine_test`) |
| engine files | decode.cpp `07ea1d78…`, lift.cpp `0eab8fc3…`, p2.cpp `1a2dfc36…`, jit.cpp `21e08a86…`, vec.cpp `42940521…`, vec.h `aeaf073c…`, fp.cpp `ba3e66e7…`, xlt_insn.h `d375d276…` |
| code2 t175 xlt | 11,608,136 B sha256 `c4245dcc…` |
| my xlt | 11,638,624 B sha256 `d7ae359f5a5ae6b17f9fd9946fa3e682bf1c40f066447d503989fb61f2a26747` |
| code2 t175 QEMU | sha256 `9082eff4…` (113,229,936 B) |
| my libxlt | `794a2f78bf01c3e55ca07222475835e477779b2e718b78474230069c0f4d49f4` |
| my QEMU | 113,312,632 B sha256 `200fc4487edec63d1f3fc577d5cc6bd67ad3ae28e6327bd4b65d39786634ce86` (relinked from the t174 patched build tree, `libxlt` rebuilt from this snapshot) |

⚠️ **Tree drift note:** t175 had no commit; by the time this snapshot was taken the worktree had advanced with code2's next batch (`vecimm`, 12 files +1,837/−65), and HEAD moved to the docs commit `82dd9fb`. Binary sizes/shas therefore do not equal code2's t175 pair (`c4245dcc…`/`9082eff4…`). The t175 fix files (lift.cpp/p2.cpp/jit.cpp exclusive paths, align2 fixture/test) are present and are what this verification exercises; the extra `vecimm` WIP is outside t175 and is called out as such.

Build: `make -C xlt clean && make -C xlt -j16` in 15.57 s, rc 0; 159 warnings, all `/usr/lib/llvm-18` headers, 0 from xlt sources.

## 2. align2 — P2 architectural parity and JIT conventions

Fixture `xlt/tests/fixtures/p2/align2/`, ELF 79,544 B sha256 `f2b77ec66d47670613f9f1724e218c30d9239558abdef4ae2587a07e42b6153f`.

| engine | result |
|---|---|
| TCG (`-M virt,gic-version=3 -cpu cortex-a76 -accel tcg`) | 58 lines / 710 B sha256 `c297701bba480bd51592d2858ced6741d79d955927945b5bc23ccae63de41d40` |
| `XLT_P2_AFTER_PC=0x40080000 xlt run` | byte-identical (`cmp`), same hash |
| flat JIT (`xlt run`) | rc 70, first unaligned LDXR host trap: `xlt: alignment fault (exclusive or atomic access, ESR 0x96000021) at 0x0000000040080030 addr=0x0000000040081001 size=8` (fixture prints 10 B `c1 ldxr64\n` before the trap) |
| `-M xlt -accel xlt` | same host trap (stderr `xlt: xlt: alignment fault …`, cosmetic double prefix from the QEMU wrapper), rc 70 |

`diff expected.txt <P2 output>` is empty. The 17 cases cover:

- unaligned **loads** always fault with DFSC 0x21 (ESR 0x96000021, FAR page offset +1): c1 ldxr64, c2 ldaxr64, c3 ldxr32, c4 ldxrh, c5 ldxp-w, c6 ldxp-x, c13 page-tail ldxr, c16 ldaxp-w;
- unaligned **stores with the monitor not held** return status 1 and do **not** fault: c8 stxr32, c9 stlxr, c10 stxrh, c11 stxp-w, c12 stxrb, c17 stlxp-w;
- aligned controls commit and return status 0: c14 aligned ldxr/stxr, c15 aligned ldxp/stxp.

## 3. Arm ARM ordering (F3) cross-check

The F3 question is whether a store-exclusive must report the alignment fault even when the exclusive monitor fails. The Arm ARM STXR pseudocode performs `ExclusiveMonitorsPass(address,size)` first and only executes the memory write (and its alignment fault) in the passing branch. QEMU's implementation documents exactly this ordering (`target/arm/tcg/translate-a64.c`, `gen_store_exclusive`, QEMU 8.2.2):

> The write, and any associated faults, only happen if the virtual and physical addresses pass the exclusive monitor check. These faults are exceedingly unlikely, because normally the guest uses the exact same address register for the load_exclusive…

So monitor-miss → `status=1`, no fault; monitor-pass → unaligned store faults. t175's F2/F3 conclusions match this and the three engines agree:

- P2: unaligned load → architectural abort (DFSC 0x21, EC 0x25); unaligned store with monitor clear → status 1, no fault (c8–c12/c17); with a monitor reservation the P2 range monitor can additionally fault for a smaller unaligned store inside the reservation — the known QEMU FIXME note, not fixtured.
- JIT: alignment check after the claim for STXR/STXP, unconditional for LDXR/LDXP → the store-only probe below returns status 1 on JIT too.

Independent **store-only probe** (`/data2/xlt-work/t176/sem/store_only.S`, ELF 66,312 B sha256 `8e7a148d196e33a25d1f77e2f7e0a8ab74b08d8568b12f3c21074dc2a7aaeadf`): `clrex; stxr w3,w2,[buf+1]` with no reservation. All four engines print `S1` (3 B, output sha256 `0dccf1ed…`, status 1, no fault):

| engine | output | rc |
|---|---|---|
| TCG | `S1` (3 B) | 1 (semihosting SYS_EXIT) |
| JIT | `S1` | 0 |
| P2 | `S1` | 0 |
| `-M xlt` | `S1` | 0 |

## 4. Regressions

| check | result |
|---|---|
| `make -C xlt test` | **16/16** binaries PASS — decode_test 980 checks, exclusive 36, p2_idregs 66, p2_irq 79, + aliases/align2/atpar/fpmin/lsealign/lse/twomisc/vec3/4/5/vecimm/vector |
| P1 | PASS (7 `ok` lines: 3 images twice + 4 failure paths) |
| P2 | PASS 259/19/419/316/26 B |
| mmu16k | 470 B `3e5b9b54…`, four engines `cmp` identical |
| FP oracle | 5,387 B `3cac1e86…`, four engines identical |
| vec2/vec3/vec4/vec5 | 264 B `b14835f3` / 891 B `a35465be` / 3,663 B `af9a3cd7` / 363 B `286f409a`, all four engines |
| LSE | 792 B `64dae1a8…`, four engines |
| AT/PAR | 832 B `5fe2f402…`, four engines |
| distro AAVMF 60 s | 78 B `b143e9d5…`, rc 124 |

## 5. 7G long run

Command: `/data2/xlt-work/t176/run_7g_t176c.py --smp 1 --tag t176-7g-rN --mem 7G --timeout 1500 --logdir /data3/xlt-logs/t176`
(`-M xlt -accel xlt -cpu cortex-a76`, DEBUG pflash pair `QEMU_EFI_64M.fd` sha256 `2b7fa1f7…`, vvfat ESP `/data2/xlt-work/t133/esp` (`BOOTAA64.EFI` `90635665…`, payload.bin `8e918e04…`), `-device loader,file=…/payload.bin,addr=0xF0000000,force-raw=on`, `-net none`). Varstore: fresh per-run copy — r1/r2 of `t145/vars-t145-7g.fd` sha256 `b5d61568…`, r3/r4 of `t169/vars-7g.fd` sha256 `c9d410dd…` (see deviation note).

| attempt | varstore | result |
|---|---|---|
| r1 | t145 `b5d61568` | 1500 s timeout, 22,400 B, BDS `ASSERT [DxeCore] .../Mem/Pool.c(484): Offset == MaxOffset` after BootGraphicsResourceTableDxe — known flake, invalid |
| r2 | t145 `b5d61568` | 1500 s timeout, 13,593 B, same `Pool.c(484)` assert after CapsuleRuntimeDxe — known flake, invalid |
| r3 | t169 `c9d410dd` | 24,834 B, `ASSERT [BdsDxe] .../BdsEntry.c(743): !(((INTN)(RETURN_STATUS)(Status)) < 0)` — BDS flake, invalid |
| **r4** | t169 `c9d410dd` | rc 124 (timeout) at **1500.027 s**, serial **27,061 B** sha256 `d0120661fd99a2a6e42abf7313237828f9fb98f85e170e06f06d435f7287e80f` — valid ladder run (see below) |

r4 ladder: first 26,628 B byte-identical to the TCG baseline **sha256 `cf8a777bb8cf7f5d3f46152a6fb932f8be5734f0b2689684aaed1084de5383b8`** (XNULOADER at byte 25,321, `jumping to f745d4a8` at 26,607, kernel begins at 26,628). It passed every previously reported stop (+0x2DFE34 LSE `ldadd`, +0x302384 `cnt`, +0x460CB8 `at s1e1r`, +0x39B328 `mneg`) and ran further than any prior xlt boot: `Darwin Kernel Version 22.5.0: Fri Nov 20 12:35:43 CST 2026; lshan:xnu-8796.121.2[xnu-8796.121.2-dirty]/BUILD/obj/DEVELOPMENT_ARM64_BCM2837` at byte 26,628, `pmap_startup() init/release time: 264182519 microsec` at 26,768, `pmap_startup() delayed init/release of 0 pages`, `vm_page_bootstrap: 110393 free pages, 159943 wired pages`, `VM boostrap: 102 maps, 204 entries and 512 holes available`, `Maximum number of VM swap files: 5` at the 1500 s cap. No unsupported-instruction stop, no panic, stderr empty; the only termination is the task's 1500 s timeout (rc 124), so there is no new stop address to report. The 7G criterion (26,628 B prefix + past kernel +0x302384/+0x460CB8) is met, with the timeout documented as the run's limitation.

Deviation/notes: the documented `t145/vars-t145-7g.fd` (`b5d61568…`) produced the known BDS `Pool.c(484)` flake twice this window (r1/r2); r3/r4 used `t169/vars-7g.fd` (`c9d410dd…`, also used successfully by t174 r3/t178), and r3 flaked at `BdsEntry.c(743)` while r4 succeeded. The BDS flake is independent of the exclusive-alignment change (it occurs before any kernel code) and is the documented boot variance (t169/t174). Raw logs: `/data3/xlt-logs/t176/serial-t176-7g-r4.log` (27,061 B, sha `d0120661…`), `/data3/xlt-logs/t176/timeline-t176-7g-r4.tsv`, `/data3/xlt-logs/t176/rc-t176-7g-r4.txt`; r1–r3 serials in the same directory (`r3` from `--logdir /data3/xlt-logs/t176`, r4 copied from the runner's default `t172` dir).

## 6. Artifacts and gates

`/data2/xlt-work/t176/{verify,libxlt,qemu,fixtures,sem,run_7g_t176.py}`; logs `/data3/xlt-logs/t176/`.
Gates: `tools/provenance-check.py` → clean (674 tracked files); `tools/check-links.py` → 57 pre-existing problems over 418 references (main baseline).

## 7. Limitations

- t175 is uncommitted; this snapshot is post-t175 (HEAD `82dd9fb` docs commit) and includes later `vecimm` WIP, so binary identity with code2's t175 pair is not expected. The t175-exclusive paths themselves are unchanged (verified by source hashes/behavior).
- Arm ARM pseudocode was cross-checked via QEMU's quoted implementation notes rather than an offline DDI 0487 copy.
- F3's range-monitor corner (smaller unaligned store inside an existing reservation) remains as documented by t175 and is not fixtured here.
