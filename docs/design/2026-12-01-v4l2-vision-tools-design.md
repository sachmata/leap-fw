# LMC1 as a V4L2 Stereo Source for Vision Tools — Design

Date: 2026-12-01. Status: approved, implemented.

> **Note (2026-12-04):** the host code described here now lives in the `lmc1` package:
> `pipeline/lmc1_v4l2.py` is `lmc1/v4l2.py`, `pipeline/v4l2_bridge.py` is `lmc1/bridge.py`, and the
> rectified camera of `pipeline/geometry.py` is `lmc1/rectify.py`. The hand-tracking pipeline that
> consumes it moved to a separate project. The text below is kept as written.

## Intent

Make `/dev/videoN` (the kernel's `uvcvideo` driver) a clean, self-describing stereo source for
vision tools (OpenCV, ffmpeg, our own code), with the factory calibration readable through the same
device node. That is the user's actual future work. A host-side bridge that publishes a rectified
side-by-side picture to a virtual camera, for feeding another tracking tool, is an **experiment**
built on top.

## Current state (measured 2026-12-01, resident `197c74cb`)

- `uvcvideo` already binds and streams. After a clean enumeration it creates `/dev/video0` (and
  `/dev/video1`, metadata). `v4l2-ctl` captured 300 frames of 640×240 at 153 fps, all full size.
  The "no `/dev/videoN`" seen earlier was our libusb tools detaching and reattaching the driver
  (`No streaming interface found for terminal 32771` on re-probe), not the firmware.
- **Mislabelled format.** The single format is `YUY2` (16 bit/pixel, W×H). The bytes are the two
  cameras interleaved per pixel: byte 2n = left, 2n+1 = right. OpenCV converts YUYV to BGR by
  default and shows colour garbage.
- **One interval per frame size.** Each frame descriptor lists a single discrete interval (the
  maximum rate for that link speed), so a tool cannot ask for, say, 60 fps through V4L2. The
  firmware itself accepts any interval (it computes VBLANK from it).
- **Calibration** (156 bytes, flash sector 15, loaded into `g_reg[0x64..0xFF]` at boot) is only
  reachable one byte at a time through the PU sel 0x08/0x07 register window.
- **Extension unit 6** exists in the descriptors with an all-`0xFF` GUID and no controls.
- **Geometry bug** in `pipeline/stereo.py` and `leapcam/handtrack.py` `build_undistort_maps`: it
  scales focal length and principal-point offset by `w / 640`. The 752-wide modes are *not* scaled:
  they show 56 more sensor columns on each side at the same pixel pitch (sensor column start 1
  instead of 57), so the image centre is the same sensor column in both widths. Vertical binning
  (2×, 4×) does scale y. A non-default row centre (contrast sel 5) shifts the window vertically and
  is ignored today.

## Goals

1. `/dev/videoN` advertises the stream truthfully as 8-bit greyscale, so any V4L2 client gets the
   raw bytes without colour conversion.
2. A client can choose the frame rate through V4L2, up to the maximum the current link (USB 2 or
   USB 3) sustains with 0 bad frames.
3. The factory calibration, and the sensor window of the current stream, are readable through
   `/dev/videoN`, without libusb and without detaching `uvcvideo`.
4. A small Python helper turns those into per-camera intrinsics for the current mode (fixing the
   geometry bug) and splits frames into left/right.
5. Every frame carries a frame counter and a capture timestamp finer than 1 ms, readable through
   V4L2 and through our libusb tools, so recorders count drops exactly and filters get exact time
   steps.
6. Experiment: a bridge that writes rectified side-by-side frames to a v4l2loopback device and
   publishes the rectified camera model, with measured CPU cost.

## Non-goals

- Renaming or remapping the repurposed stock controls (exposure as "zoom", register window as
  "saturation"/"sharpness", LED pattern as "white balance"). `leapcam` depends on them; a clean
  control set is a later, separate step.
- Colour formats, MJPEG, or anything general webcam apps need beyond the experiment.
- Re-validating the distortion model against a target (see Risks).
- Windows/macOS.
- Switching the recorder (`pipeline/record.py`, which reads `leapcam -s` through libusb) to
  `/dev/videoN`. Its `FrameSource` protocol makes a V4L2 source a natural next step, together with
  live exposure/gain through V4L2 controls, but that belongs to the later vision-tools work.
- Updating the hand-tracking spec's §3 constraints that came from stock firmware (frame-rate decay
  over stream restarts, 115 fps ceiling). They no longer hold on our firmware; revisit them with
  that work.

## Anti-goals

- Breaking `leapcam` or any existing tool. The byte stream, the frame indices 1–6 and the probe
  layout stay exactly as they are.
- Any regression in frame rate or bad-frame count on either link speed.
- Touching pre-guard code (Gate A must pass) or flashing outside the usual user-gated sequence.

## Constraints

- Firmware changes go through the usual path: RAM test → Slot 0 test boot → promotion to Slot 1,
  every flash write on the user's explicit go-ahead. Never sector 0 or 15.
