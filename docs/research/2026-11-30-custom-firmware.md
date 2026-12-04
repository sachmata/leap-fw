# Custom LMC1 Firmware: Feasibility & Safe Path

Status: research notes, 2026-11-30, updated with online search and disassembly of `leapmotion/leapuvc` `FirmwareReset.exe`. **No firmware has been read from or written to the device yet.** Revisit here before touching hardware.

## Goal

Run our own open-source firmware on the original Leap Motion Controller (LMC1, USB `f182:0003`, serial `LPxxxxxxxxxxx`, stock fw `1.7.0`), with no risk of bricking it.

What custom firmware could give us:
- Removes the stock firmware's stream-start slowdown (see below).
- Per-frame exposure and LED control.
- Possibly higher frame rates and new sensor modes.
- No dependence on Ultraleap. The company entered administration on 2026-10-19.

## Verified facts

| Fact | Source |
|---|---|
| Enumerates as USB 2.0 high speed (`bcdUSB 2.00`, 480M), "Leap Motion" / "Leap Motion Controller", 500 mA, one config. Two UVC interfaces: control (64-byte EP) and streaming (bulk EP `0x83`, 512 bytes). | `lsusb -v -d f182:0003` |
| The stock firmware name is **`CyPeripheral-1.7.0.dat`**. "Cy" points to a Cypress (now Infineon) EZ-USB controller. | vendor blob header |
| The vendor update blob is `vendor/root/usr/share/ultraleap/firmware/CyPeripheral-1.7.0.ldat`: 65,649 bytes, sha256 `91ca8054…7a2179`. It is an `LMD` container with outer-encryption flag `0x01` (`12 01 01`), so it cannot be unwrapped without the LMD key. However, the `leapuvc` `RestoreDevice.exe` ships the same `CyPeripheral` v1.7.0 with flag `0x00`, which we have now decrypted to plaintext (see below). | `xxd`, `tools/decrypt_fw.py` |
| `leapd` 6.2.0 **auto-flashes** its bundled firmware when it sees the device. `ultraleap-hand-tracking-service` must be stopped and disabled during any firmware work. | earlier session |
| Our open driver (`leapcam/leapcam.c`) already speaks the device protocol. It covers SHA-1 challenge auth via registers `0x10–0x2f`, register R/W through PU selectors `0x08`/`0x07`, the factory calibration dump (`0x64+`), UVC probe/commit, the frame modes, and exposure, gain and LEDs. Frames are YUYV-sized, with byte `2n` from the left camera and `2n+1` from the right. | `leapcam/leapcam.c`, `captures/` |
| **The stock firmware slows down as streams are started:** fps decays from 115 to about 80 (mode 1: 57 to 40). The state is hidden: the registers look identical. It survives a USB reset and clear-halt; only a power cycle clears it. | `leapcam` on stock 1.7.0, 2026-11-30: 115.3 fps steady over a 3-minute stream from power-up; after ~8 clean starts each further start cost ~4 fps (109.7 → 88.1 over sessions 9–15), floor ~80. Survives port reset and `CLEAR_FEATURE(HALT)` on EP 0x83; heat, uptime, cable and session gap ruled out. |
| A `registers.bin` dump and leapd usbmon captures (`replug.jsonl`, `stream-start.jsonl`) exist. **No capture contains a stream stop.** | `captures/` |

## Online search (2026-11-30)

**No public dump of the LMC1 SPI flash exists that we could find.** Nor did we find a published plaintext firmware image or a project that has done custom LMC1 firmware.

### Teardowns
These agree on the main parts:

