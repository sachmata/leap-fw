# Custom LMC1 FX3 Firmware — Hardware Bring-Up Findings

Date: 2026-12-01  
Firmware: `firmware/custom/` (`OpenLMC1`, `reg[0x62..0x63] = 99 01`)  
Hardware: Leap Motion Controller LMC1 (`f182:0003`, serial `LPxxxxxxxxxxx`)

---

## 1. First-Boot Verification (Hardware)

Our clean-room open-source FX3 firmware (`arm-none-eabi-gcc 16.2.0` + FX3 SDK 1.3.1 compiled from source) booted on the LMC1 on the first try:

- **USB Enumeration:** `f182:0003` (`Leap Motion Controller`), `uvcflash status` succeeded immediately:
  - `Serial: LPxxxxxxxxxxx` (DMA SPI read from `0x00FF00`)
  - `Active slot: 0x01` (Slot 0, `0x010000`)
  - `Version reg: reg[0x61..0x63] = 09 99 01`
  - `Calibration: magic='CA' ver=2` (DMA SPI read from `0x0F0064`)
- **Auth-free UVC Streaming:** Streamed 230 frames in 2.0 s (~115.0 fps, 0 payload errors) with no SHA-1 authentication required.
- **`uvcflash flip` Recovery Verified:** Flipping `0x01 -> 0x08` from our custom firmware back to stock Slot 1 worked cleanly on the first try.

---

## 2. Safety Mechanism (`TEST_ROLLBACK=1`)

Verified from `CyUVCBootstrap` (`0x400781d0`):
- `CyUVCBootstrap` checks byte 0 of Slot 0 (`0x010000`): `'C'` (`0x43`) boots Slot 0; `'A'` (`0x41`) boots Slot 1 (`0x080000`).
- With known-good stock firmware in **Slot 1** and `TEST_ROLLBACK=1` custom firmware in **Slot 0**:
  1. Within ~5 ms of boot (before I²C, GPIF, or USB), custom firmware arms the **30 s FX3 hardware watchdog** (`CyU3PSysWatchDogConfigure(CyTrue, 30000)`) and clears Slot 0's header `'C'` → `'A'` (`0xFD`, 1-byte NOR write, no erase).
  2. Once USB enumerates (`CY_U3P_USB_EVENT_SETCONF`), the main loop feeds the watchdog (`CyU3PSysWatchDogClear()`).
  3. Any hang, crash, enumeration failure, or USB unplug/replug automatically boots known-good Slot 1.

---

## 3. Hardware & Protocol Observations

1. **Bi-color Status LED (FX3 GPIOs 23 & 24):**
   - `GPIO 24 = 1, GPIO 23 = 0` → **GREEN** (confirmed)
   - `GPIO 24 = 0, GPIO 23 = 1` → **RED** (confirmed)
   - `GPIO 24 = 0, GPIO 23 = 0` → **NOT off** (dim red).
   - `GPIO 24 = 1, GPIO 23 = 1` → **OFF** (confirmed 2026-12-01: dark between idle heartbeat blinks).
2. **Standalone `uvcflash flip` Bug Found & Fixed (`tools/uvcflash.c`):**
   - Stock v1.7.0 tears down the SPI controller after boot (`0x4000710c`). Writing `0x91F15151` to `reg[0x28..0x2b]` without first re-initializing SPI causes stock firmware to hang on the SPI write until power-cycled.
   - Fix: send `reg[0x30] = 2` (which invokes `0x40007000` `SpiFlashInit`) immediately before `0x91F15151` in `tools/uvcflash.c`.
3. **Frame-End FID Sync Fix (`firmware/custom/main.c`):**
   - Setting `g_new_frame = 1` inside `if (g_gpif_eof)` caused `g_fid` to toggle mid-frame while 1–2 queued full DMA buffers were still draining before the partial EOF buffer, splitting every frame in two.
   - Fix: set `g_new_frame = 1` strictly inside `if (is_eof)`, while keeping `CyU3PGpifControlSWInput(CyFalse)` gated on `g_gpif_eof && g_prod_count == g_cons_count`.
4. **`VS_PROBE` Negotiation (`firmware/custom/main.c`):**
   - Preserve `dwMaxVideoFrameSize` and `dwMaxPayloadTransferSize` (`16384`) on `SET_CUR` and match stock `GET_MIN` (`333333`) / `GET_MAX` (`min_iv`) interval ordering.
