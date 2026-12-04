# leap-fw

Reviving an original **Leap Motion Controller** (LM-010 / LMC1, USB `f182:0003`) on Linux with
**our own open-source FX3 firmware** (OpenLMC1) and an **open-source userspace driver**,
independent of Ultraleap's (now defunct) software stack. With OpenLMC1 the device is a plain V4L2
stereo camera that standard Linux software can open.

- **[BUILD.md](BUILD.md):** toolchain, FX3 SDK, building, tests and flashing.
- **`docs/research/`:** reverse-engineering and hardware bring-up notes.

## Hardware

- Two synchronized global-shutter near-IR cameras (Aptina/onsemi MT9V024, 752×480 max, `40.0 mm`
  baseline), 3 IR LEDs, a bi-color status LED.
- Cypress EZ-USB FX3 (`CYUSB3014`) behind a **USB 3.0 micro-B** socket, 4 MB SPI flash with two
  firmware slots.

## OpenLMC1 firmware

Our firmware replaces stock `CyPeripheral` 1.7.0 and runs from flash Slot 1 on every power-up
(version register `reg[0x62..0x63] = 99 03`). It keeps stock's UVC interface and controls (so
`leapcam` works with either), and adds:

- **USB 3 SuperSpeed.** The board wires its USB 3 socket to the FX3, but stock always connects as
  USB 2. With a USB 3 cable and port the device links at 5000M, and every mode runs at the
  sensor's own limit. With a USB 2 cable or port (including the bundled Leap cable) it falls back
  to USB 2 by itself.
- **Full frame rate, clean frames.** No SHA-1 handshake needed. No frame-rate decay across stream
  restarts (stock loses ~4–5 fps per restart until replugged). 0 bad frames in every mode,
  including at stream start and stop.
- **Fast, safe updates.** New builds are written over USB in seconds, to the inactive slot only,
  with a full read-back before the slot is marked bootable. A test build boots once and falls back
  to the previous firmware on any failure.
