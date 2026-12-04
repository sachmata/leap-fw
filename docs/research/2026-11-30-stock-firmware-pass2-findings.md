# Stock LMC1 Firmware (`CyPeripheral` v1.7.0 / v1.7.1) — Pass 2 RE Findings

Date: 2026-11-30  
Targets:
- `firmware/stock/CyPeripheral_1.7.0_stock.img` (131,072 B, entry `0x4001fee4`)
- `firmware/stock/CyPeripheral_1.7.1_unlock.img` (131,072 B, entry `0x4001feb8`)

Companion to [2026-11-30-stock-firmware-pass1-findings.md](2026-11-30-stock-firmware-pass1-findings.md). **No hardware was touched or flashed in Pass 2.**

---

## 1. SPI Flash Layout, Serial Number & Calibration Offsets

### 1.1 SPI Controller & Low-Level Helpers (`0x40006630–0x40007138`)

- **SPI Bus Config (`0x40007000`):** `25 MHz` (`0x017d7840`), 8-bit words, DMA mode (`0x40031fac` TX / `0x40031f0c` RX, 256-byte pages). Torn down via `0x4000710c` (`CyU3PDmaChannelDestroy` × 2 + `CyU3PSpiDeInit`) immediately after boot-time reads.
- **Verified SPI Flash Primitives:**
  - `0x40006630`: `SpiReadStatus(out)` — `0x05` (`RDSR`)
  - `0x40006680(sector64k)`: `SpiEraseBlock64K` — `0x06` (`WREN`) + `0xD8` (`BE64K`) at `sector64k << 16`, polls `RDSR & 1` every 5 ms
  - `0x40006824(addr, buf)`: `SpiReadPage256` — `0x0B` (`FAST_READ`) + 24-bit addr + 1 dummy byte, 256 B DMA read
  - `0x400068c8(addr, buf)`: `SpiWritePage256` — `0x02` (`PP`) + 24-bit addr, 256 B DMA write
  - `0x40006b98(slot, active)`: `SpiSetSlotFlag` — programs byte 0 at `slot << 16` to `'C'` (`0x43`) if `active != 0`, or `0xFD` if `active == 0` (NOR-flash bit-clear trick: `0x43 & 0xFD = 0x41` = `'A'` without erasing the sector!)
  - `0x40006f50(slot)`: `SpiEraseSlot` — calls `0x40006680` on **7 consecutive 64 KB blocks** (`slot + 0` through `slot + 6` = 448 KB) and resets the page stream pointer `[0x400306c4] = slot << 16`

### 1.2 Complete 1 MB Mapped SPI Flash Layout (`MX25L3206E`)

| SPI Offset | Size | Sector(s) | Contents | Verified Functions |
|---|---:|---|---|---|
| `0x000000–0x004E57` | ~20 KB | Sector 0 | Stage-1 `CyUVCBootstrap` A/B bootloader | `CyUVCBootstrap.img` |
| **`0x00FF00–0x00FF61`** | **98 B** | **Sector 0 (last page)** | **Serial number (`reg[0x00..0x0D]`), board info, HW flags (`reg[0x61]`)** | `0x40006d60` (`mov r0, #65280` → `reg[0x00..0x61]`) |
| `0x010000–0x07FFFF` | 448 KB | Sectors 1–7 | **Firmware Slot 0 (`slot = 1`)** — header byte `'C'` (active) / `'A'` (inactive) | `0x40006f50(1)`, `0x40006b98(1, ...)` |
| *(legacy `0x040000`)* | *(256 B)* | *(Sector 4)* | *Legacy calibration location (auto-migrated to `0x0F0000` on boot if `'CA'` found)* | `0x40006dd4–0x40006e68` |
| `0x080000–0x0EFFFF` | 448 KB | Sectors 8–14 | **Firmware Slot 1 (`slot = 8`)** — header byte `'C'` (active) / `'A'` (inactive) | `0x40006f50(8)`, `0x40006b98(8, ...)` |
| **`0x0F0000–0x0F00FF`** | **256 B (156 B used)** | **Sector 15** | **Factory Calibration (`0x0F0064–0x0F00FF`, 156 B, magic `'CA'` at `0x0F0064..0x0F0065`)** | `0x40006db0` (read → `reg[0x64..0xFF]`), `0x40006d90` (write on `reg[0x30]=1`) |