5. **`leapcam` Auth Handling (`leapcam/leapcam.c`):**
   - Updated `leapcam.c` to warn and continue on SHA-1 mismatch (matching `uvcflash.c`) so it works directly with auth-free custom/unlocked firmware.

---

## 4. Frame Truncation and 28.8 fps — Root Causes (2026-12-01)

1. **Truncated frames (every frame).** `MANUAL_MANY_TO_ONE` (PIB sockets 0/1 → EP `0x83`) loses its socket ping-pong order after the EOF wrap-up; the next frame starts on the wrong thread → one PIB overrun (`0x1005` / `0x101A`) and a truncated frame per frame.
   - Fix: at every frame boundary, once the EOF buffers have drained, run `CyU3PDmaMultiChannelReset`, `SetXfer(0, 0)`, `CyU3PGpifSMSwitch(257, 0, 257, 0, 2)`, `CyU3PGpifControlSWInput(CyFalse)`. AN75779 does this every frame; stock (`0x400081bc–0x400081fc`) does it every 7th frame or after a PIB overrun. Result: 100 % good frames.
   - Ruled out on hardware: releasing the gate immediately (worse), and EP `pcktSize = 512` on HS (no data, host transfer errors). Stock uses `1024` / `burstLen 16` regardless of speed (`0x40007e34–0x40007e68`).
2. **28.8 fps.** `CyU3PDmaMultiChannelGetBuffer(..., 20)` blocked while the GPIF was gated for the EOF release, delaying the release by about three sensor frames. Fix: poll with `CYU3P_NO_WAIT` while an EOF release is pending (stock polls with 0, `0x40007f98`). Result: **57.5 fps, 0 bad frames**.
3. **57.5 fps (resolved, §7):** every other sensor frame was lost because the end-of-frame gate opened after vblank. The cause was our watchdog clear, not the resync. Corrections to item 1: the per-frame resync was not the fix. The truncation came from late gate releases (the 20 ms `GetBuffer` wait), and the SM keeps socket order across frames by itself.

## 5. Stage-1 (`CyUVCBootstrap`) Image Validation and Fallback

From disassembly (`0x400781bc–0x40078288`, `0x400784b8–0x4007867c`); re-implemented in `tools/fx3img.py stage1`:
- Byte 0 is the slot flag (`'C'` / `'A'` / `0xFF`); stage-1 ignores it when validating. Byte 1 must be `'Y'`.
- Each section: `0 < bytes <= 0x100000`, and rejected if `addr + bytes > 0x40077fff && addr <= 0x4007ffff`, so nothing may overlap stage-1's region `0x40078000–0x4007ffff`.
- The word-sum of all section data must equal the stored checksum.
- On failure stage-1 tries the other slot, up to 5 attempts, then sits in a USB loop. It records the booted slot in `0x4007F000` (`1` = Slot 0, `8` = Slot 1).
- Not covered: a checksum-valid image that hangs before its guard. That gap is why every Slot 0 flash is gated by `tools/preguard_check.py` (Gate A: pre-guard machine code identical to `firmware/custom/reference/proven_slot0.elf`) plus Gate B (`fx3img.py stage1`).
- **NOR consequence:** the guard turns Slot 0's `'C'` into `'A'` by programming `0xFD` (clearing bits). Writing `'C'` back needs an erase, so after the first boot of a Slot 0 image, `uvcflash flip` can no longer re-select it. With both flags at `'A'`, stage-1 boots Slot 1, the safe fallback. Re-selecting Slot 0 means rewriting the slot.

## 6. RAM-Only Test Loader (no flash per iteration)

Design: `docs/design/2026-12-01-ram-loader-design.md`.

- **Launcher** = the custom app in Slot 0 (version marker `99 02`), with two vendor requests (`firmware/common/launcher_proto.h`):
  - `0xE0` writes RAM only inside `[0x40068000, 0x40070000)`.
  - `0xE1` jumps there.
- **Loader** (`firmware/loader/`, SDK `cyfx3_boot.a`, linked in that window) enumerates as `f182:0b00` and accepts `0xA0` writes to ITCM `[0x100, 0x4000)` and SYSMEM `[0x40003000, 0x40068000)`, then the jump. It never touches flash or `0x4007F000`.
- **Handover is manual.** `CyU3PUsbJumpBackToBooter` returns `0xFF` unless `glSwitchToBooter == 3`. Bit 1 of that flag is set only in `CyU3PUsbStart` when a no-renum boot firmware left USB running, and stage-1 boots the app with USB off.
  - So `jump_to_loader` does the teardown itself, in this order: stop streaming, GPIF off, DMA destroy, USB disconnect and stop, PIB/I²C/SPI de-init, watchdog clear, mask VIC and CPSR I/F, drain the write buffer, invalidate the I-cache, `bx`.