- **USB controller: Cypress EZ-USB FX3, `CYUSB3014-BZX`.**
  - Sources: [SparkFun teardown](https://learn.sparkfun.com/tutorials/leap-motion-teardown/all), [All About Circuits](https://www.allaboutcircuits.com/news/teardown-tuesday-leap-motion-controller/), and [Cypress/Leap press note](https://www.electronicspecifier.com/design-automation/ez-usb-fx3-cypress-leap-motion-solution-controller-components).
  - SparkFun loosely calls the controller a "PSoC".
- **SPI NOR flash: Macronix 32 Mbit** (`MX25L3206E` / "25L320E").
  - It is described as storing the USB controller's firmware.
  - It is an 8-pin SPI part, so it can be read with a clip.
- **3-pin serial header.** It appears to run at 3.3 V. Its baud rate is unknown, and it printed nothing in the first seconds after power-up ([All About Circuits](https://www.allaboutcircuits.com/news/teardown-tuesday-leap-motion-controller/)). It may be a debug UART worth probing at step 1.
- **Image sensor:** the part number is unknown in every source found.

### Related projects
- [OpenLeap](https://github.com/elinalijouvni/OpenLeap): a replay-based libusb driver. It did no firmware work.
- [ItsFx3Firmware](https://github.com/amungo/ItsFx3Firmware): custom CYUSB3014 firmware for a different board. Useful as a GPIF/SDK reference.

### Official recovery tools (Leap Motion)
[leapmotion/leapuvc](https://github.com/leapmotion/leapuvc) ships three Windows tools under the Leap Motion Developer SDK agreement:

- `LeapUVC Firmware Tools/UnlockDevice.exe`
- `Device Restoration Tools/RestoreDevice.exe`
- `Device Restoration Tools/LM_FirmwareReset_Win.exe`

We downloaded and unpacked them, but did not run them. Local copies are in the scratchpad and not kept in the repo; re-download if needed.

The three tools are **7-Zip SFX archives** that launch `FirmwareReset.exe`.

| Archive | sha256 (prefix) |
|---|---|
| `UnlockDevice.exe` | `8e70ce1f…` |
| `RestoreDevice.exe` | `e2f27439…` |
| `LM_FirmwareReset_Win.exe` | `926e2d8c…` |

Each archive bundles:

- **Cypress `cyusb3.sys`/`.inf`.** This is the FX3 Windows driver, which **confirms FX3** and lists the expected bootloader VID:PIDs: `04b4:00f3` (`Cypress USB BootLoader`, FX3 mask ROM) and `04b4:4720` (`Cypress USB BootProgrammer`, RAM-loaded flasher). It ships with `libusb-1.0.dll` and `dpinst` driver installers.
- **Three firmware images.** In the `leapuvc` tools these are **not AES-encrypted** — the ~7.99 bits/byte entropy comes from **zlib compression + a 128-byte repeating XOR key** (LMD outer-encryption flag `0x00`; by contrast, `leapd` 6.2.0's `CyPeripheral-1.7.0.ldat` sets flag `0x01`).

  | Image | Unlock (2018) | Restore (2018) | Older `LM_FirmwareReset_Win` (2013) | Decrypted FX3 `.img` |
  |---|---|---|---|---|
  | `CyBootProgrammer.ldat` | 50,976 B (`1c3fe40a…`) | same file | `app0.dat` 50,901 B | 123,812 B, `CY\x0e\xb0`, entry `0x40010604` (identical 2013 & 2018) |
  | `CyUVCBootstrap.ldat` | 77,007 B (`7121508c…`) | same file | `app1.dat` 76,931 B | 196,608 B (`0x30000`), `CY\x1e\xb0`, entry `0x40078000` (20 KB bootstrap at `0x00000` + stock `CyPeripheral` v1.7.0 at `0x10000`) |
  | `CyPeripheral.ldat` | 65,608 B (`c4420c06…`), **v1.7.1** ("unlocked") | 65,639 B (`fb3f20df…`), **v1.7.0** (stock) | `app2.dat` 65,565 B | 131,072 B (`0x20000`), `\xffY\x1e\xb0`, entry `0x4001fee4` (v1.7.0) / `0x4001feb8` (v1.7.1) |

### Verified decryption & recovery flow (from `FirmwareReset.exe` disassembly)

Disassembling `FirmwareReset.exe` (2013: keygen `0x4729d0`, XOR `0x472990`, zlib `0x472a20`; 2018: same seed at VA `0x1400c6192`; also present in `vendor/root/usr/bin/leapd`) and decrypting all 7 blobs with `tools/decrypt_fw.py` confirms:

1. **Decryption happens on the host.** The inner `.dat` payload is `<u32 uncomp_len><u32 comp_len><XOR'd zlib stream>`, XOR'd with a 128-byte repeating key generated from seed `0x6291f4b1` (`key[i] = a & 0xff; a >>= 1; if a == 0: a = 0x6291f4b1`).
2. **Recovery over USB exists without opening the case.** `FirmwareReset.exe` decrypts `CyBootProgrammer` into a plaintext FX3 `.img` in memory, downloads it to FX3 RAM via `04b4:00f3` (`CCyFX3Device::DownloadFw`), waits for `BootProgrammer` (`04b4:4720`), then decrypts and writes `CyUVCBootstrap` and `CyPeripheral` to SPI flash. Our own clip backup (step 3) is still the primary insurance (especially for per-unit calibration).
3. **Plaintext ARM9 ThreadX firmware & two-stage flash layout.** All decrypted images are standard Cypress EZ-USB FX3 ARM9 ThreadX binaries (`01_DMA_THREAD`..`05_LPP_THREAD`). `CyUVCBootstrap` (`0x30000` = 192 KB) is a composite SPI flash image: stage-1 bootstrap at `0x00000–0x04e58`, and stock `CyPeripheral` v1.7.0 at `0x10000–0x2ffff`. The standalone `CyPeripheral` update image is byte-for-byte identical to `CyUVCBootstrap[0x10000:]` except byte 0 is `0xff` instead of `'C'` (`0x43`) — standard NOR-flash atomic commit (program `'C'` last after flashing).

## Hypotheses to verify, in order

1. **Controller chip.** **Confirmed FX3 ARM9 (ThreadX)** by the decrypted firmware (`CY` FX3 `.img` headers, `01_DMA_THREAD`..`05_LPP_THREAD`), `cyusb3.inf`, and teardowns. Still **confirm exact package/marking (`CYUSB3014-BZX`)** at step 1.
2. **Boot source.** EZ-USB FX3 boots from a **mask-ROM bootloader** (`04b4:00f3`) that loads from external SPI flash and falls back to USB RAM download when PMODE selects "SPI, fallback USB" or flash is absent/invalid. **Confirm the PMODE strapping and find the flash chip** at step 1.
3. **Plaintext flash image.** **Confirmed** by the decrypted `CyUVCBootstrap` (`0x00000` bootstrap + `0x10000` app) and `FirmwareReset.exe`'s host-side decryption. **Still dump our unit's flash** at step 3 to preserve per-unit factory calibration and confirm its exact offset.

If these three hold, the device can't be bricked in practice. The ROM bootloader is immutable, development runs from RAM, and a clip-programmer backup restores the flash whatever happens.

## Safe path (each step has a go/no-go gate)

| # | Step | Writes anything? | Gate to continue |
|---|---|---|---|
| 1 | Open the case (screws under the rubber base). Photograph both board sides. Identify the controller (expect `CYUSB3014-BZX`), the flash (expect Macronix `MX25L3206E`), the image sensors, LED drivers, any test pads or boot jumpers, and the 3-pin serial header. Optionally, listen on that header with a 3.3 V USB-UART at common baud rates. | No | Chip family confirmed, and the flash part number is known |
| 2 | Stop and disable `ultraleap-hand-tracking-service`. | No | It stays stopped across reboot |
| 3 | **Back up the flash** with a SOIC-8 test clip and a CH341A-class programmer (or a Pi/FT2232 via `flashrom`), board **unpowered**. Read it at least twice and check the sha256 values match. Store copies off the machine. | No | Two identical dumps; the calibration bytes match what `leapcam -C` reports |
| 4 | Analyse the dump: header format, ARM9 (or 8051) code, sensor I²C init tables, GPIF config, the calibration location, the `1.7.0` string, and the auth/handshake logic. | No | We can identify the sensor init and the streaming config |
| 5 | Reach **USB boot mode** without touching the flash, using the PMODE/boot jumper or by holding the flash CS inactive at power-up. The device should enumerate as the Cypress bootloader. | No | `04b4:00f3` (or the FX2 equivalent) appears; a plain power cycle returns to the stock `f182:0003` |
| 6 | Load a **"hello world" into RAM** (blink or enumerate with our own descriptors). Then load the stock image from the dump into RAM, to confirm it works when loaded this way. | RAM only | Both run; a power cycle restores stock |
| 7 | Build our firmware in RAM: sensor init, GPIF capture, UVC streaming, LED control, calibration readout, and a fix for the stream-start slowdown. | RAM only | Our firmware matches stock features and frame rate across many stream starts |
| 8 | Only then **write the flash**, with the verified backup and the clip ready. Keep the stock image restorable. | **Flash** | Boots our image; restore from backup tested at least once |

## Hard rules

- **Never write flash or EEPROM without two matching, off-machine backups.**
- **Never lose the factory calibration.** It is per-unit and can't be recreated.
- Keep `ultraleap-hand-tracking-service` stopped. It auto-flashes stock firmware.
- Clip only on an unpowered board. Double-check pin 1 orientation before connecting.
- Prefer RAM loading for all development. A flash write is the last step, not the debug loop.

## What our firmware must do (from the USB side we already know)

- Enumerate as UVC 1.0 with bulk streaming on EP `0x83`, using the frame indices 1–6 (640/752 × 480/240/120) and the intervals that `leapcam` and `leapd` use.
- Interleave the left and right sensors byte-wise (YUYV-sized frames).
- Implement the repurposed controls:
  - CT zoom → exposure in µs;
  - PU gain → analog gain 16–63;
  - PU contrast → `(selector | value << 6)` for HDR, 180° rotate, and LEDs 2/3/4;
  - PU `0x08`/`0x07` → register address/data.
- Serve the factory calibration at registers `0x64+`, either keeping the stock layout so `leapcam -C` keeps working, or moving to a new documented layout.
- The SHA-1 challenge auth can be **dropped**. It only exists to gate stock streaming.
- New: no stream-start slowdown, per-frame exposure and LED sync, and maybe more modes.

## Open questions

- Exact controller part and package, and whether its debug pins (JTAG on FX3) are reachable.
- Image sensor model (needed for its register map); can now be investigated directly in the decrypted `CyPeripheral` v1.7.0 ARM9 image before opening the case.
- How the LEDs are driven (GPIO/PWM from the controller, or a separate driver); also inspectable in the decrypted `CyPeripheral` image.
- Exact SPI flash offset of the per-unit factory calibration (likely above `0x30000`; confirmed by dumping flash at step 3).
- What the "unlocked" `CyPeripheral` v1.7.1 (`UnlockDevice.exe`) changes compared with stock v1.7.0 (`RestoreDevice.exe`) — now directly diffable in plaintext.
- Root cause of the stock slowdown (a firmware resource leak per probe/commit?) — also inspectable in the decrypted v1.7.0 image, and moot once our firmware runs.

## Shopping / tools

- SOIC-8 test clip with a CH341A programmer (or a Raspberry Pi or FT2232H board) and `flashrom`.
- Fine-tip probes, magnification, a multimeter.
- Infineon EZ-USB FX3 SDK (ARM GCC) or `fx3`/`cyusb` loader tools. For FX2: `fxload` and `sdcc`.
- Optional: a logic analyser for the sensor I²C bus.

## Repo pointers

- `leapcam/leapcam.c`: open driver, protocol reference.
- `captures/`: leapd usbmon captures (the per-unit register dump is not in the repo). `tools/usbcap.py` and `tools/decode_ctrl.py` capture and decode them.
- `tools/decrypt_fw.py`: decrypts Leap `.dat` and unencrypted-LMD `.ldat` firmware blobs (`leapuvc` tools) to plaintext FX3 `.img` files and prints section tables.
- `tools/fx3flash.c`: native Linux `libusb-1.0` FX3 RAM loader (`04b4:00f3`, `0xA0`) and `CyBootProgrammer` (`04b4:4720`) SPI flash dump/restore/verify tool (`0xB0`/`0xC2`/`0xC3`/`0xC4`).
- `tools/uvcflash.c`: native Linux `libusb-1.0` live UVC A/B flasher & slot switcher (`f182:0003`: status/reg `0x60`, reg `0x28` erase `0xe2817da6` + CT sel `0x06` 16-bit word stream, instant slot flip `0x91f15151`).
- `firmware/stock/`: `SHA256SUMS` of the decrypted plaintext FX3 `.img` files from `leapuvc` (`CyBootProgrammer.img`, `CyUVCBootstrap.img`, `CyPeripheral_1.7.0_stock.img`, `CyPeripheral_1.7.1_unlock.img`); the images themselves are not distributed, regenerate them with `tools/decrypt_fw.py`.
- `docs/research/2026-11-30-stock-firmware-re.md`: reverse-engineering plan and known memory map for `CyPeripheral_1.7.0_stock.img`.
- `vendor/root/usr/share/ultraleap/firmware/`: encrypted vendor blobs (gitignored; mirror of the 6.2.0 `.deb`).

**Next action:** step 1 (open the case, photograph the board). It writes nothing.
