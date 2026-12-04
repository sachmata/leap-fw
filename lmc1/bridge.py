"""Experimental: LMC1 -> rectified side-by-side stereo on a v4l2loopback node.

Reads /dev/videoN (GREY, 2W x H, L/R interleaved), rectifies both cameras into the shared-focal
camera of lmc1.rectify (default 576 x 576 per eye), and writes 1152 x 576 GREY frames
(left | right) to a v4l2loopback output device. The rectified camera model goes to a JSON file.

Load the loopback device first (manual step):

    sudo modprobe v4l2loopback video_nr=42 card_label='LMC1 rectified' exclusive_caps=1

    python -m lmc1.bridge --out /dev/video42 [--mode 2] [--interval 63621] [--bench 30]
"""
from __future__ import annotations

import argparse
import fcntl
import json
import os
import struct
import sys
import time
from dataclasses import dataclass

import cv2
import numpy as np

from lmc1.rectify import RectCamera, build_rect_maps, make_rect_camera, rectify
from lmc1.v4l2 import (MODES, DeviceError, Geometry, find_device, open_capture,
                                read_calibration, read_frame_interval, read_geometry,
                                split_frame)

MODPROBE_HINT = ("load v4l2loopback: sudo modprobe v4l2loopback video_nr=42 "
                 "card_label='LMC1 rectified' exclusive_caps=1")
V4L2_BUF_TYPE_VIDEO_OUTPUT = 2
V4L2_FIELD_NONE = 1
V4L2_PIX_FMT_GREY = int.from_bytes(b"GREY", "little")
VIDIOC_S_FMT = 0xC0D05605        # _IOWR('V', 5, struct v4l2_format), 208 bytes on 64-bit
COORDINATE_FRAME = ("metric mm, origin at the stereo midpoint, X along the baseline towards the "
                    "right camera, Y down the image rows, Z out of the sensor; left eye at "
                    "X = -B/2 occupies columns [0, eye_w), right eye at X = +B/2 columns "
                    "[eye_w, 2*eye_w); cx, cy are per-eye")


class Bridge:
    """Rectifies one raw frame into the side-by-side output (maps built once per mode)."""

    def __init__(self, calib: dict, geom: Geometry, cam: RectCamera, force: bool = False):
        self.geom, self.cam = geom, cam
        self.maps = build_rect_maps(calib, geom.out_w, geom.out_h, cam, geom, force)
        self.out = np.empty((cam.out_h, 2 * cam.out_w), np.uint8)

    def process(self, raw: np.ndarray) -> np.ndarray:
        raw = np.asarray(raw, np.uint8).reshape(self.geom.out_h, 2 * self.geom.out_w)
        left, right = split_frame(raw, self.geom)
        rl, rr = rectify(np.ascontiguousarray(left), np.ascontiguousarray(right), self.maps)
        self.out[:, :self.cam.out_w] = rl
        self.out[:, self.cam.out_w:] = rr
        return self.out


def model_json(cam: RectCamera, geom: Geometry, interval_100ns: int | None) -> dict:
    mode = next((m for m, wh in MODES.items() if wh == (geom.out_w, geom.out_h)), None)
    return {"f": cam.f, "cx": cam.cx, "cy": cam.cy, "baseline_mm": cam.baseline_mm,
            "out_w": 2 * cam.out_w, "out_h": cam.out_h, "eye_w": cam.out_w,
            "mode": mode, "frame_interval_100ns": interval_100ns,
            "coordinate_frame": COORDINATE_FRAME}


def v4l2_output_format(w: int, h: int) -> bytes:
    """struct v4l2_format for a GREY w x h video output."""
    pix = struct.pack("<I4x" + "I" * 12, V4L2_BUF_TYPE_VIDEO_OUTPUT, w, h, V4L2_PIX_FMT_GREY,
                      V4L2_FIELD_NONE, w, w * h, 0, 0, 0, 0, 0, 0)
    return pix + bytes(208 - len(pix))


class LoopbackWriter:
    def __init__(self, path: str, w: int, h: int):
        self.fd = os.open(path, os.O_RDWR)
        fcntl.ioctl(self.fd, VIDIOC_S_FMT, bytearray(v4l2_output_format(w, h)))

    def write(self, frame: np.ndarray) -> None:
        os.write(self.fd, memoryview(np.ascontiguousarray(frame)).cast("B"))

    def close(self) -> None:
        os.close(self.fd)


@dataclass
class Stats:
    capture: list
    process: list
    write: list

    def report(self, frames: int, wall: float, cpu: float) -> str:
        def ms(v):
            a = np.array(v) * 1e3
            return f"median {np.median(a):.2f} ms, p95 {np.percentile(a, 95):.2f} ms"
        return (f"frames {frames} in {wall:.1f} s = {frames / wall:.1f} fps; "
                f"CPU {100 * cpu / wall:.0f}% of one core\n"
                f"  capture {ms(self.capture)}\n  rectify {ms(self.process)}\n  write   {ms(self.write)}")