- **Loader watchdog:** `CyFx3BootWatchdogClear` does nothing until `CyFx3BootWatchdogConfigure` has set a period. `CyFx3BootDeviceInit` sets one only when `WDT_CS` bit 31 is clear. The loader therefore arms 30 s itself and clears it in its main loop. A hung loader still resets into stock.
- **Measured on hardware (2026-12-01):**
  - `launch` 0.8 s (6.2 s on the first run including the 5 s enumeration poll).
  - `ram --loader` → app enumerated in ≤ 3.3 s.
  - The loader stays up past 45 s idle.
  - The RAM-loaded app streams the same as the flashed build: 0 bad frames, 57.5 fps.
  - Ctrl-C during an upload sends no jump, the loader stays up, and a fresh upload works.
  - Replug → stock Slot 1.
- **Dev cycle:**
  1. Re-arm once per power-up: reflash the identical launcher (`uvcflash flash` 194 s + `flip` 6.8 s; see §5 for why `flip` alone cannot re-arm).
  2. Iterate with `fx3flash launch` + `fx3flash ram --loader <build>`, about 4 s per build. RAM builds from this source are launchers too, so iterations chain without replugging.

## 7. Full Frame Rate in All Modes (2026-12-01)

Offline analysis of stock v1.7.0 (streaming loop `0x40007f30–0x40008450`, GPIF callback `0x40007210`/`0x40003a90`, init `0x40007a28–0x40007f2c`), then RAM-loader iterations with on-device timing (32 kHz WDT1 counter, ~31 µs resolution, via a temporary vendor request).

**Stock vs ours, offline:**
- GPIF II tables (`0x4001fbe4`), DMA channel config, EP `0x83` config, thread priorities (both 8, 8 KB, no time slice) and cache settings are identical to ours.
- **GPIF SM end of frame:** states 8/10 (partial buffer in SCK0/SCK1) and 12/14 (frame ended on a full buffer) wait for `FV & LV & !SW_INPUT` (input 30), a level, not an edge. They resume on the other socket (8/12 → 15 → SCK1, 10/14 → 2 → SCK0), so MANY_TO_ONE order survives without a resync. `SMSwitch(…, 0, …)` restarts at state 0, which waits for FV low and then a whole new frame.
- **Stock loop:** `GetBuffer` with timeout 0. Each EOF buffer is followed by waiting for `prod == cons` (USB drain), then only `ControlSWInput(0)`. The full resync (DMA reset + `SetXfer` + `SMSwitch`) happens only every 7th frame or after a 0x1005/0x1006 overrun. Stock calls `tx_thread_relinquish` every iteration and never clears the watchdog.
- So the gate must reopen **inside vblank**: 31 rows ≈ 1 ms at 240p, 15 rows ≈ 0.48 ms at 120p, 4 rows (clamp) ≈ 150 µs at 752 wide. A late plain release starts capture mid-frame (truncated frame). A late resync skips the next frame.

**Measured (custom fw, 240p):**
- FV fall → EOF buffer commit: 3.6 ms. Buffers outstanding at FV fall: 0, so USB keeps up.
- 4.4 ms of the 4.5 ms hold was `CyU3PSysWatchDogClear()`, called on every loop iteration. It writes the always-on `watchdog_timer0` (32 kHz domain, ~2 ms per call).
- With the clear limited to once a second, the hold dropped to ~0.5 ms: 240p reached 115 fps, but 120p stayed at 115 (half). The remaining ~0.4 ms was the USB drain of the last buffer, which stock also waits for.
- Plain release, no per-frame resync (stock scheme): 120p at 201.5 fps. Stock measured with the same tool: 114.9 fps at 240p, 202.2 fps at 120p. 202 = 231 × 7/8: every 7th-frame resync waits for the drain and skips a frame.
- Real write overruns (0x1005/0x1006) only occur around stream stop/start. The ~3 errors per frame during streaming are `SCK_INACTIVE` (0x12/0x1A) from the wrap-up and harmless.
- Without any gate the SM stalls after one frame. The gate is needed only while the wrap-up runs.