- **A V4L2 stereo source.** `/dev/videoN` streams 8-bit greyscale at any rate up to the link
  maximum, with the factory calibration, the sensor window and a per-frame counter and capture
  timestamp readable through the kernel driver (see [V4L2](#v4l2-vision-tools)).
- **RAM-only development.** The resident firmware can hand over to a RAM loader that runs test
  builds without writing flash (~4 s per iteration).

Frame rates (fps, steady state, 0 bad frames; USB 3 at the fastest interval each mode accepts):

| Mode (`-f`) | Size per camera | Stock (USB 2) | OpenLMC1, USB 2 | OpenLMC1, USB 3 |
|---|---|---|---|---|
| 1 | 640×480 | | 57.5 | **79.2** |
| 2 | 640×240 | 114.9 | 115.2 | **157.1** |
| 3 | 640×120 | 202.2 | 231.2 | **309.1** |
| 4 | 752×480 | | 54.9 | **68.5** |
| 5 | 752×240 | | 109.0 | **136.0** |
| 6 | 752×120 | | 214.3 | **267.6** |

USB 3 rates need a short enough frame interval (`-i`, in 100 ns units): `125000` for 480-row
modes, `62500` for 240, `31250` for 120. At the default interval (`86956`, 115 fps) you get 115 fps
on either link.

### Controls

Same as stock (UVC controls repurposed by Leap), all available while streaming:

| Control | Unit / selector | Values |
|---|---|---|
| Exposure | CT zoom (unit 2, `0x0b`) | µs |
| Analog gain | PU gain (unit 5, `0x04`) | 16–63 |
| Digital gain | PU brightness (unit 5, `0x02`) | 4–15 |
| HDR, 180° flip, LEDs 0/1/2, row centre, vertical bin shift | PU contrast (unit 5, `0x03`), `selector \| value << 6` | selectors 0–6 |
| IR LED strobe pattern | PU `0x0a` | 0 = steady; 1–15 = dark frame every N; 16–21 = alternating patterns |
| Companding | PU gamma (unit 5, `0x09`) | 0/1 |
| Device register window | PU `0x08` (address), `0x07` (value) | serial, fuse IDs, slot, version, calibration |

The last 48 bytes of every frame carry a footer: frame counter, capture timestamp, exposure, gains,
row centre, bin shift and LED strobe state (see [Frame footer](#frame-footer)).

### Status LED

| LED | Meaning |
|---|---|
| Red, fast blink (5 Hz) | Booted, waiting for a USB host |
| Green, short blink every 2 s | Enumerated, idle |
| Green, steady | Streaming |

### Safety

- **Two slots.** Slot 1 holds the resident firmware. Test builds go to Slot 0. The flash writer
  refuses Slot 1 unless asked (`--slot1`), and never touches sector 0 (bootloader + serial) or
  sector 15 (factory calibration).
- **Boot guard.** A build booted from Slot 0 clears its own bootable flag within ~5 ms and runs a
  30 s hardware watchdog. A hang, crash or failed enumeration, or any replug, brings back Slot 1.
  A build is promoted to Slot 1 only after it has booted and streamed from Slot 0.
- **Gate A.** Before any flash write, `tools/preguard_check.py` proves that the code which runs
  before the guard is identical to the last build that booted from Slot 0.

### Vendor requests

| Request | Purpose |
|---|---|
| `0xE0` / `0xE1` | Write a loader into the RAM window, then jump to it (`fx3flash launch`) |
| `0xE4`–`0xE7` | Fast slot flash: erase, write, read, commit (`fx3flash slot-flash`) |
| `0xE8` | Device reset |

## V4L2 (vision tools)

The kernel's `uvcvideo` driver binds to OpenLMC1 and creates `/dev/videoN` (plus a metadata node).
No libusb, no handshake, no detaching.

- **Format:** `GREY` (8-bit), each frame `2W × H`. Even columns are the left camera, odd columns the
  right: `left, right = frame[:, 0::2], frame[:, 1::2]`. Sizes 1280×480/240/120 and 1504×480/240/120.
- **Frame rate:** any interval from the link maximum (table above) down to 30 fps
  (`v4l2-ctl --set-parm=60`, OpenCV `CAP_PROP_FPS`). The sensor rounds the frame length to whole
  rows, so a requested rate comes out up to 0.3% fast (60 gives 60.02 on USB 3, 60.13 on USB 2).
  A request above the link maximum is committed as the maximum (`--get-parm` shows the real rate).
- **Calibration and geometry:** extension unit 6 (GUID `0bd602fb-3247-445c-8078-8b7a50454259`),
  read-only:

  | Selector | Bytes | Content |
  |---|---|---|
  | 1 | 156 | Factory calibration, `reg[0x64..0xFF]` (the block `leapcam -C` parses) |
  | 2 | 20 | Sensor window of the committed stream, 10 × LE `uint16`: version (1), column start, row start, window width, window height, vertical bin, output width, output height, flip bits (`0x30` = normal), row centre |

  Geometry describes the last committed stream: read it after streaming has started.
- **Helper:** `lmc1/v4l2.py` finds the node, reads both controls (`UVCIOC_CTRL_QUERY`),
  turns them into per-camera `K`, distortion (OpenCV rational) and rectifying `R` for the current
  mode, splits frames and parses the footer. The 752-wide modes keep focal length and centre (they
  show 56 more sensor columns per side); binned modes scale `fy` and carry a measured row offset.

```sh
.venv/bin/python -m lmc1.v4l2 --calib     # calibration, geometry, intrinsics as JSON
v4l2-ctl -d /dev/video0 --list-formats-ext
```

### Standard camera software

Any V4L2 tool that accepts `GREY` can open the node directly. Replace `/dev/video0` with the
node `v4l2-ctl --list-devices` shows for "Leap Motion Controller" (the first of its two).

Live view, left | right, no visible delay (tested on GNOME Wayland). The filter turns columns into
rows, de-interleaves them and turns back; `scale=iw:ih*2,setsar=1` restores the aspect of the
2×-binned 240-row mode. `-framerate 60` keeps the camera at about the screen refresh and
`-framedrop` drops late frames instead of queueing them:

```sh
ffplay -f v4l2 -input_format gray -video_size 1280x240 -framerate 60 -i /dev/video0 \
       -vf "transpose=clock,il=l=d,transpose=cclock,scale=iw:ih*2,setsar=1" \
       -fflags nobuffer -flags low_delay -framedrop
```

Without `-vf` you see the raw interleaved frame (a doubled image). Exposure and gain work live
(see [Controls](#controls); the UVC names are repurposed):

```sh
v4l2-ctl -d /dev/video0 -c zoom_absolute=1500 -c gain=32    # exposure µs, analog gain 16-63
```

Lossless recording:

```sh
ffmpeg -f v4l2 -input_format gray -video_size 1280x240 -framerate 115 -i /dev/video0 -c:v ffv1 leap.mkv
```

`mpv` shows the same view but lags: about 0.3 s through X11 (`--gpu-context=x11egl`) and up to
~1 s on native Wayland. Frames reach mpv's demuxer 13 ms after capture and pass its decoder and
filter in ~40 ms (measured headless), so the delay is in its display path, where frames queued at
start-up are never caught up. Use `ffplay` for live viewing:

```sh
mpv av://v4l2:/dev/video0 --demuxer-lavf-o=video_size=1280x240,input_format=gray,framerate=60 \
    --profile=low-latency --untimed --gpu-context=x11egl \
    --vf='lavfi=[transpose=clock,il=l=d,transpose=cclock,scale=iw:ih*2,setsar=1]'
```

Without `setsar=1`, mpv keeps the source's display aspect and stretches the result to 2560×480.
`ioctl(VIDIOC_QBUF): Bad file descriptor` lines on exit come from FFmpeg's V4L2 input closing while
a buffer is still held, and are harmless.

`qv4l2` shows all controls as sliders (untested here). Apps that expect colour or a
normal aspect (GNOME Snapshot, OBS, browsers) may refuse the double-width `GREY` stream: give them
the [rectified side-by-side](#rectified-side-by-side-experimental) loopback node instead. Only one
program can stream at a time.

### Frame footer

The last 48 bytes of each frame (the last 24 pixels of each camera's bottom row) hold 24 logical
bytes, each written twice (`r = frame[-48:][0::2]`; `lmc1_v4l2.parse_footer` checks both copies and
`mask_footer` hides the pixels):

| Bytes | Content |
|---|---|
| `r[0..5]` | Stock-layout footer: row centre / 2, LED strobe state, exposure and gain (low bits only), bin shift |
| `r[6]`, `r[7]` | `0x5A`, `2` (footer version) |
| `r[8..11]` | Frame counter, LE, 1 = first frame after stream start. A gap means the host lost frames. |
| `r[12..15]` | Capture time, LE, µs, wraps after ~71.6 min |
| `r[16..17]` | Exposure, LE, µs |
| `r[18]`, `r[19]` | Analog gain (16–63), digital gain (4–15) |
| `r[20..23]` | 0 (reserved) |

The UVC header's PTS carries the same capture time (`dwClockFrequency` = 1 MHz), so V4L2 clients
can also read it from the metadata node. The time is the end of the previous frame, where this
frame's vblank and exposure start, taken in the frame-end interrupt from the FX3's 32.768 kHz
always-on timer (30.5 µs steps, drift against the host < 10 ppm). Measured: 99.4–99.9% of steps are
within ±61 µs of the frame period. About 0.3% of stamps at 270–310 fps (fewer at lower rates)
come out one timer tick (976.6 µs) early. The first frame of a stream, and the first after an
overrun resync, have no frame end before them: they are stamped when their first data arrives,
moved back by the sensor's vblank and that buffer's rows, so only thread latency remains. Skipped
sensor frames show as a step of two or more periods.

### Rectified side-by-side (experimental)

`lmc1/bridge.py` rectifies both cameras into one shared-focal pinhole camera
(`lmc1/rectify.py`, 576 × 576 per eye) and writes 1152 × 576 `GREY` frames to a
v4l2loopback device, with the camera model as JSON. Measured: 157.2 fps sustained at 30% of one
core (single-threaded OpenCV, 1.8 ms per frame).

```sh
sudo modprobe v4l2loopback video_nr=42 card_label='LMC1 rectified' exclusive_caps=1
.venv/bin/python -m lmc1.bridge --out /dev/video42 &   # model: $XDG_RUNTIME_DIR/lmc1-bridge.json
ffplay -f v4l2 /dev/video42     # start it after the bridge prints its "mode 2 -> ..." line
```

With `exclusive_caps=1` the loopback node becomes a capture device only once the bridge has set
its format, so a viewer started earlier fails with "Not a video capture device".

### Known issue: no `/dev/videoN` after a libusb tool

`leapcam`, `uvcflash` and `fx3flash` detach `uvcvideo`. The kernel can then fail to re-probe
(`No streaming interface found for terminal 32771`), leaving no video node until the device
re-enumerates: replug it, or reload the firmware.

## Open driver: `leapcam`

Pure `libusb-1.0`, no Ultraleap code. Streams stereo IR frames, dumps the live factory stereo
calibration (`-C`), and accepts live controls on stdin (`-c`). With stock firmware it performs the
LMC1 SHA-1 handshake; OpenLMC1 needs none.

```sh
./leapcam/leapcam -C                     # factory stereo calibration as JSON
./leapcam/leapcam -f 2 -i 62500 -t 10    # 640x240 at 157 fps on USB 3 (115 on USB 2)
./leapcam/view.sh                        # live stereo IR viewer (ffplay)
```

Live control (`-c`): newline-terminated commands on stdin: `e <us>` exposure, `g <16..63>` gain,
`L <0|1>` LEDs. Acks go to stderr as `ctl: e 300`; bad lines as `ctl: ignored '...'`; failed USB
writes as `ctl: failed e 300: <error>`. `s` prints `stats: good N bad M payload errors K`. Closing
stdin stops leapcam cleanly; if stdin is closed before streaming starts, it exits without
streaming (`ctl: stdin closed before streaming`).

```sh
(printf 'e 300\n'; sleep 5) | ./leapcam/leapcam -s -c -t 0 | ...
```

## Layout

| Path | What |
|------|------|
| `firmware/custom/` | OpenLMC1 firmware (FX3 SDK 1.3.1). `reference/` pins the resident and Gate A builds. |
| `firmware/loader/` | RAM-only test loader (`f182:0b00`). |
| `firmware/common/` | Rules shared by firmware and host tools (flash policy, watchdog, launcher protocol), unit-tested on the host. |
| `firmware/stock/` | Checksums of the decrypted stock images (not distributed; see its README). |
| `tools/fx3flash.c` | RAM loading and the fast slot writer. |
| `tools/uvcflash.c` | Device status; flashing through stock firmware. |
| `tools/preguard_check.py`, `tools/fx3img.py` | Gate A, and FX3 image checks. |
| `leapcam/` | Open userspace driver and viewer. |
| `lmc1/` | Host Python package: `v4l2.py` (V4L2 source, calibration, per-mode intrinsics), `rectify.py` (rectified stereo camera), `bridge.py` (rectifying loopback bridge). Installable with `pip install -e .`. |
| `tests/` | pytest suite (firmware build checks, policy unit tests, tools, `lmc1`). |
| `tools/usbcap.py`, `tools/decode_ctrl.py`, `captures/` | usbmon capture and decoding, recordings. |

## License

The code and documentation in this repository are released under the [MIT License](LICENSE).
That covers only what is in this repository: the third-party components below keep their own
terms.

## Disclaimer

**Use at your own risk.** This is an independent, experimental hobby project. Flashing firmware
can leave a device unusable; the tools try to make that recoverable (A/B slots, read-back, boot
guard, watchdog), but nothing here is guaranteed. The software is provided "as is", without
warranty of any kind (see [LICENSE](LICENSE)). You are responsible for what you run on your
hardware and for complying with the laws and any agreements that apply to you.

**Not affiliated.** This project is not affiliated with, endorsed by or supported by Ultraleap
Ltd., Leap Motion, Inc., Cypress Semiconductor / Infineon Technologies, onsemi or any other
vendor. "Leap Motion", "Ultraleap", "EZ-USB" and "FX3" are trademarks of their respective owners
and are used here only to identify the hardware this project works with.

**Purpose: interoperability.** The original Leap Motion Controller (LM-010) has been discontinued,
and its vendor software no longer supports it on current Linux systems. The reverse engineering
documented here was done on a lawfully owned unit, solely to make the device work with
independently written, open software (firmware, driver and tools). It relies on the
interoperability provisions that many jurisdictions provide for this purpose (for example
Article 6 of EU Directive 2009/24/EC and 17 U.S.C. § 1201(f)). Laws differ between countries;
nothing here is legal advice.

**No vendor code or data is distributed.** This repository contains no Ultraleap, Leap Motion or
Cypress source code, firmware images, SDK files or per-unit device data:

- **Stock firmware** is not included. `firmware/stock/SHA256SUMS` only identifies the images the
  research notes refer to. `tools/decrypt_fw.py` is provided so owners can inspect or restore the
  firmware of their own device from the vendor's own recovery files; obtaining those files is up
  to you and subject to their terms.
- **The Cypress EZ-USB FX3 SDK** (compiler support, headers, libraries, `elf2img`) is required to
  build the firmware but is not included. Its official source is Infineon; BUILD.md describes the
  unofficial Linux packaging the pinned images were built with. Either way it is used under the
  SDK's own licence. BUILD.md describes the two build fixes it needs without reproducing SDK
  source.
  Built firmware images, including the pinned ones in `firmware/custom/reference/`, link the
  SDK's libraries, which are covered by that licence, not by the MIT License.
- **`firmware/custom/gpif_config.h`** holds configuration data for the GPIF II state machine
  described in Cypress application note AN75779. These are register tables, not Cypress source.
- **The Ultraleap tracking software** (`vendor/`, gitignored), used during the research only as
  a baseline for comparison and for the usbmon captures in `captures/`, is not included and
  remains under Ultraleap's terms.
