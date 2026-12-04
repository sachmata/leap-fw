# Stock LMC1 Firmware (`CyPeripheral` v1.7.0) — Pass 1 RE Findings

Date: 2026-11-30  
Target binary: `firmware/stock/CyPeripheral_1.7.0_stock.img` (131,072 B, entry `0x4001fee4`)  
Method: Wrapped FX3 sections (`0x00000100`, `0x40003000–0x40020298`, `0x40030000–0x40031310`) into an ELF32 ARM (`EM_ARM`) image and disassembled Leap's ARM9 application (`0x40003000–0x40009954`) with `llvm-objdump` + Python verification scripts. **No hardware was touched or flashed.**

---

## Executive Summary

1. **Image Sensor:** Dual **Aptina / ON Semiconductor MT9V024** (752×480 monochrome/IR global-shutter CMOS, 27 MHz pixel clock, Fine Shutter Width registers `0xD3–0xD5`, 64-bit Fuse ID `0x68–0x6B`). Both sensors share I²C address `0x90` (7-bit `0x48`) during normal operation for simultaneous broadcast writes; **FX3 GPIO 17** shifts Sensor 0 to `0x98` (7-bit `0x4C`) during boot to read each sensor's unique Fuse ID individually.
2. **GPIF II & DMA:** Standard Cypress **AN75779** 16-bit synchronous slave GPIF II state machine (`GPIF_CONFIG = 0x80008300`, `GPIF_BUS_CONFIG = 0x00000067`), sampling on **rising edge** of external sensor `PCLK`, with **active-HIGH** `LV` (`CTRL[11]`) and `FV` (`CTRL[12]`). Uses a 2-to-1 `MANUAL_MANY_TO_ONE` DMA channel (`PIB_SOCKET_0/1` → `UIB_SOCKET_CONS_3` / EP `0x83`) with **6 × 16,384-byte buffers** (`16,368` B = `0x3FF0` B payload = `8,184` 16-bit words per buffer, plus 12 B UVC header and 4 B footer).
3. **IR LED Control:** The 3 IR LEDs are driven by **plain simple FX3 GPIOs** — **GPIO 20** (LED 0 / PU Contrast sel 2), **GPIO 21** (LED 1 / sel 3), and **GPIO 25** (LED 2 / sel 4), active-HIGH, **not** PWM/complex GPIOs. FX3 updates them once per frame at End-Of-Frame (`0x400072e8`), including built-in dark-frame/chase strobe modes (`0..21`) controlled via PU `0x0A`. The MT9V024's own `LED_OUT` pin (`Reg 0x1B`) is left at its power-on default (active-HIGH during sensor exposure), so any exposure-synchronized hardware strobing is external to the FX3 (gating `LED_OUT` with GPIOs 20/21/25).
4. **Root Cause of Stream-Start FPS Slowdown:** Found and verified to the exact instruction. A hidden `.data` variable `g_bw_pct` at **`0x400303cc`** (`reg + 0x138`, initialized to `100`) is decremented by `2` down to a floor of **`84`** (`0x40008244–0x40008260`) whenever PIB thread write overruns (`0x1005`/`0x1006`) occur after `g_buf_count > 200`. It is **never reset** on `VS_COMMIT`, stream stop/start, `SET_INTERFACE`, or USB bus reset — only a power cycle reloads `.data`. Worse, `SensorApplyGeometryAndTiming` (`0x40003fc4`) applies `g_bw_pct` to **both** `HBLANK` and `VBLANK` independently (using an unscaled `width + 224` row-length denominator for `VBLANK`), scaling FPS by **`(g_bw_pct / 100)²`**: at `g_bw_pct = 84`, Mode 2 drops from **115.31 → 81.31 fps** and Mode 1 from **57.55 → 40.66 fps** (exact match to measured hardware behavior).

---

## 1. Image Sensor Model & Full I²C Register Map

### 1.1 Hardware Identification & I²C Addressing