**Fix (`firmware/custom/main.c`):**
- `gpif_event_cb` closes the gate, wraps up, and reopens it immediately (tens of µs after FV falls), unless a write overrun is pending. In that case the loop waits for the drain and does the full resync. (Since moved to interrupt context as `gpif_sm_isr`, see §10.)
- No periodic resync.
- The watchdog clear runs at most once a second and is deferred while a resync is pending, for at most 5 s.
- A stream stop clears a pending resync. Without that, an early version starved the guard and reset to stock after 30 s.

| Mode | Before | After (4 s runs, bad frames) | Nominal (`bw_pct` 100) | Stock |
|---|---|---|---|---|
| 1 640×480 | 0 fps | 57.4 (0) | 57.55 | |
| 2 640×240 | 57.4 | 114.9–115.1 (0–2) | 115.31 | 114.9 |
| 3 640×120 | 115.3 | 230.5–230.8 (0–2) | 231.48 | 202.2 |
| 4 752×480 | 0 | 53.9 (3) | 55.30 | |
| 5 752×240 | 54.1 | 108.1 (2) | 110.84 | |
| 6 752×120 | 106.9 | 213.0 (4) | 221.67 | |

- 45 s at 240p: 115.3 fps, 2 bad. 40 s idle afterwards: no watchdog reset.
- The few bad frames per run come at stream start or stop.
- Modes 4–6 run below nominal because the custom VBLANK is clamped to ≥ 4 rows.

## 8. Custom Firmware Resident in Slot 1 (2026-12-01)

Slot 1 now holds the full-frame-rate build (`firmware/custom/reference/resident_slot1.img`, sha256 `d092c69d…`, `99 02` launcher). Every power-up boots it, so the RAM dev cycle (§6) needs no re-arm.

**Order of operations:**
1. Gates passed (img == ELF, Gate A, Gate B).
2. The build was flashed to Slot 0 by stock (booted from Slot 1) and booted from Slot 0. It streamed 114.9 fps at 240p, 230.6 at 120p, 57.3 at 480p and 108.7 at 752×240.
3. The same bytes were written to Slot 1 by **stock running from RAM**, not by our never-tested writer, then flipped.
   - Stock from RAM reads `0x4007F000 = 1` (left by the Slot 0 boot), so its inactive slot is Slot 1.
4. The device rebooted from Slot 1 (`0x08`), streamed 114.9 / 230.8 fps, and `launch` → `ram` worked.
5. **Cold replug:** it boots Slot 1 (`0x08`, `99 02`, calibration intact). `launch` → `ram` works with no re-arm, then streams 114.9 / 230.5 fps with 0 bad frames.

**Loader change needed for step 3:** the RAM loader armed a 30 s watchdog, and stock never clears it. Stock started from RAM rebooted within ~30 s, which would have cut the 194 s write short. The loader now calls `CyFx3BootWatchdogConfigure(CyFalse, 0)` just before the jump (test `test_loader_disables_watchdog_before_jump`). Stock from RAM then stayed up past 47 s. Our app re-arms its own guard first thing; a hung RAM image is recovered by a replug.

**Recovery paths, all without an SPI clip:**
- **Bad test build in Slot 0:** its guard clears the `'C'` flag, so a replug boots Slot 1.
- **Interrupted Slot 1 write:** Slot 1 fails its checksum and stage-1 tries Slot 0 (§5; from disassembly, not yet seen on hardware).
- **Stock back in flash:** launcher → loader → stock in RAM → `uvcflash flash` (README).

**Remaining risk:** a checksum-valid Slot 1 image that hangs before USB on every boot cannot be recovered without a clip. That is why only bytes already booted from Slot 0 go into Slot 1.

**Side effects:**
- Leap's own software (leapd: SHA-1 auth, auto-flash) does not work with this firmware.
- **Power-only reset, fixed in source (not yet in Slot 1):** the guard was fed only after `SET_CONFIGURATION`, so with no host the device rebooted every 30 s.
  - The feed policy now lives in `firmware/common/wdt_policy.h` (host test `tests/c/test_wdt_policy.c`). A Slot 0 test build is still fed only once a host has configured it, so it falls back to Slot 1. The resident Slot 1 build is fed whenever its loop runs.
  - `SET_CONFIGURATION(0)` now marks the device unconfigured, as the USB spec requires.
  - **Checked on hardware** (build loaded into RAM), using the host's `SET_CONFIGURATION(0)` to simulate "no host":
    - A control build with Slot 0 rules re-enumerated within 45 s (USB address 111 → 112).
    - The fix stayed up for 70 s at the same address, then reconfigured and streamed at 114.8 fps.
  - The Slot 1 image (`resident_slot1.img`) predates this fix. It takes effect at power-up once a new build is promoted (Slot 0 boot first, then Slot 1).


