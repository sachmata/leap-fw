"""The LMC1 (OpenLMC1 firmware) as a V4L2 stereo source.

`/dev/videoN` streams 8-bit grey frames of 2W x H: even columns are the left camera, odd columns
the right. Extension unit 6 holds the factory calibration (selector 1, 156 bytes) and the current
sensor window (selector 2, 20 bytes); this module reads both through `uvcvideo`
(UVCIOC_CTRL_QUERY), without libusb and without detaching the driver, and turns them into
per-camera intrinsics for the current mode.

    python -m lmc1.v4l2 --calib [--device /dev/videoN]

Geometry, calibration frame: the factory model is in mode 1 coordinates (640x480, sensor columns
57..696, rows centred on row_center 240). The 752-wide modes show 56 more columns on each side at
the same pixel pitch, so focal length and centre column stay put; vertical binning divides y.

Footer v2: the last 48 bytes of each frame (24 logical bytes, each written for both cameras)
carry the frame counter, capture time, exposure and gains; they overwrite the last 24 pixels of
each camera's bottom row (mask_footer hides them). See firmware/common/frame_meta.h.
"""
from __future__ import annotations

import argparse
import copy
import ctypes
import errno
import fcntl
import json
import os
import struct
import sys
from dataclasses import asdict, dataclass
from pathlib import Path

import cv2
import numpy as np

VENDOR_ID = "f182"
PRODUCT_ID = "0003"          # the camera (0b00 is the OpenLMC1 RAM loader)
XU_UNIT = 6
XU_SEL_CALIBRATION = 1
XU_SEL_GEOMETRY = 2
XU_CALIB_LEN = 156
XU_GEOM_LEN = 20
UVC_GET_CUR = 0x81
# _IOWR('u', 0x21, struct uvc_xu_control_query) on 64-bit Linux (struct size 16)
UVCIOC_CTRL_QUERY = 0xC0107521
FLIP_NORMAL = 0x30          # reg 0x0D flip bits for this board's normal orientation
# Binned rows sit this many full-resolution rows lower than y_full = bin * y assumes (sensor
# binning with this board's flipped readout). Measured 2026-12-01: rectified views of a static
# scene in modes 2/3/5/6 against mode 1, both cameras agree to 0.05 rows.
BIN_ROW_OFFSET = {1: 0.0, 2: 1.65, 4: 3.75}
FOOTER_V2_LEN = 48
FOOTER_MAGIC = 0x5A
FOOTER_VERSION = 2


class DeviceError(RuntimeError):
    """The LMC1 video node or its controls are not usable; the message says what to do."""


# --- calibration ------------------------------------------------------------------------------
def _f32(blob: bytes, off: int, n: int = 1):
    vals = struct.unpack_from(f"<{n}f", blob, off)
    return [float(v) for v in vals] if n > 1 else float(vals[0])


def parse_calibration(blob: bytes) -> dict:
    """156-byte calibration block (reg 0x64..0xFF) -> the dict `leapcam -C` prints."""
    if len(blob) != XU_CALIB_LEN:
        raise ValueError(f"calibration block must be {XU_CALIB_LEN} bytes, got {len(blob)}")
    total = sum(struct.unpack_from("<38I", blob, 0)) & 0xFFFFFFFF
    out = {
        "magic": blob[0:2].decode("latin-1"),
        "version": blob[2],
        "checksum_ok": total == struct.unpack_from("<I", blob, 152)[0],
        "baseline_mm": _f32(blob, 0x08),
    }
    for i, side in enumerate(("left", "right")):
        o = 0x10 + i * 0x44
        out[side] = {
            "focal_px": _f32(blob, o), "cx_off": _f32(blob, o + 4), "cy_off": _f32(blob, o + 8),
            "p": _f32(blob, o + 0x0c, 2), "k": _f32(blob, o + 0x14, 6),
            "fov_deg": _f32(blob, o + 0x2c), "rot": _f32(blob, o + 0x38, 3),
        }
    return out