- Gate A (`tools/preguard_check.py` against `proven_slot0.elf`) must pass.
- All three configuration descriptors (FS, HS, SS) stay consistent; HS and SS differ only in link
  limits.
- The calibration block is read-only through the new path.

## Approaches considered

1. **Firmware relabel + calibration control + Python bridge (chosen).** Smallest firmware change
   that makes `/dev/videoN` correct for vision tools; the bridge reuses the existing OpenCV code.
   Risk: Python CPU cost at 157 fps, to be measured.
2. **Host only, no firmware change.** The bridge reads via libusb plus the register window. No
   flash writes, but `/dev/videoN` stays mislabelled and the bridge must detach `uvcvideo`, so
   vision tools and the bridge contend for the device. Works against the main goal.
3. **As 1, bridge in C.** Fastest, no Python, but considerably more code (remap, V4L2 capture,
   loopback output). Only if approach 1's measurement shows Python cannot keep up.

The user chose approach 1 and said the bridge is an experiment; the main work later is with
vision tools.

## Design

### Firmware (`firmware/custom/`)

**Format.** Replace the `YUY2` format descriptor with `Y800` (GUID
`{30303859-0000-0010-8000-00aa00389b71}`, `V4L2_PIX_FMT_GREY` in `uvcvideo`), `bBitsPerPixel = 8`.
Every frame descriptor's `wWidth` doubles (1280 or 1504), `wHeight` unchanged, so a frame is one
greyscale image `2W × H` whose even columns are the left camera and odd columns the right. Byte
count, `dwMaxVideoFrameBufferSize`, the probe's `dwMaxVideoFrameSize`, `bFormatIndex = 1` and frame
indices 1–6 are unchanged, so the bytes on the wire and `leapcam` are unaffected.

*Builder's call (and why not `Y8I`):* `Y8I` ("8-bit L/R interleaved", RealSense) describes the data
exactly, but OpenCV and ffmpeg support for it is spotty. `GREY` at double width is understood
everywhere, and splitting is one slice (`frame[:, 0::2]`, `frame[:, 1::2]`).

