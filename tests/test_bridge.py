import json
import struct

import numpy as np
import pytest

from lmc1 import bridge as b
from lmc1.rectify import make_rect_camera
from lmc1.v4l2 import default_geometry
from lmc1.v4l2 import SYNTHETIC_CALIB

MODPROBE = ("sudo modprobe v4l2loopback video_nr=42 card_label='LMC1 rectified' "
            "exclusive_caps=1")


def test_process_output_shape_and_sides():
    geom = default_geometry(640, 240)
    bridge = b.Bridge(SYNTHETIC_CALIB, geom, make_rect_camera(SYNTHETIC_CALIB))
    raw = np.zeros((240, 1280), np.uint8)
    raw[:, 0::2] = 100
    raw[:, 1::2] = 200
    out = bridge.process(raw)
    assert out.shape == (576, 1152) and out.dtype == np.uint8
    assert out[288, 288] == 100 and out[288, 576 + 288] == 200
    assert bridge.process(raw.reshape(1, -1)).shape == (576, 1152)   # OpenCV's flat buffer


def test_model_json_fields():
    cam = make_rect_camera(SYNTHETIC_CALIB)
    d = b.model_json(cam, default_geometry(752, 240), 73472)
    assert d["f"] == pytest.approx(134.0) and (d["cx"], d["cy"]) == (288.0, 288.0)
    assert d["baseline_mm"] == 40.0 and (d["out_w"], d["out_h"]) == (1152, 576)
    assert d["eye_w"] == 576 and d["mode"] == 5 and d["frame_interval_100ns"] == 73472
    assert "midpoint" in d["coordinate_frame"]
    json.dumps(d)


def test_missing_loopback_message(tmp_path, capsys):
    rc = b.main(["--out", str(tmp_path / "video42")])
    assert rc == 2
    assert MODPROBE in capsys.readouterr().err


def test_loopback_format_struct():
    blob = b.v4l2_output_format(1152, 576)
    assert len(blob) == 208
    typ, w, h, fourcc, field, bpl, size = struct.unpack_from("<I4xIIIIII", blob)
    assert (typ, w, h, field, bpl, size) == (2, 1152, 576, 1, 1152, 1152 * 576)
    assert fourcc == int.from_bytes(b"GREY", "little")


def test_threads_default_is_one():
    """OpenCV's default pool spins between frames (98% of a core vs 26% single-threaded at
    157 fps, measured 2026-12-01); the bridge defaults to one thread."""
    assert b.parse_args(["--out", "/dev/video42"]).threads == 1
    assert b.parse_args(["--out", "/dev/video42", "--threads", "4"]).threads == 4


class FakeCap:
    def __init__(self, frames, fps=157.18):
        self.frames, self.fps = list(frames), fps

    def read(self):
        return (True, self.frames.pop(0)) if self.frames else (False, None)

    def get(self, prop):
        import cv2
        return self.fps if prop == cv2.CAP_PROP_FPS else 0.0


class FakeOut:
    def __init__(self):
        self.n = 0

    def write(self, frame):
        self.n += 1


def _bridge():
    return b.Bridge(SYNTHETIC_CALIB, default_geometry(640, 240), make_rect_camera(SYNTHETIC_CALIB))


def test_pump_keeps_no_stats_without_bench():
    raw = np.zeros((240, 1280), np.uint8)
    out = FakeOut()
    frames, stats = b.pump(FakeCap([raw] * 9), _bridge(), out, raw, seconds=0, record=False)
    assert frames == 10 and out.n == 10 and stats is None


def test_pump_records_stats_with_bench():
    raw = np.zeros((240, 1280), np.uint8)
    frames, stats = b.pump(FakeCap([raw] * 4), _bridge(), FakeOut(), raw, seconds=0, record=True)
    assert frames == 5 and len(stats.process) == 5


def test_first_frame_size_checked():
    geom = default_geometry(640, 240)
    b.check_frame(np.zeros((240, 1280), np.uint8), geom)
    b.check_frame(np.zeros((1, 240 * 1280), np.uint8), geom)
    with pytest.raises(b.DeviceError, match="expected 1280x240 GREY"):
        b.check_frame(np.zeros((240, 1280, 3), np.uint8), geom)