- **Sensor model:** **Aptina / ON Semiconductor MT9V024** (752×480, 1/3", monochrome/IR global shutter, 27 MHz `SYSCLK`/`PCLK`).
  - Confirmed by: 752×480 native window (`0x40004154`: `752 - width`), Fine Shutter Width registers `0xD3–0xD5` (unique to MT9V024/MT9V034), 64-bit Fuse ID readout at `0x68–0x6B`, 25-tile digital gain array `0x80–0x98`, HDR knee-point voltage registers `0x31–0x33`, and `0x0D` Read Mode default mask `0x0300`.
- **I²C bus configuration (`0x40007a3c–0x40007a60`):** `400 kHz` (`0x00061a80`), register mode (`isDma = 0`).
- **Dual-sensor I²C addressing trick (FX3 GPIO 17):**
  - `0x40003b3c` (`SensorWriteReg(reg, hi, lo)`): writes 16-bit big-endian value via `CyU3PI2cTransmitBytes` (`0x4001de74`) to slave address **`0x90`** (7-bit `0x48`), followed by `CyU3PThreadRelinquish` (`0x4001c350`).
  - `0x40003c68` (`SensorReadReg(sensor_id, reg, out_buf)`): reads 16-bit value via `CyU3PI2cReceiveBytes` (`0x4001e0b4`, repeated-start `ctrlMask = 0x0002`):
    - `sensor_id == 0`: **`0x98` / `0x99`** (7-bit `0x4C`)
    - `sensor_id != 0`: **`0x90` / `0x91`** (7-bit `0x48`)
  - During boot (`0x40007ca4–0x40007d34`), firmware drives **GPIO 17 HIGH** (`S_CTRL_ADR1` on Sensor 0) so Sensor 0 responds at `0x98` while Sensor 1 stays at `0x90`, reads `0x68–0x6B` from both sensors into `reg[0x50..0x57]` (Sensor 0) and `reg[0x58..0x5F]` (Sensor 1), then drives **GPIO 17 LOW** so both sensors share address `0x90` and receive all subsequent I²C writes simultaneously.

### 1.2 Boot Initialization Sequence

1. **Hardware reset (`0x400043dc`):** Drive **GPIO 22 (`RESET_BAR`)** LOW for 2 ms, HIGH for 2 ms.
2. **Fuse ID read (`0x40007ca4–0x40007d34`):** GPIO 17 = HIGH → read `0x68..0x6B` from `0x98` and `0x90` → GPIO 17 = LOW.
3. **Sensor register init (`0x4000441c–0x40004508`):** Drive **GPIO 18 (`STANDBY`)** LOW, initialize state structs (`0x40030284`, `0x400306b8`), then write:

| Step | Reg | Value | MT9V024 Register Name | Purpose |
|---:|---:|---:|---|---|
| 1 | `0xAF` | `0x0000` | `AEC_AGC_ENABLE` | Disable AEC and AGC (manual exposure & gain) |
| 2 | `0x70` | `0x0003` | `ROW_NOISE_CORR_CTRL` | Enable row noise correction |
| 3 | `0x71` | `0x0022` | `ROW_NOISE_CONSTANT` | Default row noise constant (34) |
| 4 | `0x46` | `0x231D` | `DARK_AVG_THRESHOLDS` | Dark pixel avg thresholds: hi=`35` (`0x23`), lo=`29` (`0x1D`) |
| 5 | `0x4C` | `0x0001` | `BL_CALIB_CONTROL` | Manual black-level calibration override |
| 6 | `0x47` | `0x00A0` | `BL_CALIB_STEP_SIZE` / avg | Black-level calibration value (`160`) |
| 7 | `0x35` | `0x0010` | `ANALOG_GAIN` | Analog gain = `16` (1.0× minimum) |
| 8 | `0x1C` | `0x0203` | `DATA_COMPRESSION` | 10-bit to 8-bit companding / ADC mode 1 |
| 9 | `0x2C` | `0x0007` | `VREF_ADC_CONTROL` | ADC reference voltage for mode 1 |

4. **Post-USB-init defaults (`0x40007f30–0x40007f64`):**
   - Applies 180° flip (`0x400041dc`, XOR'd with `reg[0x61] & 0x04`).
   - Calls `0x40003d88(val)` with `val = 32` (or `15` if `reg[0x61] & 0x08` is set), writing `Reg 0x46 = ((val+3) << 8) | (val-3)` and `Reg 0x71 = val + 2`.

### 1.3 Complete MT9V024 Register Map Used by Firmware

| Reg | Name | Writer Function | Formula / Values |
|---:|---|---|---|
| `0x01` | `COL_START` | `0x4000414c` | `(752 - width) / 2 + 1` → `57` (640w) or `1` (752w) |
| `0x02` | `ROW_START` | `0x40003fe0` | `center = (flip_bits ? 484 - row_center : row_center + 4)`; `row_start = center - (eff_height / 2)` (default `4`) |
| `0x03` | `WINDOW_HEIGHT` | `0x4000418c` | `eff_height = 480 >> row_bin_shift` (default `480`) |
| `0x04` | `WINDOW_WIDTH` | `0x40004138` | `640` or `752` |
| `0x05` | `HORIZ_BLANK` | `0x40004124` | `clamp((27000 * width) / (max_bw * bw_pct / 100) - width, max(61, 704 - width), 1023)` where `max_bw = 20000` (USB2) or `200000` (USB3) |
| `0x06` | `VERT_BLANK` | `0x40004170` | `((dwFrameInterval * 2700 / (bw_pct * fps_scale / 100)) - 4) / (width + 224) - height` |
| `0x08` | `SHUTTER_WIDTH1` | `0x40003f30` | HDR only: `((exposure_us * 27) * 8 / 9) / (width + hblank)` |
| `0x09` | `SHUTTER_WIDTH2` | `0x40003f78` | HDR only: `((exposure_us * 27) * 89 / 90) / (width + hblank)` |
| `0x0A` | `SHUTTER_WIDTH_CTRL` | `0x40004398` | `0x0000` (HDR ON) / `0x0164` (HDR OFF) |
| `0x0B` | `TOTAL_SHUTTER_WIDTH` | `0x40003e90` | `(exposure_us * 27) / (width + hblank)` |
| `0x0C` | `RESET` | `0x4000422c` | `0x0001` (soft reset pulse after changing vertical ROI shift via Contrast sel 6) |
| `0x0D` | `READ_MODE` | `0x4000419c` | `0x0300 \| flip_bits \| bin_bits` (`flip_bits`: `0x30` = Row+Col flip when `flip==0`, `0x00` when `flip!=0`; `bin_bits` from `0x4001fc00`: `0`=1×, `1`=2×, `2`=4× vertical binning) |
| `0x0F` | `PIXEL_OP_MODE` | `0x40004358` | `0x0101` (HDR ON) / `0x0100` (HDR OFF) |
| `0x1C` | `DATA_COMPRESSION` | `0x40003cdc` | PU `0x09` (Gamma): `0` → `0x0202`, non-zero → `0x0203` |
| `0x2C` | `VREF_ADC_CONTROL` | `0x40003cfc` | PU `0x09` (Gamma): `0` → `0x0004`, non-zero → `0x0007` |
| `0x31` | `V1_CTRL` | `0x40004368` | `0x003F` (`63`) when HDR enabled |
| `0x32` | `V2_CTRL` | `0x40004378` | `0x0021` (`33`) when HDR enabled |
| `0x33` | `V3_CTRL` | `0x40004388` | `0x0006` (`6`) when HDR enabled |
| `0x35` | `ANALOG_GAIN` | `0x40003d24` | PU `0x04` (Gain): `16..63` (`0x0010..0x003F`) |
| `0x46` | `DARK_AVG_THRESH` | `0x40003d88` | `((v + 3) << 8) \| (v - 3)` (`0x231D` for `v=32`) |
| `0x47` | `BL_CALIB_STEP` | `0x400044bc` | `0x00A0` (init) |
| `0x4C` | `BL_CALIB_CTRL` | `0x400044ac` | `0x0001` (init) |
| `0x68–0x6B` | `FUSE_ID[0..3]` | `0x40007cac` (read) | 64-bit unique die ID per sensor → `reg[0x50..0x5F]` |
| `0x70` | `ROW_NOISE_CTRL` | `0x4000447c` | `0x0003` (init) |
| `0x71` | `ROW_NOISE_CONST` | `0x40003da8` | `v + 2` (`0x0022` for `v=32`) |
| `0x80–0x98` | `TILED_DIGITAL_GAIN` | `0x40003d4c` | PU `0x02` (Brightness): writes same 8-bit gain (`4..15`) to all 25 tiles |
| `0xAF` | `AEC_AGC_ENABLE` | `0x4000446c` | `0x0000` (init) |
| `0xD3` | `FINE_SHUTTER_W1` | `0x40003f44` | HDR only: `((exposure_us * 27) * 8 / 9) % (width + hblank)` |
| `0xD4` | `FINE_SHUTTER_W2` | `0x40003f8c` | HDR only: `((exposure_us * 27) * 89 / 90) % (width + hblank)` |
| `0xD5` | `FINE_SHUTTER_TOTAL` | `0x40003ea4` | `(exposure_us * 27) % (width + hblank)` |

### 1.4 Frame Modes 1–6 (`0x40004274`, USB 2.0 HS at `bw_pct = 100`)

| UVC Index | Width × Height | `0x01` Col Start | `0x0D` Read Mode (default flip) | Vertical Bin | `0x05` HBLANK | `0x06` VBLANK (at nominal interval) | Nominal FPS |
|---:|---|---:|---|---:|---:|---:|---:|
| **1** | `640 × 480` | `57` | `0x0330` | 1× | `224` | `63` (at `173913`) | `57.55` |
| **2** | `640 × 240` | `57` | `0x0331` | 2× | `224` | `31` (at `86956`) | `115.31` |
| **3** | `640 × 120` | `57` | `0x0332` | 4× | `224` | `15` (at `43478`) | `231.48` |
| **4** | `752 × 480` | `1` | `0x0330` | 1× | `263` | `1` (at `173913`) | `55.30` |
| **5** | `752 × 240` | `1` | `0x0331` | 2× | `263` | `0` (at `86956`) | `110.84` |
| **6** | `752 × 120` | `1` | `0x0332` | 4× | `263` | `0` (at `43478`) | `221.67` |

*(UVC probe/commit interval bounds table at `0x4001fc34`: max interval `333333` [30 fps] for all 6 modes; min intervals `125000` [80 fps], `62500` [160 fps], `31250` [320 fps] for 480/240/120 heights.)*

---

## 2. GPIF II Configuration & DMA Setup

### 2.1 PIB Clock & IO Matrix

- **IO Matrix (`0x40007280`, `CyU3PDeviceConfigureIOMatrix` at `0x4000a560`):**
  - `isDQ32Bit = 0` (**16-bit GPIF II bus** `DQ[15:0]`, interleaving 8-bit left + 8-bit right sensor pixels into 16-bit words)
  - `useUart = 1`, `useI2C = 1`, `useI2S = 0`, `useSpi = 1`, `lppMode = 0` (`CY_U3P_IO_MATRIX_LPP_DEFAULT`)
  - `gpioSimpleEn = {0, 0}`, `gpioComplexEn = {0, 0}` (GPIOs 17–25 are claimed individually via `CyU3PDeviceGpioOverride`)
- **PIB Clock (`0x40007c30`, `CyU3PPibInit` at `0x4001223c`):**
  - `clkSrc = 3` (`CY_U3P_SYS_CLK`), `clkDiv = 2`, `isHalfDiv = 0`, `isDllEnable = 0` (~192–200 MHz internal PIB clock).

### 2.2 GPIF II Descriptor (`CyU3PGpifConfig_t` at `0x4001fbe4`)

Loaded once on first stream start via `0x40003aec` → `CyU3PGpifLoad(0x4001fbe4)` (`0x40012958`) + `CyU3PGpifSMStart(0, 0)` (`0x40012c7c`):

| Field | Value | Address / Contents |
|---|---|---|
| `stateCount` | `16` (`0x10`) | 16 states (0..15) |
| `stateData` | `0x4003000c` | 13 unique 24-byte waveform entries (`0x4003000c–0x40030144`) |
| `statePosition` | `0x40030144` | `[0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 1, 10, 8, 11, 1, 12]` |
| `functionCount` | `6` | `0x40030000`: `{0x0000, 0x5555, 0x0808, 0x8888, 0xAAAA, 0x3333}` |
| `regCount` | `76` (`0x4C`) | `0x40030154–0x40030284` |

### 2.3 Key GPIF II Registers (`0x40030154`)

| Index | Offset | Register | Value | Decoded Meaning |
|---:|---:|---|---:|---|
| `0` | `+0x000` | `GPIF_CONFIG` | `0x80008300` | `ENABLE=1`, `THREAD_IN_STATE=1`, **Synchronous** (`SYNC=0`), **External PCLK** (`CLK_SOURCE=0`, `CLK_OUT=0`), **Rising-edge sample** (`CLK_INVERT=0`) |
| `1` | `+0x004` | `GPIF_BUS_CONFIG` | `0x00000067` | `BUS_WIDTH = 01` (**16-bit data bus** `DQ[15:0]`) |
| `3` | `+0x00C` | `GPIF_AD_CONFIG` | `0x00000046` | Address/data bus routing |
| `6` | `+0x018` | `GPIF_INTR_MASK` | `0x00000002` | `GPIF_INTR` enabled for SM interrupts (partial-buffer wrap-up) |
| `9` | `+0x024` | `GPIF_CTRL_BUS_DIRECTION` | `0x00000400` | `CTRL[10]` = output; `CTRL[11]` (**LV**) & `CTRL[12]` (**FV**) = inputs |
| `11` | `+0x02C` | `GPIF_CTRL_BUS_POLARITY` | `0x00000020` | `CTRL[11]` (**LV**) & `CTRL[12]` (**FV**) = polarity `0` (**active-HIGH**) |
| `34`, `39` | `+0x088`, `+0x09C` | `ADDR_COUNT_LIMIT` / `DATA_COUNT_LIMIT` | `0x00001FF7` | `8,183` → **8,184 × 16-bit transfers = `16,368` B (`0x3FF0` B)** per DMA buffer (ping-pong sockets 0 & 1) |
| `63–66` | `+0x0FC..0x108` | `GPIF_THREAD_CONFIG[0..3]` | `0x80010400..03` | Threads 0–3 enabled, watermark = 4, sockets 0–3 |

- **State Machine Operation (AN75779 ping-pong):** Alternates filling PIB Thread 0 (`ADDR_CNT_HIT`, lambda `19`) and PIB Thread 1 (`DATA_CNT_HIT`, lambda `20`) while `FV` (lambda `12`) and `LV` (lambda `11`) are HIGH. When `FV` falls mid-buffer, the SM enters states `8` or `10` and raises `CYU3P_GPIF_EVT_SM_INTERRUPT` → callback `0x40007210` → `0x40003a90` calls `CyU3PDmaMultiChannelSetWrapUp(0x4003204c, sck)` (`0x4000ffd0`) to commit the partial End-Of-Frame buffer.

### 2.4 DMA Channel & USB Streaming Endpoint (`0x40007e34–0x40007f18`)

- **USB Endpoints:**
  - `EP 0x83` (Video Streaming Bulk IN): `epType = 2` (Bulk), `pcktSize = 1024`, `burstLen = 16`, **unconditionally** (`0x40007e34–0x40007e68`; corrected 2026-12-01: there is no HS `512` branch, and `512` on HS breaks the consumer).
  - `EP 0x82` (Video Control Interrupt IN): `epType = 3` (Interrupt), `pcktSize = 64`, `burstLen = 1`.
- **DMA Multi-Channel (`CyU3PDmaMultiChannelCreate` at `0x4000de3c`, handle `0x4003204c`):**
  - `type`: `7` (`CY_U3P_DMA_TYPE_MANUAL_MANY_TO_ONE`)
  - `dmaMode`: `0` (`CY_U3P_DMA_MODE_BYTE`)
  - `size`: **`16,384` bytes (`0x4000`)**
  - `count`: **`6` buffers** (per socket / pool)
  - `validSckCount`: `2`
  - `prodSckId[0..1]`: `0x0100` (`CY_U3P_PIB_SOCKET_0`), `0x0101` (`CY_U3P_PIB_SOCKET_1`)
  - `consSckId[0]`: `0x0303` (`CY_U3P_UIB_SOCKET_CONS_3`, EP `0x83`)
  - `prodHeader`: **`12` bytes** (UVC payload header, filled by `0x400072e8`)
  - `prodFooter`: **`4` bytes** (`16384 - 12 - 4 = 16368 = 0x3FF0` max GPIF payload)
  - `consHeader`: `0`
  - `notification`: `0x18` (`PROD_EVENT | CONS_EVENT`), callback `0x40007140` (increments `[0x400308c8]` on `CONS_EVENT` `0x10`).
- **End-of-Frame Detection & Telemetry Footer (`0x40007fa4–0x400080c0`):**
  - If `dmaBuf.count == 0x3FF0`: full mid-frame buffer → write 12-byte UVC header without EOF.
  - If `dmaBuf.count != 0x3FF0`: partial EOF buffer → write 12-byte UVC header **with EOF (`0x02`)**, update IR LEDs & pending ROI/binning in `0x400072e8`, and overwrite the **last 12 bytes** of the frame with Leap's duplicated-pair metadata (ROI center, frame mod, LED state, exposure, analog gain, ROI shift).

---

## 3. IR LED Control & Complete FX3 GPIO Pinout

All 9 GPIOs used by the Leap app are configured as **Simple GPIOs** (`CyU3PDeviceGpioOverride(..., isSimple = 1)` at `0x40007ac0–0x40007b30` and `CyU3PGpioSetSimpleConfig` at `0x40007b34–0x40007c2c`). **No Complex GPIO / PWM block is ever initialized or used.**

| FX3 GPIO | Init Out | Polarity / Type | Signal Function | Verified Code Locations |
|---:|---:|---|---|---|
| **17** | `0` | Simple Out | Sensor 0 `S_CTRL_ADR1` (I²C addr `0x90`↔`0x98`) | `0x40007ca4` (HIGH for Fuse ID), `0x40007d30` (LOW for broadcast) |
| **18** | `0` | Simple Out | Sensor `STANDBY` (active-HIGH) | `0x40004428` (LOW), `0x40008390` (LOW on first stream start) |
| **19** | `1` | Simple Out | Static HIGH output (power / OE rail) | `0x40007b78` (never toggled after init) |
| **20** | `0` | Simple Out, Active-HIGH | **IR LED 0** (PU Contrast `0x03`, sel `2`) | `0x40008c14` → `[0x400303a4]`, driven at `0x40007394..0x400077b4`, `0x400082d0`, `0x40008320`, `0x40009674` |
| **21** | `0` | Simple Out, Active-HIGH | **IR LED 1** (PU Contrast `0x03`, sel `3`) | `0x40008c00` → `[0x400303a8]`, driven at `0x400073a8..0x400077d8`, `0x400082dc`, `0x4000832c`, `0x40009680` |
| **22** | `1` | Simple Out, Active-LOW | Sensor `RESET_BAR` | `0x400043dc` (2 ms LOW pulse, 2 ms HIGH) |
| **23** | `1` | Simple Out | Status LED pin A (complementary to GPIO 24) | `0x40007188` (status), `0x400078dc` (decimal error blink) |
| **24** | `0` | Simple Out | Status LED pin B (HIGH when streaming) | `0x40007188` (status), `0x400078dc` (decimal error blink) |
| **25** | `0` | Simple Out, Active-HIGH | **IR LED 2** (PU Contrast `0x03`, sel `4`) | `0x40008bec` → `[0x400303ac]`, driven at `0x400073bc..0x400077f8`, `0x400082e8`, `0x40008338`, `0x4000968c` |

### LED Timing & Strobe Behavior

- **FX3 side:** GPIOs 20, 21, 25 are updated in software once per frame inside `0x400072e8` (at End-Of-Frame, before committing the last DMA buffer of the frame). On stream start (`0x4000831c`) all 3 are driven HIGH; on stream stop (`0x400082cc`) all 3 are driven LOW.
- **Hidden Strobe / Pattern Modes (PU `0x0A` → `[0x400308d8]`):**
  - `0` (default): Continuous per-LED enable from PU Contrast `0x03` selectors `2`, `3`, `4`.
  - `1..15`: Ambient-subtraction strobe — LEDs OFF on `frame_cnt % mode == 0` (dark frame), ON otherwise (for `mode > 2`, `frame_cnt % mode == 1` alternates GPIO 20 vs GPIO 25).
  - `16..21`: Fixed multi-frame LED chase/alternation patterns (`frame_cnt % 2`, `% 3`, or `% 4`).
- **Sensor exposure strobe:** MT9V024 has a hardware `LED_OUT` pin (`Reg 0x1B`, default `0x0000` = active-HIGH during exposure). Firmware never disables `Reg 0x1B`; therefore, if the LMC1 hardware strobes the IR LEDs to exposure, it is done externally on the PCB by gating the sensor's `LED_OUT` with FX3 GPIOs 20/21/25.

---

## 4. Root Cause of the Stock Stream-Start FPS Slowdown

### 4.1 Complete Call Trace (`VS_COMMIT` → Stream Start → Overrun → Stream Stop)

1. **`VS_COMMIT` (`0x400098d0` in USB Setup Callback → `0x40008ae4–0x40008b58` in Control Thread):**
   - Checks auth flag `[0x400308c8 + 0x1b4]`; if authenticated, clears it and sets `start_pending` (`[0x400308c8 + 0x1e0] = 1`).
   - Control thread reads 26-byte UVC commit struct (`0x40030a88`), calls `0x40003dd0(dwFrameInterval)` and `0x40004274(bFrameIndex)` (which calls `SensorApplyGeometryAndTiming(1)` at `0x40003fc4`), then sets event bit `0x01` (`START_STREAM`) on event group `0x40030a34`.
2. **Stream Start (`0x40008300–0x400083d0` in Streaming Thread):**
   - Turns on IR LEDs (GPIOs 20/21/25) and status LED (`0x40007188(1)`).
   - Calls `CyU3PDmaMultiChannelSetXfer(0x4003204c, 0, 0)` (`0x4000ec14`) and `CyU3PGpifControlSWInput(0)` (`0x40012ef0`).
   - Zeroes `g_buf_count` (`+0x19c`), `g_frame_bufs` (`+0x1a0`), `g_last_overrun_buf` (`+0x1ac`), `g_cons_count` (`+0x00`).
   - **Does NOT reset `g_bw_pct` (`0x400303cc`) or `g_clean_buf_count` (`+0x1a4`)!**
   - On first start (`+0x1b0 == 0`): loads & starts GPIF II (`0x40003aec`). On subsequent starts (`+0x1b0 != 0`): calls `CyU3PGpifSMSwitch(0x0101, 0, 0x0101, 0, 2)` (`0x400083b8`) while the sensor is still free-running (GPIO 18 standby is never asserted on stop).
3. **Stream Stop (`0x400085cc` → `0x40008274–0x400082fc`, `0x400083fc–0x40008414`):**
   - Triggered by `SET_INTERFACE(alt=0)` (`0x40009750`), USB disconnect/reset/suspend (`0x40009954`), or unauthenticated `VS_COMMIT` (`0x4000993c`).
   - Resets DMA channel (`0x4000f0cc`), flushes EP `0x83` (`0x400130d8`), turns off IR LEDs. **Does NOT reset `g_bw_pct` (`0x400303cc`).**

### 4.2 The Exact Bug Mechanism

1. **PIB Overrun ISR (`0x4000715c`):** On `CYU3P_PIB_INTR_ERROR` (`r0 == 4`) with `cbArg == 0x1005` (`THR0_WR_OVERRUN`) or `0x1006` (`THR1_WR_OVERRUN`), sets `g_pib_overrun = 1` (`[0x400308cc]`).
2. **Adaptive Bandwidth Throttler (`0x40008208–0x40008268`):**
   ```c
   if (g_pib_overrun) {
       if (g_buf_count - g_last_overrun_buf > 25) {
           g_last_overrun_buf = g_buf_count;
           g_clean_buf_count = 0;
           if (g_buf_count > 200) {
               if (g_bw_pct > 85) {        // 0x4000824c: cmp r3, #85
                   g_bw_pct -= 2;          // 0x40008254: subhi r3, r3, #2  (100 -> 98 -> ... -> 84)
               }
           }
           SensorSetBandwidthPct(g_bw_pct); // 0x40008260 -> 0x40004244 -> 0x40003fc4
       }
       g_pib_overrun = 0;
   }
   ```
3. **Why FPS drops from 115 → ~81 (and Mode 1 from 57 → ~40) — Squared Penalty Bug (`0x40004048–0x40004104`):**
   - `SensorApplyGeometryAndTiming` (`0x40003fc4`) scales `HBLANK` (`Reg 0x05`) so line time grows by `100 / g_bw_pct` (`224 → 388` clocks at `g_bw_pct = 84`, i.e., `864 → 1028` clks/line = `1.19×`).
   - It **also** scales `frame_clks` by `100 / g_bw_pct` when computing `VBLANK` (`Reg 0x06`), **and divides by hardcoded `width + 224` (`0x400040ec`) instead of `width + hblank`**!
   - Therefore total frame clocks grow as `(100 / g_bw_pct)²`:
     - At `g_bw_pct = 100`: `HBLANK = 224`, `VBLANK = 31` (Mode 2) → **115.31 fps** (Mode 1: **57.55 fps**)
     - At `g_bw_pct = 84` (floor): `HBLANK = 388`, `VBLANK = 83` (Mode 2) → **81.31 fps** (Mode 1: **40.66 fps**)
4. **Why it looks "hidden" and survives USB reset:**
   - `g_bw_pct` is at `0x400303cc` (`reg + 0x138`), outside the 256-byte UVC register window (`0x40030294–0x40030393`).
   - Neither `VS_COMMIT`, stream stop/start, `SET_INTERFACE`, nor USB reset (`0x40009954`) ever resets `0x400303cc` back to `100`.
   - The upward recovery path (`0x40008110–0x40008144`, `0x40008428–0x40008444`) requires `> 40,000 + (g_buf_count >> 3)` consecutive overrun-free buffers (~25+ seconds) per `+1%` step and caps at `98%` (`cmp lr, #97; bls`).

### 4.3 Patching vs. Custom Firmware

- **Direct binary patch (stock v1.7.0):** Replacing the single instruction at **`0x40008254`** (`0x82433002`: `subhi r3, r3, #2`) with `NOP` (`0xe1a00000`) permanently locks `g_bw_pct = 100` and eliminates the slowdown completely.
- **Custom firmware:** Simply omit the `g_bw_pct` throttler, compute `VBLANK` from the actual `(width + hblank)` line length, and cleanly stop/reset the GPIF SM + DMA channel (or assert `GPIO 18` standby) on stream stop/start.

---

## 5. Summary of Key Verified Addresses (`CyPeripheral_1.7.0_stock.img`)

| Address | Symbol / Role |
|---|---|
| `0x40003a90` | `GpifWrapUpDmaBuffer(ch, state)` — calls `CyU3PDmaMultiChannelSetWrapUp` for states 8/10 |
| `0x40003aec` | `GpifLoadAndStart()` — loads `0x4001fbe4`, starts SM at state 0 |
| `0x40003b3c` | `SensorWriteReg(reg, hi, lo)` — broadcast I²C write to `0x90` |
| `0x40003c68` | `SensorReadReg(sensor_id, reg, buf)` — individual I²C read (`0x98/0x99` or `0x90/0x91`) |
| `0x40003cdc` | `SensorSetCompanding(mode)` — writes `0x1C` and `0x2C` |
| `0x40003d24` | `SensorSetAnalogGain(gain)` — writes `0x35` (`16..63`) |
| `0x40003d4c` | `SensorSetDigitalGain(gain)` — writes `0x80..0x98` |
| `0x40003d88` | `SensorSetDarkLevel(val)` — writes `0x46` and `0x71` |
| `0x40003de0` | `SensorApplyExposure()` — writes `0x0B`/`0xD5` (and `0x08`/`0xD3`, `0x09`/`0xD4` in HDR) |
| `0x40003fc4` | `SensorApplyGeometryAndTiming(full)` — writes `0x01–0x06`, `0x0D`, then calls `0x40003de0` |
| `0x400041dc` | `SensorSetFlip(flip)` — sets `flip_bits` (`0x30` vs `0x00`) |
| `0x40004244` | `SensorSetBandwidthPct(pct)` — updates `g_timing.bw_pct` (`0x40030288`) & calls `0x40003fc4` |
| `0x40004274` | `SensorSetFrameMode(idx)` — sets width/height for modes 1–6 |
| `0x40004344` | `SensorSetHDR(en)` — writes `0x0F`, `0x31–0x33`, `0x0A` |
| `0x400043dc` | `SensorReset()` — toggles GPIO 22 (`RESET_BAR`) |
| `0x4000441c` | `SensorInit()` — clears GPIO 18 (`STANDBY`), writes init registers |
| `0x40007140` | `DmaCallback()` — increments consumer count on `CONS_EVENT` |
| `0x4000715c` | `PibCallback()` — sets `g_pib_overrun` (`[0x400308cc]`) on `0x1005`/`0x1006` |
| `0x40007188` | `SetStatusLed(active)` — drives GPIOs 23 & 24 |
| `0x40007210` | `GpifEventCallback()` — handles `CYU3P_GPIF_EVT_SM_INTERRUPT` |
| `0x400072e8` | `AddUvcHeaderAndUpdateLeds(buf, flags)` — UVC header, EOF LEDs (GPIOs 20/21/25), pending ROI |
| `0x40007a28` | `UvcAppThread()` — full init (I²C, GPIO, PIB, Sensor, USB, DMA) + streaming & throttle loop |
| `0x40008254` | **`subhi r3, r3, #2`** — decrements `g_bw_pct` (`0x400303cc`), root cause of FPS decay |
| `0x400085cc` | `StopStreaming()` — clears `START_STREAM`, sets `STOP_STREAM` event |
| `0x400087fc` | `UvcControlThread()` — UVC CT/PU/VS control dispatch loop |
| `0x400096e0` | `UsbSetupCallback()` — UVC class requests, `SET_INTERFACE`, hidden vendor `0xC2–0xC4` |
| `0x40009954` | `UsbEventCallback()` — calls `StopStreaming()` on USB reset/disconnect/suspend |
| `0x4001fbe4` | `CyU3PGpifConfig_t` — points to GPIF II tables at `0x40030000–0x40030284` |
| `0x40030284` | `g_timing` struct (`dwFrameInterval`, `bw_pct`, `exposure_us`, `flip_bits`, `fps_scale`) |
| `0x40030294` | `reg[0x00..0xFF]` UVC register array |
| `0x400303cc` | **`g_bw_pct`** (`reg + 0x138`, init `100`, hidden state that decays to `84`) |
| `0x400306b8` | `g_sensor_geom` struct (`hdr`, `width`, `row_bin_shift`, `row_center`, `height`) |
| `0x400308c8` | `g_stream_state` struct (overrun flag `+0x04`, LED mode `+0x10`, buf counters `+0x19c..0x1b0`) |