## 9. Resident Firmware Improvements (2026-12-01)

Spec: `docs/design/2026-12-01-resident-fw-improvements-design.md` (§10 lists the
amendments). Resident Slot 1 is now `a215370c…` (99 03, including the review minors), pinned as
`reference/resident_slot1.*` and `reference/proven_slot0.*`. Slot 0 holds the same bytes with
flag `'A'`. History: `bf868184…` was promoted first, via stock-from-RAM. Then `a215370c…` was
booted from Slot 0 and written to Slot 1 with `fx3flash slot-flash --slot1` (7.4 s, the first
time the fast writer wrote Slot 1, after 5 verified Slot 0 runs).

- **Fast slot flash.** Vendor requests 0xE4–0xE8 plus `fx3flash slot-flash`. Measured per slot
  image (~124–127 KB): erase 2.6 s, write 2.5 s, full readback 2.3 s, total 7.4–7.5 s. The old
  protocol took minutes. The writer has done 4 verified runs: 3× the old resident image, 1× the
  new build. Each run was committed and booted where intended.
- **Gate A.** Everything after the guard runs in `app_main` (noinline), so loop edits no longer
  move the entry's stack frame. The checker also compares initialized data and the entry symbol.
  The one transition was accepted under the exception
  (`docs/research/2026-12-01-gate-a-exception.md`) and then re-baselined from the Slot 0 boot.
- **Start/stop bad frames.** The cause was a bulk data-toggle mismatch at HS. The host resets its
  toggle on SET_INTERFACE, but the FX3 kept its own, so on every other start the host dropped the
  first 512 B packet, the one with the UVC header. A smaller cause: the tail of the frame in
  progress leaked into freshly armed buffers. The fix and its ordering are in spec §10.6.
  Modes 2 and 3 gave 0 bad frames in 30 runs; before, 15 of 40 runs had some.
- **Launch window and DMA heap.** The heap cap cannot work: 192 KB is needed and only 160 KB fits
  below 0x40068000. So a stream start instead invalidates a launch upload, and 0xE1 STALLs until a
  new 0xE0 upload.
- **Handover.** `jump_to_loader` turns off the GPIO block and stops WDT1 (the OS tick) before
  masking the VIC.
- **Checks done:**
  - Slot 0 boot: 10/10 runs clean, 45 s idle with no reset.
  - Slot 1 after promotion: cold replug → 0x08 / 99 03, streaming.
  - No host. The watchdog fix holds in Slot 1: SET_CONFIGURATION(0) for 70 s (scratch `unconf`
    tool) gave the same USB address and no re-enumeration, against a 30 s watchdog. On a charger
    the LED keeps up the 5 Hz red "waiting for USB" blink. Unconfigured there is never a green
    heartbeat, and the LED alone cannot show a reset reliably, so the USB test is the evidence.
- **Open (already present before this work):** mode 4 (752 wide) loses about one frame per 3 s
  mid-stream. Fixed in §10.

### Review minors (a215370c)

- `uvcflash` refuses custom firmware (version reg 0x62 = 0x99) instead of "succeeding" with no
  effect.
- The erase poll sleeps 1 ms between status reads (erase still 2.6 s), so the watchdog keeps being
  fed.
- The ctrl thread backs off when `CyU3PEventGet` fails.
- A failed WRITE data stage is STALLed.
- Flash READ is refused while streaming. Checked on hardware: data when idle, PIPE while
  streaming. This was also used to confirm which build was running.
- 0xE1 is refused while a flash session is open.

A no-host test on a **Slot 0** boot resets after about 30 s **by design**: the test build is fed
only once a host configured it, so it rolls back to Slot 1. Run the no-host test only on Slot 1.
On Slot 1: 70 s unconfigured, no reset.

## 10. Mode 4 Short Frames: EOF Gate Moved to Interrupt Context (2026-12-01)

