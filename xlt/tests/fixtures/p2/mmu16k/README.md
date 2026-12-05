# mmu16k — TTBR1 high-VA fixture (XNU's actual TTBR1 granule: 4 KiB)

Despite the directory name, this fixture exercises the **TTBR1 4 KiB granule**
configuration that XNU/HakiOS actually programs: TCR_EL1 `0x22A51A251A` has
TG1=0b10, which the Arm ARM defines as 4 KiB (TG1=0b01 would be 16 KiB; note
that TG1 and TG0 use different encodings — TG0=0b10 is 16 KiB). The 16 KiB
zeroing block seen in the XNU trampoline is not a translation granule.

The fixture demonstrates:
- TTBR0 4 KiB identity map (1 GiB blocks for devices and RAM);
- TTBR1 4 KiB L1/L2/L3 tables mapping a high VA window to low RAM;
- a high-VA store/load cross-checked through the low alias;
- a high-VA call/return across two 4 KiB code pages;
- a 32 MiB L2 block mapping (`0xFFFFFFF080000000`);
- an intentionally unmapped high VA producing a level-3 translation fault
  (ESR 0x96000007, FAR 0xFFFFFFF007480000).

Build (from this directory): `./build.sh` -> `xlt/build/fixtures/p2/mmu16k.elf`.

Oracle command:

    qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a76 -smp 1 \
      -accel tcg -m 512M -kernel xlt/build/fixtures/p2/mmu16k.elf \
      -display none -monitor none -no-reboot -serial stdio

The expected stdout is recorded in `reports/xlt-p24-mmu16k-fixture.md`.