#### Important Safety Notes for Custom Firmware & Backup
- **Two distinct per-unit regions must be preserved:**
  1. **`0x00FF00–0x00FF61`** (98 B): Serial number (`LPxxxxxxxxxxx`) and hardware flags (`reg[0x61]`: bit 2 = default 180° flip, bit 3 = dark-level 15 vs 32, bits 1/3 = status LED override). Note this sits inside **Sector 0**, right behind the stage-1 bootloader — never erase Sector 0 without preserving `0x00FF00`!
  2. **`0x0F0064–0x0F00FF`** (156 B): Factory stereo calibration (`'CA'`), loaded into `reg[0x64..0xFF]`.
- **Legacy auto-migration (`0x40006db0`):** Because Slot 0 (`0x010000–0x07FFFF`) spans Sector 4 (`0x040000`), `0x40006db0` checks `0x0F0064` for `'CA'` first; if absent, it reads `0x040000`, copies it to `0x0F0000`, and overwrites `0x040064` (`'C'` → `'A'`) so future Slot 0 erases never destroy factory calibration.

---

## 2. Stock v1.7.0 vs. Unlocked v1.7.1 Exact Diff

Comparing `CyPeripheral_1.7.0_stock.img` (`.text` 119,448 B, `.data` 4,880 B) against `CyPeripheral_1.7.1_unlock.img` (`.text` 119,408 B [−40 B], `.data` 4,920 B [+40 B zero padding]) reveals **only two functional changes** in the entire firmware:

### 2.1 Auth Gate Removed on `VS_COMMIT_CONTROL` (`UsbSetupCallback`)

- **Stock v1.7.0 (`0x400098d0–0x400098f8`, `0x40009938–0x40009944`):**
  ```asm
  400098d0: cmp  r12, #26               ; wLength == 26 (UVC VS_COMMIT)
  400098d4: bne  0x4000980c
  400098d8: ldr  r2, [r4, #0x1b4]       ; g_authenticated
  400098e0: cmp  r2, #0
  400098e4: beq  0x40009938             ; if (!g_authenticated) StopStreaming() (0x400085cc)
  400098e8: mov  r12, #0
  400098ec: mov  r0, #1
  400098f0: str  r12, [r3, #0x1b4]      ; g_authenticated = 0
  400098f4: str  r0, [r3, #0x1e0]       ; g_start_pending = 1
  ```
- **Unlocked v1.7.1 (`0x4000980c–0x4000981c`):**
  ```asm
  4000980c: bne  0x400097f0
  40009810: cmp  r12, #26               ; wLength == 26 (UVC VS_COMMIT)
  40009814: moveq r3, #1
  40009818: streq r3, [r4, #0x1e0]      ; g_start_pending = 1 (unconditional!)
  4000981c: b    0x400097f0
  ```

### 2.2 Firmware Version Register (`.data` `0x400302f6–0x400302f7` = `reg[0x62..0x63]`)

- **Stock v1.7.0:** `11 00`
- **Unlocked v1.7.1:** `71 01`

### 2.3 Everything Else Is Identical

- **No extra controls unlocked:** All UVC CT/PU/VS handlers, USB descriptors, sensor I²C code, GPIF II tables, and LED logic are identical (the only other instruction diffs in `.text` are shifted PC-relative literal pointers and two `__LINE__` constants in `StopStreaming()` shifted by `−5` lines: `1893→1888`, `1901→1896`).
- **SHA-1 auth handler (`0x400086d4`)** is still compiled into v1.7.1, just ignored on `VS_COMMIT`.
- **Stream-start FPS slowdown bug is still present in v1.7.1:** `VA 0x40008254` contains the exact same `0x82433002` (`subhi r3, r3, #2`), so `tools/patch_stock_fw.py` works identically on `CyPeripheral_1.7.1_unlock.img` if unlocked standard-UVC streaming without auth is desired alongside the no-throttle fix.