_SYNTHETIC_SIDE = {
    "focal_px": 134.0, "cx_off": 0.0, "cy_off": 0.0,
    "p": [0.0, 0.0], "k": [0.0, 0.0, 0.0, 0.0, 0.0, 0.0],
    "fov_deg": 135.0, "rot": [0.0, 0.0, 0.0],
}

# Zero-distortion calibration (the parse_calibration dict) for synthetic runs and tests.
SYNTHETIC_CALIB = {
    "magic": "CA",
    "version": 1,
    "checksum_ok": True,
    "baseline_mm": 40.0,
    "left": copy.deepcopy(_SYNTHETIC_SIDE),
    "right": copy.deepcopy(_SYNTHETIC_SIDE),
}


# --- geometry ---------------------------------------------------------------------------------
@dataclass(frozen=True)
class Geometry:
    """Sensor readout window of the current stream (XU 6 selector 2)."""
    version: int
    col_start: int
    row_start: int
    win_w: int
    win_h: int
    bin: int
    out_w: int
    out_h: int
    flip_bits: int
    row_center: int


def parse_geometry(blob: bytes) -> Geometry:
    if len(blob) != XU_GEOM_LEN:
        raise ValueError(f"geometry block must be {XU_GEOM_LEN} bytes, got {len(blob)}")
    geom = Geometry(*struct.unpack("<10H", blob))
    if geom.version != 1:
        raise ValueError(f"geometry version {geom.version} is not supported (expected 1); "
                         "update lmc1/v4l2.py")
    return geom


