# Stock LMC1 Firmware Reverse Engineering Plan

Status: Pass 1 & Pass 2 complete (2026-11-30). Companion to [2026-11-30-custom-firmware.md](2026-11-30-custom-firmware.md).

- **Pass 1 findings:** [2026-11-30-stock-firmware-pass1-findings.md](2026-11-30-stock-firmware-pass1-findings.md) (MT9V024 sensor I²C map, GPIF II/DMA tables, IR LED GPIOs 20/21/25, root cause & 1-insn `NOP` fix for stream-start FPS slowdown — patched via `tools/patch_stock_fw.py`, flashed to Slot 0, verified at 114–115 fps across 8 restarts).
- **Pass 2 findings:** [2026-11-30-stock-firmware-pass2-findings.md](2026-11-30-stock-firmware-pass2-findings.md) (SPI flash serial `0x00FF00` & calibration `0x0F0064` offsets, exact v1.7.0 vs v1.7.1 auth-gate diff).

## Available binaries (`firmware/stock/`)

Decrypted plaintext Cypress EZ-USB FX3 ARM9 `.img` files (see `firmware/stock/SHA256SUMS`):

- `firmware/stock/CyPeripheral_1.7.0_stock.img` (131,072 B, entry `0x4001fee4`) — stock v1.7.0
- `firmware/stock/CyPeripheral_1.7.1_unlock.img` (131,072 B, entry `0x4001feb8`) — LeapUVC unlocked v1.7.1 (~40 B code delta from v1.7.0; USB descriptors identical)
- `firmware/stock/CyUVCBootstrap.img` (196,608 B, entry `0x40078000`) — stage-1 A/B bootloader (`0x00000–0x04e58`) + stock v1.7.0 (`0x10000–0x2ffff`)
- `firmware/stock/CyBootProgrammer.img` (123,812 B, entry `0x40010604`) — stock Cypress `cyfxflashprog` (`04b4:4720`)

## Known memory map (`CyPeripheral_1.7.0_stock.img`)

Out of 128 KB, **Leap's entire application is only ~27 KB**:

| Region | Address | Size | Contents |
|---|---|---:|---|
| ITCM | `0x00000100` | 6,696 B | FX3 SDK / ThreadX hot routines |
| **Leap app** | `0x40003000–0x40009954` | ~27 KB | Sensor I²C, GPIF II, LEDs, UVC controls, auth, flash A/B updater |
| FX3 SDK + ThreadX | `0x40009954–0x40020298` | ~92 KB | Cypress FX3 SDK (`01_DMA_THREAD`..`05_LPP_THREAD`) + ThreadX ARM9/RVDS |
| Data / globals | `0x40030000–0x40031310` | 4,880 B | Globals, UVC register array (`0x40030294`), state structs |

### Already-identified entry points in `CyPeripheral_1.7.0_stock.img`

- `0x400068c8` / `0x40006ce0`: SPI flash page writer (256 B buffer, 16-bit word intake)
- `0x40006b98`: SPI slot header flag updater (`'C'`/`'A'`)
- `0x40007a2c–0x40008544`: main device/USB/UVC initialization (`0x40007c88` copies boot slot from `0x4007f000` → `reg[0x60]`; `0x40007ca4` toggles GPIO 17)
- `0x40008634`: UVC register write handler (`reg[0x00..0xff]` at `0x40030294`)
- `0x40008714–0x400087dc`: `reg[0x28..0x2b]` magic commands:
  - `0xe2817da6` — erase inactive A/B slot (`9 - reg[0x60]`), set `reg[0x28]=0xff`, arm `flash_mode`
  - `0x91f15151` (or `reg[0x30]=3`) — flip active A/B slot (`'C'`↔`'A'`) and reboot (`0x40009d54`)
  - `0x778af2fd` — erase stage-1 `0x00000` and reboot to ROM bootloader (destructive)
- `0x40008820–0x400096bc`: UVC control event dispatch loop (`CT` sel `0x06` → flash word writer `0x40006ce0`)
- `0x400096e0–0x40009948`: USB setup callback (handles UVC class requests + hidden vendor requests `0xC2`/`0xC3`/`0xC4` on inactive slot)
- `0x40009d54`: `CyU3PDeviceReset`

## Disassembly goals

### Pass 1 (highest value for custom firmware)
1. **Image sensor model & full I²C register map:**
   - Identify I²C slave address(es), init table, resolution/binning/ROI modes (`640×480`, `640×240`, `640×120`, `752×480`, `752×240`, `752×120` — `752×480` suggests Aptina/OnSemi `MT9V024`/`MT9V034`), exposure, analog gain (`16–63`), HDR, and 180° flip registers.
2. **GPIF II state machine & DMA configuration:**
   - Extract the `CyU3PGpifConfig_t` / waveform descriptors, bus width (16-bit interleaved left/right), pixel clock polarity, FV/LV sync signals, and DMA buffer sizes/counts.
3. **LED driver pins & timing:**
   - Identify which FX3 GPIO/PWM pins drive the 3 IR LEDs (left/center/right via PU contrast `0x03`), and whether LEDs are plain GPIO or hardware-strobed to sensor exposure/frame-valid.
4. **Root cause of the stock stream-start FPS slowdown:**
   - Trace `VS_COMMIT` / stream-start / stream-stop paths to find why repeated stream starts decay FPS from 115 → ~80 (e.g., leaked DMA buffer, clock/PLL divider drift, or unreset GPIF/I²C state), and determine whether it can be patched directly or avoided cleanly in custom firmware.

### Pass 2 (follow-up)
5. **SPI flash calibration & serial offset:** trace `0x40006d60` / `0x40006db0` / `0x4000710c` to map the exact SPI flash offsets for calibration (`CA` 156 B) and serial number.
6. **Stock v1.7.0 vs unlocked v1.7.1 diff:** diff the ~40-byte code delta between `CyPeripheral_1.7.0_stock.img` and `CyPeripheral_1.7.1_unlock.img` to document the exact auth gate and any unlocked controls.

## Tooling notes

- `llvm-objdump` is installed and disassembles 32-bit little-endian ARM cleanly when an FX3 section is wrapped in a minimal ELF32 header (machine `EM_ARM = 40`, `vaddr` matching the FX3 section load address).
- Keep all findings documented in `docs/research/` (or a dedicated `docs/research/YYYY-MM-DD-stock-firmware-findings.md`).
