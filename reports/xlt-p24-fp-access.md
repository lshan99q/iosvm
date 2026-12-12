# P2.4 scalar FP/SIMD memory access

## Blocker

DEBUG AAVMF stopped at `stp d8, d9, [x0, #0x68]` (0x6d06a408) at PC
`0x4794cc88` with `xlt: unsupported instruction`. The previous address was
the known DxeCore allocator path; the allocator fix (shifted NEG operand)
reached 3,548 B and `Loading driver ... DevicePathDxe.efi`.

## Change

- `CpuRegs.v[32]` remains the 128-bit vector file. D/S/H/B register aliases
  address its low 8/4/2/1 bytes.
- `decode.cpp` maps B0-B31, D0-D31, H0-H31 and S0-S31 to vector indices,
  carries `Operand::vec_width`, and emits `kVecLd`/`kVecSt` for
  `ldr/str/ldur/stur/ldp/stp` with a q, d, s, h or b vector operand.
  Scalar widths are 16/8/4/2/1 bytes and pair accesses use two elements.
  `vmov` from a scalar lane keeps the destination GPR width semantics.
- `lift.cpp` and `p2.cpp` load/store the low width with zero fill of upper
  bits for scalar loads; q remains the two-i64 16-byte form. Pair accesses
  use `addr + width`. Writeback is unchanged.
- Other FP/SIMD operations still take the explicit unsupported trap; no
  silent NOP was added.
- Extended `xlt/tests/fixtures/vec/simd.S` with d/s/h/b load/store, d pair,
  stur/ldur and byte/half round-trips. Added decode cases for
  0x6d06a408, 0x6d46ac0a, 0xfd000000/0xfd400001, 0xbd000004/0xbd000005,
  0x7d000006/0x7d400007, 0x3d000008/0x3d400009, 0xfc000003/0xfc400002.

## Verification

- `make -C xlt clean && make -C xlt`: PASS.
- `make -C xlt test`: 5/5 PASS (decode 654, exclusive 36, p2_idregs 66,
  p2_irq 35, vector smoke).
- P1 runner: PASS.
- P2 runner: PASS (259/19/419/316/26 B TCG/xlt parity).
- Distro AAVMF, 60 s: 78 B, banner only (unchanged).
- DEBUG AAVMF 2 GiB, 600 s: 24,866 B serial, no exception/fatal.
  Contains `HOBLIST address in DXE = 0xBFA35018`, loads
  `BdsDxe.efi`, and loads the ShellPkg dynamic commands. It ends after
  ANSI screen clears; no textual Shell prompt is emitted on this serial
  path. This is past the 3,713 B acceptance marker and the BdsDxe load.
- Vec smoke: `xlt run xlt/build/fixtures/vec/simd.elf` -> exit 0.

## Next blocker

BdsDxe/Shell handoff: after BdsDxe and the Shell dynamic commands are loaded,
the serial log switches to screen clearing (`ESC[2J`) and emits no Shell
prompt. The next investigation is the console/terminal selection and Shell
startup path, not an unsupported FP instruction.

No commit; t88 owns the focused commit.