def default_geometry(w: int, h: int) -> Geometry:
    """Window for mode w x h at the default row centre and orientation (no XU needed)."""
    return Geometry(1, (752 - w) // 2 + 1, 4, w, 480, max(1, 480 // h), w, h, FLIP_NORMAL, 240)


def camera_intrinsics(calib: dict, geom: Geometry, side: str, force: bool = False):
    """(K, dist, R) of one camera for the stream described by geom.

    dist is OpenCV's rational model (k1, k2, p1, p2, k3, k4, k5, k6); R the rectifying rotation.
    """
    if geom.flip_bits != FLIP_NORMAL:
        raise ValueError("flipped sensor readout is not supported (PU contrast sel 1 is set)")
    if not calib.get("checksum_ok") and not force:
        raise ValueError("calibration checksum is not OK; pass force=True to use it anyway")
    c = calib[side]
    f = c["focal_px"]
    fx, fy = f, f / geom.bin
    cx = geom.out_w / 2 + c["cx_off"]
    # factory principal row is 240 + cy_off in mode 1; the window's top image row is
    # row_center - win_h/2 in those coordinates (row_center counts in image direction)
    cy = ((240 + c["cy_off"]) - (geom.row_center - geom.win_h / 2)
          - BIN_ROW_OFFSET.get(geom.bin, 0.0)) / geom.bin
    K = np.array([[fx, 0.0, cx], [0.0, fy, cy], [0.0, 0.0, 1.0]], dtype=np.float64)
    k, p = c["k"], c["p"]
    dist = np.array([k[0], k[1], p[0], p[1], k[2], k[3], k[4], k[5]], dtype=np.float64)
    R, _ = cv2.Rodrigues(np.array(c["rot"], dtype=np.float64))
    return K, dist, R


# --- frames -----------------------------------------------------------------------------------
def split_frame(raw: np.ndarray, geom: Geometry):
    """2W x H grey frame -> (left, right) views (no copy)."""
    if raw.shape != (geom.out_h, 2 * geom.out_w):
        raise ValueError(f"expected frame {geom.out_h}x{2 * geom.out_w}, got {raw.shape}")
    return raw[:, 0::2], raw[:, 1::2]


@dataclass(frozen=True)
class Footer:
    """Per-frame footer v2 (firmware/common/frame_meta.h). t_us is the end of the previous frame,
    where this frame's vblank and exposure start."""
    row_center: int
    exposure_us: int
    gain: int
    digital_gain: int
    bin_shift: int
    led_on: int
    counter: int
    t_us: int


def _tail(raw) -> bytes:
    if isinstance(raw, (bytes, bytearray, memoryview)):
        return bytes(raw[-FOOTER_V2_LEN:])
    return bytes(np.asarray(raw, dtype=np.uint8).reshape(-1)[-FOOTER_V2_LEN:])


def parse_footer(raw) -> Footer | None:
    """Footer v2 from a whole frame (bytes or array); None if the firmware wrote none."""
    tail = _tail(raw)
    if len(tail) < FOOTER_V2_LEN:
        return None
    r = tail[0::2]
    # every footer byte is written for both cameras: pixels that happen to read 0x5A, 2 at the
    # magic/version positions (firmware without footer v2) do not pass this
    if r != tail[1::2] or r[6] != FOOTER_MAGIC or r[7] != FOOTER_VERSION:
        return None
    return Footer(row_center=r[0] * 2,
                  exposure_us=struct.unpack_from("<H", r, 16)[0],
                  gain=r[18],
                  digital_gain=r[19],
                  bin_shift=(r[5] >> 6) & 3,
                  led_on=(r[3] >> 4) & 1,
                  counter=struct.unpack_from("<I", r, 8)[0],
                  t_us=struct.unpack_from("<I", r, 12)[0])


def mask_footer(raw: np.ndarray) -> np.ndarray:
    """Copy of a 2W x H frame with the footer pixels (last 24 of each camera's bottom row)
    replaced by the row above."""
    out = np.array(raw, dtype=np.uint8, copy=True)
    out[-1, -FOOTER_V2_LEN:] = out[-2, -FOOTER_V2_LEN:]
    return out


# --- device access ----------------------------------------------------------------------------
def find_device(sysfs_root: str | os.PathLike = "/sys") -> str:
    """/dev/videoN of the LMC1's capture node (not the metadata node)."""
    root = Path(sysfs_root)
    for node in sorted((root / "class/video4linux").glob("video*"),
                       key=lambda p: int(p.name[5:]) if p.name[5:].isdigit() else 1 << 30):
        try:
            usb_dev = (node / "device").resolve().parent
            vendor = (usb_dev / "idVendor").read_text().strip()
            product = (usb_dev / "idProduct").read_text().strip()
            index = (node / "index").read_text().strip()
        except OSError:
            continue
        if (vendor, product) == (VENDOR_ID, PRODUCT_ID) and index == "0":
            return f"/dev/{node.name}"
    def is_lmc1(d: Path) -> bool:
        try:
            return ((d / "idVendor").read_text().strip(),
                    (d / "idProduct").read_text().strip()) == (VENDOR_ID, PRODUCT_ID)
        except OSError:
            return False
    present = any(is_lmc1(d) for d in (root / "bus/usb/devices").glob("*"))
    if present:
        raise DeviceError("LMC1 found but no video node; replug the device "
                          "(a libusb tool such as leapcam detached uvcvideo)")
    raise DeviceError("LMC1 not found (f182:0003); is it plugged in?")


def read_xu(dev: str, selector: int, length: int) -> bytes:
    """GET_CUR of an extension unit 6 control through uvcvideo."""
    buf = ctypes.create_string_buffer(length)
    query = bytearray(struct.pack("<BBBxH2xQ", XU_UNIT, selector, UVC_GET_CUR, length,
                                  ctypes.addressof(buf)))
    try:
        fd = os.open(dev, os.O_RDWR)
    except OSError as e:
        raise DeviceError(f"cannot open {dev}: {e.strerror}") from e
    try:
        fcntl.ioctl(fd, UVCIOC_CTRL_QUERY, query)
    except OSError as e:
        if e.errno in (errno.ENOENT, errno.EINVAL):     # uvcvideo: no such unit/selector
            raise DeviceError("firmware has no calibration control (needs OpenLMC1 with XU 6); "
                              f"update the resident firmware ({e.strerror})") from e
        raise DeviceError(f"extension unit query on {dev} failed: {e.strerror}") from e
    finally:
        os.close(fd)
    return buf.raw


VIDIOC_G_PARM = 0xC0CC5615       # _IOWR('V', 21, struct v4l2_streamparm), 204 bytes


def read_frame_interval(dev: str) -> int | None:
    """Frame interval (100 ns) the driver has set, VIDIOC_G_PARM; None if it reports none."""
    parm = bytearray(204)
    struct.pack_into("<I", parm, 0, 1)                       # V4L2_BUF_TYPE_VIDEO_CAPTURE
    fd = os.open(dev, os.O_RDWR)
    try:
        fcntl.ioctl(fd, VIDIOC_G_PARM, parm)
    finally:
        os.close(fd)
    num, den = struct.unpack_from("<II", parm, 12)           # capture.timeperframe
    return round(num * 1e7 / den) if num and den else None


def read_calibration(dev: str) -> dict:
    return parse_calibration(read_xu(dev, XU_SEL_CALIBRATION, XU_CALIB_LEN))


def read_geometry(dev: str) -> Geometry:
    """Window of the stream the firmware last committed (read it after streaming starts)."""
    return parse_geometry(read_xu(dev, XU_SEL_GEOMETRY, XU_GEOM_LEN))


MODES = {1: (640, 480), 2: (640, 240), 3: (640, 120), 4: (752, 480), 5: (752, 240), 6: (752, 120)}


def open_capture(dev: str, mode: int = 2, interval_100ns: int | None = None) -> cv2.VideoCapture:
    """OpenCV capture of `dev` in `mode` (frames are 2W x H uint8), at `interval_100ns` or the
    fastest rate the link allows."""
    w, h = MODES[mode]
    cap = cv2.VideoCapture(dev, cv2.CAP_V4L2)
    if not cap.isOpened():
        raise DeviceError(f"cannot open {dev} with OpenCV/V4L2")
    cap.set(cv2.CAP_PROP_FOURCC, cv2.VideoWriter_fourcc(*"GREY"))
    cap.set(cv2.CAP_PROP_FRAME_WIDTH, 2 * w)
    cap.set(cv2.CAP_PROP_FRAME_HEIGHT, h)
    cap.set(cv2.CAP_PROP_CONVERT_RGB, 0)
    # no interval: ask for more than any mode delivers; uvcvideo clamps to the link maximum
    # (otherwise it keeps whatever rate the previous client set)
    cap.set(cv2.CAP_PROP_FPS, 1e7 / interval_100ns if interval_100ns else 1000.0)
    return cap


def intrinsics_dict(calib: dict, geom: Geometry, force: bool = False) -> dict:
    out = {}
    for side in ("left", "right"):
        K, dist, R = camera_intrinsics(calib, geom, side, force)
        out[side] = {"K": K.tolist(), "dist": dist.tolist(), "R": R.tolist()}
    return out


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="python -m lmc1.v4l2", description=__doc__.split("\n")[0])
    ap.add_argument("--calib", action="store_true", help="print calibration, geometry, intrinsics as JSON")
    ap.add_argument("--device", help="video node (default: find the LMC1)")
    ap.add_argument("--force", action="store_true", help="use a calibration with a bad checksum")
    args = ap.parse_args(argv)
    if not args.calib:
        ap.print_help()
        return 2
    try:
        dev = args.device or find_device()
        calib = read_calibration(dev)
        geom = read_geometry(dev)
        intr = intrinsics_dict(calib, geom, args.force)
    except (DeviceError, ValueError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    json.dump({"device": dev, "calibration": calib, "geometry": asdict(geom), "intrinsics": intr},
              sys.stdout, indent=2)
    print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