def parse_args(argv=None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(prog="python -m lmc1.bridge",
                                 description="LMC1 -> rectified side-by-side v4l2loopback (experimental)")
    ap.add_argument("--out", required=True, help="v4l2loopback node, e.g. /dev/video42")
    ap.add_argument("--device", help="LMC1 node (default: find it)")
    ap.add_argument("--mode", type=int, default=2, choices=sorted(MODES))
    ap.add_argument("--interval", type=int, help="frame interval, 100 ns (default: fastest)")
    ap.add_argument("--eye-size", type=int, default=576, help="output size per eye (default 576)")
    ap.add_argument("--scale", type=float, default=1.0, help="focal scale (default 1.0)")
    ap.add_argument("--model-json", default=os.path.join(os.environ.get("XDG_RUNTIME_DIR", "/tmp"),
                                                         "lmc1-bridge.json"))
    ap.add_argument("--bench", type=float, default=0.0, help="run N seconds and print timings")
    ap.add_argument("--force", action="store_true", help="use a calibration with a bad checksum")
    ap.add_argument("--threads", type=int, default=1,
                    help="OpenCV threads (default 1: the default pool spins a whole core)")
    return ap.parse_args(argv)


def check_frame(raw: np.ndarray, geom: Geometry) -> None:
    """The device must deliver 2W x H 8-bit frames (OpenCV may negotiate something else)."""
    if raw is None or raw.dtype != np.uint8 or raw.size != 2 * geom.out_w * geom.out_h:
        got = "nothing" if raw is None else f"{raw.shape} {raw.dtype}"
        raise DeviceError(f"device delivers {got}; expected {2 * geom.out_w}x{geom.out_h} GREY")


def pump(cap, bridge: Bridge, out, first_raw: np.ndarray, seconds: float, record: bool):
    """Rectify and write frames until `seconds` pass (0: until the capture stops).
    Returns (frames, Stats or None); timings are kept only when `record` (bench)."""
    stats = Stats([], [], []) if record else None
    frames, raw, t_start = 0, first_raw, time.monotonic()
    while True:
        t0 = time.perf_counter()
        if frames:
            ok, raw = cap.read()
            if not ok:
                break
        t1 = time.perf_counter()
        frame = bridge.process(raw)
        t2 = time.perf_counter()
        out.write(frame)
        t3 = time.perf_counter()
        frames += 1
        if stats:
            stats.capture.append(t1 - t0); stats.process.append(t2 - t1); stats.write.append(t3 - t2)
        if seconds and time.monotonic() - t_start >= seconds:
            break
    return frames, stats


def main(argv=None) -> int:
    args = parse_args(argv)
    cv2.setNumThreads(args.threads)

    if not os.path.exists(args.out):
        print(f"error: {args.out} does not exist; {MODPROBE_HINT}", file=sys.stderr)
        return 2
    try:
        dev = args.device or find_device()
        calib = read_calibration(dev)
        if not calib["checksum_ok"] and not args.force:
            raise DeviceError("calibration checksum is not OK; pass --force to use it anyway")
        cap = open_capture(dev, args.mode, args.interval)
        ok, raw = cap.read()
        if not ok:
            raise DeviceError(f"no frame from {dev}")
        geom = read_geometry(dev)           # valid now that the stream is committed
        if (geom.out_w, geom.out_h) != MODES[args.mode]:
            raise DeviceError(f"device streams {geom.out_w}x{geom.out_h}, asked for mode {args.mode}")
        check_frame(raw, geom)
        cam = make_rect_camera(calib, args.eye_size, args.eye_size, args.scale)
        bridge = Bridge(calib, geom, cam, force=args.force)
        out = LoopbackWriter(args.out, 2 * cam.out_w, cam.out_h)
    except (DeviceError, ValueError, OSError) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1

    with open(args.model_json, "w") as f:
        json.dump(model_json(cam, geom, read_frame_interval(dev)), f, indent=2)
    print(f"{dev} mode {args.mode} -> {args.out} ({2 * cam.out_w}x{cam.out_h} GREY); "
          f"model: {args.model_json}", file=sys.stderr)

    t_start, cpu_start = time.monotonic(), time.process_time()
    frames, stats, stopped = 0, None, False
    try:
        frames, stats = pump(cap, bridge, out, raw, args.bench, record=bool(args.bench))
        stopped = not args.bench or time.monotonic() - t_start < args.bench
    except KeyboardInterrupt:
        pass
    finally:
        out.close()
        cap.release()
    if stopped:
        print("error: capture stopped", file=sys.stderr)
        return 1
    wall, cpu = time.monotonic() - t_start, time.process_time() - cpu_start
    if stats and frames > 1:
        print(stats.report(frames, wall, cpu))
    return 0


if __name__ == "__main__":
    sys.exit(main())
