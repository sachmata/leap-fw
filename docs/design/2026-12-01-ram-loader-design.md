# RAM-Only Test Loader for Custom LMC1 Firmware — Design

Date: 2026-12-01 · Status: approved

## Intent

Every custom-firmware iteration currently costs a ~4 min Slot 0 flash (stock's update protocol
sends one control transfer per 16-bit word), and each flash places a brand-new build in the
only window that can brick the unit: code that runs before the boot guard clears Slot 0's 'C'
mark. The user has no SPI clip and does not want to depend on opening the case. Goal: run test
builds from RAM in seconds, with **no new code ever reaching that pre-guard window again**.

## Goals / non-goals / anti-goals

- Goal: iterate firmware via RAM upload; replug always returns to stock.
- Goal: exactly one more flash (the launcher app), gated on verification.
- Non-goal: a permanent production boot path; SuperSpeed; changing stage-1 or Slot 1.
- Anti-goal: anything that writes sector 0 (stage-1, serial) or sector 15 (calibration), or
  any flow that leaves Slot 0 bootable ('C') while untested code runs.

## Verified facts this rests on

- Stage-1 (`CyUVCBootstrap`, runs at `0x40078000–0x4007c658`, data `0x4007e000–0x4007e7e0`,
  slot byte `0x4007F000`) validates the chosen slot image (`'Y'` signature byte, per-section
  bounds: rejects sections overlapping `0x40078000–0x4007ffff`, word-sum checksum) and falls
  back to the other slot on failure, up to 5 attempts (`0x400781bc–0x40078288`,
  `0x400784b8–0x4007867c`). Uncovered case: a checksum-valid image that hangs before its guard.
- App load ranges (stock and custom): ITCM `0x100–0x2460`, `0x40003000–0x40020298`,
  `0x40030000–0x40031e9c`. SDK 512 KB runtime: heap/stacks `0x40038000–0x40040000`, DMA buffer
  heap `0x40040000–0x40078000` (our app uses roughly the bottom 100 KB).
- SDK `boot_fw` + `cyfx3_boot.a`: bare-metal USB loader, vendor `0xA0` RAM write / zero-length
  jump, stacks in DTCM (`0x10000000`), vectors copied to ITCM `0x0–0x48`, SPI + watchdog APIs.
- SDK app → booter handover: `CyU3PUsbSetBooterSwitch()` + `CyU3PUsbJumpBackToBooter(addr)`.

## Approaches considered

1. **Loader flashed to Slot 0** — rejected after review: its pre-guard path would be new,
   never-run code in the brick window.
2. **Teach the app to load test builds directly** — rejected: the app occupies the addresses a
   test build loads into.
3. **Leap's ROM-boot route (`0x778af2fd`)** — rejected: erases stage-1.
4. **Chosen: RAM-only loader launched by the existing app.** The flashed app's pre-guard code
   stays byte-identical to the proven build; the loader never touches flash.

## Design

1. **Launcher = current custom app (Slot 0), one final flash.** Adds two vendor commands,
   reachable only after USB enumeration (i.e. after the guard):
   - RAM write: accepted only for `0x40068000–0x40070000` (+ the loader's USB scratch page,
     if needed); anything else is stalled.
   - Jump: entry must lie in that range; uses `CyU3PUsbSetBooterSwitch(CyTrue)` +
     `CyU3PUsbJumpBackToBooter(entry)`.
   Flash gates (both must pass, else no flash):
   - Pre-guard machine code (reset/startup, `main`, `CyFxApplicationDefine`, thread entry up to
     and including the guard) identical to the reference ELF of the build that booted on
     2026-12-01 (`proven_slot0.elf`), modulo relocation of unchanged code.
   - A Python re-implementation of stage-1's validator accepts the image.
2. **Loader** (`firmware/loader/`): SDK boot library, linked code `0x40068000` (28 KB), data
   `0x4006F000` (4 KB), USB scratch at `0x40077000` (sample default, outside app load ranges).
   Enumerates as `f182:0b00` "OpenLMC1 RAM Loader"; `0xA0` RAM write restricted to app load
   ranges (never its own region or `0x40078000+`); zero-length `0xA0` disconnects USB and jumps.
   Never touches flash or `0x4007F000`.
3. **Host** (`tools/fx3flash`): `launch <loader.img>` (upload via app commands, jump, wait for
   `f182:0b00`) and `ram <app.img>` (upload sections via `0xA0`, jump to entry).
4. **Dev cycle:** replug → stock → `uvcflash flip` → launcher app → `fx3flash launch` →
   `fx3flash ram build.img` → test; replug → stock.
   *Correction (2026-12-01, found on hardware):* `flip` cannot re-select Slot 0 after the
   guard has run. Programming `0xFD` turned `'C'` into `'A'`, and NOR flash cannot set the bit
   back without an erase. The cycle is: re-arm once per power-up (reflash the identical
   launcher, about 3.3 min, owner-approved), then iterate RAM-only with `launch` +
   `ram --loader` (about 4 s). RAM builds from this source are launchers, so iterations chain
   without replugging.

## Risk

- Remaining exposure: the single launcher flash; mitigated by the two gates plus stage-1's
  checksum fallback.
- Any loader/test-build failure happens with Slot 0 already 'A' → replug returns to stock.
- Resolved (disassembly): `CyU3PUsbJumpBackToBooter` returns `0xFF` here; it needs a no-renum
  booter that left USB on. The manual handover below is the implemented path.
- Unknown (original note): whether `CyU3PUsbJumpBackToBooter` works for a booter that did not load the app.
  Failure is harmless (replug); fallback is a manual handover (disable interrupts, USB
  disconnect, DMA/GPIF stop, cache flush, jump).

## Left to the builder

Exact vendor request numbers; whether the test app needs any change to run when launched
from the loader (it should read `0x4007F000 == 1` and re-run its harmless guard).