**Symptom.** Mode 4 (752×480): 11 bad frames in 30 s, ~1 per 3 s. Every bad frame was short by
20–1684 bytes (4-byte multiples, at most about one 1504-byte row). Nothing was dropped (54.5–55 fps).
Modes 1, 5 and 6 were clean over 20 s each. Mode 1 at the same 115 fps request also runs with a
4-row vblank (128 µs) and at the same ~39 MB/s, so neither the short vblank nor bandwidth alone
explains it.

**Where the bytes go.** A checker that diffs each bad frame against the previous good one (scratch
`lc_where`) showed the frame start shifted: the head differs by 7–8 (noise ~1.9). Every DMA buffer
but the last was full. So capture started late, up to ~45 µs into the first row. The EOF gate
reopened after the 150 µs vblank.

**Cause (SDK 1.3.1 source).**
- `CyU3PGpifRegisterCallback` callbacks run on the PIB driver thread (priority 4, below the DMA
  thread at 2), dispatched from a message the GPIF ISR posts (`cyu3pib.c:196`). The SDK header
  itself puts that latency at up to ~100 µs and calls it unpredictable.
- `CyU3PDmaMultiChannelSetWrapUp` then waits forever for the channel mutex, which the app thread
  holds in `GetBuffer`/`CommitBuffer`. In mode 4 the last full buffer (remainder 1728 B) completes
  ~45 µs before FV falls, so that work overlaps the EOF.

**Fix.**
- `gpif_sm_isr` is registered with `CyU3PGpifRegisterSMIntrCallback`, so it runs in the GPIF ISR
  (`cyu3pib.c:754`).
- It sets the socket's wrap-up bit directly (`CyU3PDmaSocketSetWrapUp`: one status register RMW, no
  mutex), and gates and reopens with `CyU3PGpifControlSWInput` (one register bit).
- The thread callback is no longer registered, so the wrap-up cannot run twice.

**Measured (RAM-loaded build):**

| Run | Result |
|---|---|
| Mode 4, 60 s | 3297 frames, 54.9 fps, 0 bad |
| Modes 1–6, 15 s each | 0 bad |
| 120p at nominal interval | 231.3 fps, 0 bad |
| 752×120 at nominal interval | 214.4 fps, 0 bad |
| 30 start/stop runs, modes 2/3/4 | 0 bad in every run |

**Promotion (066eb00a…).** Written to Slot 0 with `slot-flash` and booted from it: every mode
clean, 30/30 start/stop runs clean, 45 s idle with no reset. A replug fell back to Slot 1 (the
guard had set Slot 0 to `'A'`, by design). Slot 0 was rewritten, booted, mode 4 checked (20 s,
0 bad), then the same bytes were written to Slot 1 with `slot-flash --slot1` (7.4 s). After a cold
replug: Slot 1 (`0x08`, 99 03), mode 4 30 s at 54.9 fps with 0 bad. `reference/resident_slot1.*`
and `reference/proven_slot0.*` now pin `066eb00a…`.

**Gate A.** The pre-guard code is unchanged. Two tool fixes were needed, each with tests:
- objdump labels some ThreadX branch targets after linker `__ARM_grp_.debug_frame$N` markers, and
  which marker it picks shifts when library objects drop out. Such labels are now re-resolved to the
  enclosing function.
- A reference function missing from the new link (`CyU3PGpifRegisterCallback`,
  `CyU3PDmaMultiChannelSetWrapUp`) counts only if pre-guard code outside that function names it.


## 11. USB 3 SuperSpeed (2026-12-01)

**Hardware.** The LMC1 has a USB 3.0 micro-B socket and the FX3 `CYUSB3014` has the SS PHY built
in. Stock v1.7.0 registers full SS descriptors (`bcdUSB 3.00` device descriptor at `0x1f880` of
the decrypted image, BOS, SS config with endpoint companions) but connects with
`CyU3PConnectState(1, 0)` at `0x40007f24`, so it always enumerates USB 2. Leap's old developer
docs mention "optional USB 3.0 modes" (~140 fps). The bundled cables are reportedly USB 2-wired.

**Result.** With `CyU3PConnectState(CyTrue, CyTrue)`, a true USB 3 cable and a USB 3 port, the
device links at 5000M (1024 B packets, burst 16). HBLANK drops to the sensor minimum and every
mode reaches the sensor's row-timing limit (vblank 4 rows):

| Mode | USB 2 | USB 3 (10 s runs, 0 bad) |
|---|---|---|
| 1 640×480 | 57.5 | 79.2 |
| 2 640×240 | 115 | 156.9 |
| 3 640×120 | 231 | 309.1 |
| 4 752×480 | 55 | 68.5 |
| 5 752×240 | 109 | 136.0 |
| 6 752×120 | 214 | 267.6 |