**Frame intervals.** Each frame descriptor offers a continuous interval range
(`bFrameIntervalType = 0`): minimum = the fastest interval that link sustains for that mode with
0 bad frames (measured; e.g. USB 3: 79/157/309/68/136/267 fps, USB 2: the current rates), maximum
333333 (30 fps, stock's probe bound), step 1. The firmware already turns any interval into VBLANK.
*Builder's call* whether to use a continuous range or a short discrete list (e.g. max, 120, 60, 30),
if `uvcvideo`/OpenCV handle one better; the requirement is that common rates up to the link
maximum can be selected.

**Extension unit 6 (calibration and geometry).** Give it a fixed, newly generated GUID and two
read-only controls (`GET_CUR`, `GET_LEN`, `GET_INFO`; `SET_CUR` stalls):

| Selector | Length | Content |
|---|---|---|
| 1 `CALIBRATION` | 156 B | `g_reg[0x64..0xFF]` verbatim (magic `'CA'`, version, baseline, per-camera model, checksum), same layout `leapcam -C` parses |
| 2 `GEOMETRY` | 16 B (builder may extend) | Current sensor window: column start, row start, window width, window height (before binning), vertical bin factor, output width/height per camera, flip flag; little-endian `uint16` |

The EP0 response buffer must hold 156 bytes (today `g_ep0_buf` is 64 B). The existing PU register
window stays.

**Frame counter and timestamp.** Today the payload header's PTS field holds `CyU3PGetTime()`
(1 ms ticks; `dwClockFrequency` = 1 kHz), the SCR field is flagged but zero, and there is no frame
counter. Losing frames had to be detected by comparing images.
- Add a 32-bit frame counter, incremented for every frame the firmware sends, reset at stream start.
  A gap in the counter means the host lost frames (e.g. a stalled reader). Sensor frames the
  firmware never captured (skipped during an overrun resync) don't reach it; they show up as a
  timestamp step of two or more frame periods instead.
- Add a capture timestamp taken when the frame's first DMA buffer arrives, from a free-running
  hardware counter, with `dwClockFrequency` and PTS changed to match. The 32 kHz always-on counter
  (~31 µs, used for timing measurements during bring-up) is the floor; *builder's call* whether a
  faster FX3 counter is usable. It must not disturb the watchdog.
- Both go into the per-frame footer, which is extended for them (the footer overwrites the last
  pixels of each camera's bottom row; its new length and layout are documented in the README and
  parsed by `lmc1_v4l2.py`). The PTS in the UVC header carries the same timestamp, so V4L2 clients
  that read the metadata node (`/dev/video1`) get it without touching pixels.
- The existing footer fields (row centre, exposure, gain, bin shift, LED strobe state) stay, so a
  recorder can log the exposure and gain actually applied to each frame.

### Host (`pipeline/`)

**`pipeline/lmc1_v4l2.py`** (new): find the LMC1 node by name/VID:PID; read both XU controls via
`UVCIOC_CTRL_QUERY` (`fcntl.ioctl`); parse the calibration (shared with the existing parser);
compute per-camera intrinsics for the current stream from calibration + geometry:
`fx = f`, `fy = f / bin`, `cx = W/2 + cx_off`, and `cy` from `cy_off`, the row start and the bin
factor (exact formula left to the builder, to be checked against the geometry of the 640 and 752
modes and a moved row centre); helpers to open the device with OpenCV (`CAP_V4L2`, `GREY`) and split
frames. Also a CLI: `python -m pipeline.lmc1_v4l2 --calib` prints the calibration and current
intrinsics as JSON.

**Details settled during review (builder's calls):**
- The 12-byte per-frame footer overwrites the last 6 pixels of each camera's bottom row. The helper
  documents it and can mask it.
- Flip / 180° rotate (PU contrast sel 1, board `hw_flags`) mirrors the image and moves the row
  start. The intrinsics mirror `cx`/`cy` when the flag is set (taken from the geometry control).
- The `cy` formula is checked on hardware with `estimate_row_offset` on rectified pairs across modes
  and with a moved row centre.
- USB 2 maxima use the measured 0-bad-frame rates (e.g. 55/109/214 fps for the 752 modes), not the
  descriptors' current 50/100/190.
- The probe's `GET_MIN`/`GET_MAX` keep stock's order: `leapcam` uses `GET_MAX(PROBE)` as its
  template.
- Gate A: `g_ep0_buf` is `.bss` and the UVC control handlers are post-guard, so a larger EP0
  buffer and new descriptors should not affect it. Gate A is still run.

**Geometry fix:** `pipeline/stereo.py` and `leapcam/handtrack.py` use the same corrected
intrinsics (one implementation, used by both).

**Experiment, `pipeline/v4l2_bridge.py`:** read `/dev/videoN` (GREY), rectify both cameras with
`cv2.remap` maps built once per mode, write side-by-side 8-bit grey to a v4l2loopback output node,
and write the rectified model to a JSON file next to it.

The consumer is our own hand-tracking pipeline (a separate project), so the bridge uses its
rectified camera, as fixed in that pipeline's Phase 2 plan (Task 1):
- one shared focal `f = mean(left.focal_px, right.focal_px) × 1.0` for both eyes, `576 × 576` per
  eye, principal point at the centre, so the output is `1152 × 576` GREY;
- coordinate frame: metric mm, origin at the stereo midpoint, X along the baseline towards the
  right camera, Y down the rows, Z out of the sensor;
- the JSON states `f`, `cx`, `cy`, `baseline_mm`, output size, source mode and frame interval.

*Builder's call:* that geometry is implemented once, as `pipeline/geometry.py` with the interface
the Phase 2 plan's Task 1 specifies (`make_rect_camera`, `build_rect_maps`, `rectify`), on top of
the corrected per-mode intrinsics from `lmc1_v4l2.py`. Phase 2 then reuses it instead of writing
its own. The output size and focal scale are bridge options with those defaults. Loading v4l2loopback (`sudo modprobe v4l2loopback ...`) is a documented manual step
for the user. Report measured CPU per frame and the sustained rate at 157 fps; whether to rewrite in
C is decided from that measurement, not now.

## Verification

- **Firmware tests:** descriptor tests (format GUID and bits per pixel, doubled widths, interval
  ranges, XU GUID and `bmControls`, identical byte counts) across FS/HS/SS configs; XU request
  handling (lengths, `GET_LEN`, stall on `SET_CUR`).
- **Frame metadata:** on hardware the counter has no gaps in clean runs and shows gaps when the
  reader stalls; timestamp deltas match the frame period to within the
  timer resolution; footer exposure/gain follow live control changes.
- **Host tests:** calibration parsing; footer parsing; intrinsics for all six modes and a moved row centre; frame
  splitting; the geometry fix (752 modes keep `f`, centre unchanged).
- **Hardware, each link speed (USB 3 and USB 2 cable):**
  - `v4l2-ctl --list-formats-ext` shows `GREY` with the doubled widths and selectable intervals.
  - `v4l2-ctl` and OpenCV capture every mode at max rate and at 60/30 fps with 0 bad frames.
  - XU calibration equals `leapcam -C` byte for byte; geometry matches the mode.
  - `leapcam` and our libusb tools still stream unchanged.
  - The usual start/stop runs and a long run (no regression).
- **Bridge:** the loopback node streams rectified side-by-side frames; measured CPU and rate
  reported.

## Risks and open points

- **Distortion model not validated.** The six radial coefficients fit OpenCV's rational model and
  that is what we use, but it has not been checked against a real target (straight lines or a
  checkerboard) with these 120° lenses. Rectification quality in the bridge depends on it.
- **`uvcvideo` re-probe after our libusb tools.** Running `leapcam` (or our test tools) detaches
  the kernel driver; reattaching can leave no `/dev/videoN` until the device re-enumerates. Document
  it; making the tools reattach cleanly is in scope only if cheap.
- **Continuous intervals** may be handled differently by `uvcvideo` and OpenCV; fallback is a
  discrete list.

## Left to the builder

The XU GUID value; the exact geometry struct layout (documented in the code and README); the
interval representation (see above); file and function names beyond those listed; how the bridge
finds the loopback node.