**Start-up stall (fixed).** Every SS stream start first lost ~1 s (all 16 host transfers timed
out) and then delivered one oversized bad frame. At SS, `CyU3PUsbSetEpNak(ep, CyTrue)` forces
NRDY and `SetEpNak(ep, CyFalse)` only clears the bit; no ERDY is sent (SDK `cyu3usb.c`). A host
that polled during the start cleanup waited for an ERDY until its transfers timed out.
`stream_ep_cleanup` now calls `CyU3PUsbSendErdy` after the un-NAK at SS. Measured from RAM:
30/30 starts across modes 2/3/4 with 0 bad frames and no timeouts, 60 s at 157.1 fps with 0 bad.

**USB 2 fallback.** Same build over a USB 2 cable: `bcdUSB 2.00`, 480M. At the nominal
intervals it streams like the USB 2 resident: 57.5 / 115.2 / 231.2 / 54.9 / 109.0 / 214.3 fps,
0 bad; 30/30 start/stop runs clean; mode 4 60 s at 54.9 fps, 0 bad. Asking for the USB 3
intervals over USB 2 is safe too (HBLANK still caps the data rate; vblank drops to 4 rows):
64.4 / 127.9 / 251.8 / 54.8 fps for modes 1–4, 0 bad.

**Long run (USB 3, from RAM).** Mode 2 for 600 s: 94307 frames, 157.2 fps, 0 bad. Mode 3 for
300 s: 92787 frames, 309.3 fps, 0 bad. 30/30 start/stop runs (modes 2/3/4 at their USB 3
intervals): 0 bad, 0 timeouts. 45 s idle: same USB address (no reset), then 156.7 fps, 0 bad.

**Promotion (197c74cb…).** Written to Slot 0 with `slot-flash` (3.5 s: erase 2.6, write 0.6,
verify 0.3, faster because the writer itself ran over USB 3) and booted at 5000M: all modes clean,
30/30 start/stop runs, 120 s at 157.2 fps, 45 s idle with no reset. Without a replug (still
booted from Slot 0, so Slot 1 was the inactive slot) the same bytes went to Slot 1 with
`slot-flash --slot1` (3.4 s). Cold replug: Slot 1 (`0x08`, 99 03) at 5000M, modes 1–4 at
79.2 / 156.9 / 309.0 / 68.5 fps, 0 bad. `reference/resident_slot1.*` and
`reference/proven_slot0.*` now pin `197c74cb…`.

## 12. V4L2 Stereo Source (2026-12-01)

Design: `docs/design/2026-12-01-v4l2-vision-tools-design.md`. All measurements from a RAM-loaded build.

**What changed.** Descriptors are generated (`tools/gen_usb_desc.py`): `GREY` at double width
(same bytes on the wire), continuous frame intervals from the measured 0-bad-frame maximum to
30 fps, `dwClockFrequency` 1 MHz, extension unit 6 with a read-only calibration (156 B) and
sensor-window (20 B) control. Footer v2 (48 B) adds a frame counter, a µs capture time and the
full exposure and gains (the stock-layout bytes only hold their low bits); the PTS carries the
same time.

**uvcvideo stops a stream with a clear-halt.** With a bulk endpoint and one alternate setting,
uvcvideo ends a stream with CLEAR_FEATURE(ENDPOINT_HALT) on 0x83, not SET_INTERFACE(0) (what
`leapcam` sends). The firmware ignored it and kept streaming; every following probe/commit failed
with `-71` until a reset, so every second V4L2 stream failed. Also on the resident `197c74cb`.
Fixed: `firmware/common/stream_ctl.h` treats both as a stop. 5/5 consecutive streams clean.

**Capture clock.** First stamped from the stream thread at the frame's first buffer: ±150 µs
steps (thread latency). Now the frame-end interrupt (`gpif_sm_isr`, after the gate reopens)
stamps frame N with the end of frame N−1. The FX3 has no free-running fine timer in reach, so the
time is the OS tick plus watchdog timer 1's counter (32.768 kHz, reloaded with 25 each tick by
the SDK). Raw counter logs (debug RAM builds, 3000–12000 frame ends) gave the sequence within one
32-count tick: −1, −2, −3, −4, then 25 held ~3 counts while the reload lands in the slow domain,
then 24 … 0. The tick is counted when the counter wraps past 0. Treating 0 as "start of tick" or
the wrapped reads as "end of tick" each gave ~1 ms errors on some frames. A read of −1 sometimes
comes before the tick is counted with neither the VIC raw bit nor the timer's own INTR1 flag set
(32 of 406 such reads); polling until the counter moves did not separate these cases. Result:

| Measure | USB 3 | USB 2 |
|---|---|---|
| Steps within ±61 µs of the period | 99.4–99.9% | 99.75–99.95% |
| One-tick (976.6 µs) early stamps | ~0.3% at 270–310 fps, 0 at 60 fps | a few in mode 2 |
| Device clock vs host | 5 ppm | 3 ppm |

**Intrinsics per mode.** Rectified views of a static scene compared against mode 1 (phase
correlation, both cameras): 752-wide modes and a row centre of 200 matched to ≤ 0.03 px with the
new model (focal and centre unchanged for 752, row centre in image coordinates). Binned modes were
1.6 px (2×) and 3.9 px (4×) off: binned rows sit 1.65 / 3.75 full-resolution rows lower than
`y = bin · y_binned`. With that measured offset every mode is within 0.16 px.
Left/right row offset (`estimate_row_offset`) −0.18 … −0.63 px in all modes.

**Results.**

| Check | USB 3 | USB 2 |
|---|---|---|
| `v4l2-ctl --list-formats-ext` | GREY, 79.2/157.2/309.3/68.6/136.1/267.8 fps max | 57.5/115.2/231.2/55.0/109.0/214.5 |
| 6 modes × (max, 60, 30 fps) | every frame, counter from 1, no gaps | same (mode 4 caps at 55) |
| Requested rate accuracy | ≤ 0.1% | ≤ 0.3% fast (whole sensor rows) |
| 1 s reader stall | one counter gap of 155 frames | gap of 113 |
| Live exposure via V4L2 | footer follows in 1 frame | same |
| XU calibration vs `leapcam -C` | equal, field by field | |
| `leapcam` start/stop (modes 2/3/4) | 30/30 clean | 30/30 clean |
| Long run, mode 2 max | 600 s, 94166 frames, 0 bad | 120 s, 115.3 fps, 0 bad |
| Bridge, mode 2 max | 157.2 fps, 30% of one core | |

OpenCV's default thread pool made the bridge take 87% of a core (spinning between frames; a bare
capture loop takes 1%). Single-threaded `remap` takes 1.8 ms per frame at 30%.

**Review fixes (before flashing).** A whole-branch review found the first frame's stamp late by a
whole vblank at lower rates (≈27 ms at 30 fps): the fallback stamp is now moved back by the
sensor's vblank plus the first buffer's rows (`SensorFrameLeadUs`); first steps measured within
41–71 µs of the period at 30/60/157 fps. Footer v2 grew to 48 B with the full exposure and both
gains (the stock-layout bytes wrap at 512 µs / 32). uvcvideo clamps a requested interval to the
descriptor maximum but not the minimum: a 1000 fps request was committed as 10000 and echoed back,
so `--get-parm` showed 1000 fps while the sensor ran at 157. The probe now commits
`max(request, link minimum)` (tables generated with the descriptors): 1000 fps reads back as
157.181. Re-run on the final build: all 6 modes × (max, 60, 30) complete with no counter gaps,
30/30 V4L2 start/stop cycles (modes 2/3/4), `leapcam -i 62500` 156.6 fps, 0 bad.

**Promotion (be49ba59…).** Written to Slot 0 with `slot-flash` (3.5 s) and booted from it: all 6
modes × (max, 60, 30 fps) complete with no counter gaps, calibration and geometry readable through
XU 6, a 1000 fps request committed as 157.181, 30/30 V4L2 start/stop cycles and 30/30 `leapcam`
runs (modes 2/3/4) clean, 120 s at 157.2 fps with 0 bad. Still booted from Slot 0, the same bytes
went to Slot 1 with `slot-flash --slot1` (3.4 s). Cold replug: Slot 1 (`0x08`, 99 03) at 5000M,
GREY on `/dev/video0`, calibration checksum OK, modes 1–6 at 79.24 / 157.19 / 309.30 / 68.62 /
136.11 / 267.83 fps, every frame, no gaps. `reference/resident_slot1.*` and
`reference/proven_slot0.*` now pin `be49ba59…`.

