import errno
import os
import struct

import numpy as np
import pytest

from lmc1 import v4l2 as m
from lmc1.v4l2 import (DeviceError, Footer, Geometry, camera_intrinsics, default_geometry,
                                find_device, mask_footer, parse_calibration, parse_footer,
                                parse_geometry, read_xu, split_frame)

LEFT = dict(focal_px=134.035, cx_off=1.5, cy_off=-2.25, p=[0.001, -0.002],
            k=[0.1, -0.02, 0.003, 0.2, -0.01, 0.002], fov_deg=135.0, rot=[0.01, -0.02, 0.003])
RIGHT = dict(focal_px=134.07, cx_off=-0.75, cy_off=3.0, p=[0.0, 0.001],
             k=[0.11, -0.021, 0.0031, 0.21, -0.011, 0.0021], fov_deg=134.0, rot=[-0.01, 0.02, -0.004])


def pack_calibration(left=LEFT, right=RIGHT, baseline=40.0, good_sum=True) -> bytes:
    b = bytearray(156)
    b[0:3] = b"CA\x01"
    struct.pack_into("<f", b, 0x08, baseline)
    for i, c in enumerate((left, right)):
        o = 0x10 + i * 0x44
        struct.pack_into("<3f", b, o, c["focal_px"], c["cx_off"], c["cy_off"])
        struct.pack_into("<2f", b, o + 0x0c, *c["p"])
        struct.pack_into("<6f", b, o + 0x14, *c["k"])
        struct.pack_into("<f", b, o + 0x2c, c["fov_deg"])
        struct.pack_into("<3f", b, o + 0x38, *c["rot"])
    s = sum(struct.unpack_from("<38I", b, 0)) & 0xFFFFFFFF
    struct.pack_into("<I", b, 152, s if good_sum else s ^ 1)
    return bytes(b)


def geom(**kw):
    g = default_geometry(640, 480)
    return Geometry(**{**g.__dict__, **kw})


def test_parse_calibration_roundtrip():
    c = parse_calibration(pack_calibration())
    assert c["magic"] == "CA" and c["version"] == 1 and c["checksum_ok"] is True
    assert c["baseline_mm"] == pytest.approx(40.0)
    for side, ref in (("left", LEFT), ("right", RIGHT)):
        for key, val in ref.items():
            assert c[side][key] == pytest.approx(val, rel=1e-6), (side, key)
    blob = bytearray(pack_calibration())
    blob[0x20] ^= 0x40
    assert parse_calibration(bytes(blob))["checksum_ok"] is False


def test_parse_geometry_matches_firmware_layout():
    # tests/c/test_uvc_xu.c packs mode 2 to these bytes
    blob = bytes([1, 0, 57, 0, 4, 0, 0x80, 2, 0xe0, 1, 2, 0, 0x80, 2, 0xf0, 0, 0x30, 0, 0xf0, 0])
    assert parse_geometry(blob) == Geometry(1, 57, 4, 640, 480, 2, 640, 240, 0x30, 240)
    assert default_geometry(640, 240) == parse_geometry(blob)
    assert default_geometry(752, 480) == Geometry(1, 1, 4, 752, 480, 1, 752, 480, 0x30, 240)


def test_intrinsics_mode1_matches_reference():
    calib = parse_calibration(pack_calibration())
    K, dist, R = camera_intrinsics(calib, default_geometry(640, 480), "left")
    np.testing.assert_allclose(K, [[LEFT["focal_px"], 0, 320 + LEFT["cx_off"]],
                                   [0, LEFT["focal_px"], 240 + LEFT["cy_off"]], [0, 0, 1]], rtol=1e-6)
    k, p = LEFT["k"], LEFT["p"]
    np.testing.assert_allclose(dist, [k[0], k[1], p[0], p[1], k[2], k[3], k[4], k[5]], rtol=1e-6)
    assert R.shape == (3, 3) and np.allclose(R @ R.T, np.eye(3), atol=1e-6)


def test_intrinsics_752_keeps_focal_and_centre():
    calib = parse_calibration(pack_calibration())
    f, cxo, cyo = RIGHT["focal_px"], RIGHT["cx_off"], RIGHT["cy_off"]
    K, _, _ = camera_intrinsics(calib, default_geometry(752, 480), "right")
    assert K[0, 0] == pytest.approx(f) and K[1, 1] == pytest.approx(f)
    assert K[0, 2] == pytest.approx(376 + cxo) and K[1, 2] == pytest.approx(240 + cyo)
    K, _, _ = camera_intrinsics(calib, default_geometry(640, 240), "right")
    assert K[1, 1] == pytest.approx(f / 2) and K[1, 2] == pytest.approx((240 + cyo - 1.65) / 2)
    K, _, _ = camera_intrinsics(calib, default_geometry(752, 120), "right")
    assert K[0, 0] == pytest.approx(f) and K[1, 1] == pytest.approx(f / 4)
    K, _, _ = camera_intrinsics(calib, geom(row_center=200, row_start=44), "right")
    assert K[1, 2] == pytest.approx(280 + cyo)
    # bin shift 1: 240 rows read around the centre, no binning
    K, _, _ = camera_intrinsics(calib, geom(win_h=240, row_start=124, out_h=240), "right")
    assert K[1, 1] == pytest.approx(f) and K[1, 2] == pytest.approx(120 + cyo)


def test_intrinsics_refuse_flip():
    calib = parse_calibration(pack_calibration())
    with pytest.raises(ValueError, match="flipped sensor readout is not supported"):
        camera_intrinsics(calib, geom(flip_bits=0x00), "left")


def test_intrinsics_refuse_bad_checksum_unless_forced():
    calib = parse_calibration(pack_calibration(good_sum=False))
    with pytest.raises(ValueError, match="checksum"):
        camera_intrinsics(calib, default_geometry(640, 480), "left")
    K, _, _ = camera_intrinsics(calib, default_geometry(640, 480), "left", force=True)
    assert K[0, 0] == pytest.approx(LEFT["focal_px"])


def test_split_frame():
    raw = np.zeros((240, 1280), np.uint8)
    raw[:, 0::2] = 10
    raw[:, 1::2] = 20
    left, right = split_frame(raw, default_geometry(640, 240))
    assert left.shape == right.shape == (240, 640)
    assert (left == 10).all() and (right == 20).all()
    with pytest.raises(ValueError):
        split_frame(raw[:, :1200], default_geometry(640, 240))


def _frame_with_footer(logical: bytes, size=1280 * 240) -> bytes:
    raw = bytearray(size)
    tail = bytes(b for x in logical for b in (x, x))
    raw[-len(tail):] = tail
    return bytes(raw)


# same vector as tests/c/test_frame_meta.c (footer_pack)
V2 = bytes([0x78, 0x01, 0x02, 0x19, 0x0c, 0x50, 0x5a, 0x02, 0x04, 0x03, 0x02, 0x01,
            0xd0, 0xc0, 0xb0, 0xa0, 0xdc, 0x05, 0x20, 0x04, 0, 0, 0, 0])


def test_parse_footer_v2():
    f = parse_footer(_frame_with_footer(V2))
    assert f == Footer(row_center=240, exposure_us=1500, gain=32, digital_gain=4, bin_shift=1,
                       led_on=1, counter=0x01020304, t_us=0xA0B0C0D0)
    assert parse_footer(np.frombuffer(_frame_with_footer(V2), np.uint8).reshape(240, 1280)) == f


def test_parse_footer_old_firmware_is_none():
    legacy = bytes([0x78, 0x01, 0x02, 0x19, 0x0c, 0x50])
    assert parse_footer(_frame_with_footer(legacy)) is None
    assert parse_footer(bytes(1280 * 240)) is None


def test_parse_footer_rejects_pixels_that_mimic_magic():
    """Old firmware: image pixels where r[6], r[7] would be can happen to read 0x5A, 2."""
    raw = bytearray(np.random.default_rng(1).integers(0, 256, 1280 * 240, dtype=np.uint8).tobytes())
    raw[-48 + 12] = 0x5A
    raw[-48 + 14] = 0x02
    assert parse_footer(bytes(raw)) is None


def test_mask_footer():
    raw = np.frombuffer(_frame_with_footer(V2), np.uint8).reshape(240, 1280).copy()
    raw[-1, :-48] = 7
    raw[-2, :] = 9
    out = mask_footer(raw)
    assert out is not raw and (out[-1, -48:] == 9).all() and (out[-1, :-48] == 7).all()
    assert (raw[-1, -48:] != 9).any()          # input untouched


def _fake_usb(root, with_video):
    usb = root / "bus/usb/devices/1-2"
    (usb / "1-2:1.0").mkdir(parents=True)
    (usb / "idVendor").write_text("f182\n")
    (usb / "idProduct").write_text("0003\n")
    v4l = root / "class/video4linux"
    v4l.mkdir(parents=True)
    if with_video:
        for n, idx in (("video3", "1"), ("video2", "0")):
            (v4l / n).mkdir()
            (v4l / n / "index").write_text(idx + "\n")
            os.symlink(usb / "1-2:1.0", v4l / n / "device")


def test_find_device(tmp_path):
    _fake_usb(tmp_path, with_video=True)
    assert find_device(sysfs_root=tmp_path) == "/dev/video2"


def test_find_device_no_video_node(tmp_path):
    _fake_usb(tmp_path, with_video=False)
    with pytest.raises(DeviceError, match="LMC1 found but no video node; replug the device"):
        find_device(sysfs_root=tmp_path)


def test_find_device_absent(tmp_path):
    (tmp_path / "bus/usb/devices").mkdir(parents=True)
    (tmp_path / "class/video4linux").mkdir(parents=True)
    with pytest.raises(DeviceError, match="LMC1 not found"):
        find_device(sysfs_root=tmp_path)


def test_read_xu_old_firmware_message(tmp_path, monkeypatch):
    node = tmp_path / "video0"
    node.write_bytes(b"")

    def fail(*a, **k):
        raise OSError(errno.EINVAL, "Invalid argument")

    monkeypatch.setattr(m.fcntl, "ioctl", fail)
    with pytest.raises(DeviceError, match="needs OpenLMC1 with XU 6"):
        read_xu(str(node), 1, 156)


def test_read_xu_builds_query(tmp_path, monkeypatch):
    node = tmp_path / "video0"
    node.write_bytes(b"")
    seen = {}

    def fake(fd, req, arg):
        seen["req"] = req
        unit, sel, query, size, ptr = struct.unpack("<BBBxH2xQ", bytes(arg))
        seen.update(unit=unit, sel=sel, query=query, size=size)
        import ctypes
        ctypes.memmove(ptr, b"\x07" * size, size)
        return 0

    monkeypatch.setattr(m.fcntl, "ioctl", fake)
    assert read_xu(str(node), 2, 20) == b"\x07" * 20
    assert seen == dict(req=0xC0107521, unit=6, sel=2, query=0x81, size=20)


def test_intrinsics_binned_row_offset():
    """Binned rows sit 1.65 (2x) / 3.75 (4x) full-res rows lower than y_full = bin * y assumes
    (measured 2026-12-01: rectified views of a static scene, binned vs mode 1)."""
    calib = parse_calibration(pack_calibration())
    cyo = LEFT["cy_off"]
    for (w, h), b, off in (((640, 240), 2, 1.65), ((752, 240), 2, 1.65),
                           ((640, 120), 4, 3.75), ((752, 120), 4, 3.75), ((640, 480), 1, 0.0)):
        K, _, _ = camera_intrinsics(calib, default_geometry(w, h), "left")
        assert K[1, 2] == pytest.approx((240 + cyo - off) / b), (w, h)


def test_open_capture_defaults_to_fastest(monkeypatch):
    import cv2
    sets = {}

    class Cap:
        def __init__(self, *a): pass
        def isOpened(self): return True
        def set(self, prop, val): sets[prop] = val; return True

    monkeypatch.setattr(m.cv2, "VideoCapture", Cap)
    m.open_capture("/dev/video0", 2)
    assert sets[cv2.CAP_PROP_FPS] >= 1000        # driver clamps to the link maximum
    m.open_capture("/dev/video0", 2, 166667)
    assert sets[cv2.CAP_PROP_FPS] == pytest.approx(60.0, abs=0.01)


def test_read_frame_interval(tmp_path, monkeypatch):
    node = tmp_path / "video0"
    node.write_bytes(b"")

    def fake(fd, req, arg):
        assert req == 0xC0CC5615 and len(arg) == 204          # VIDIOC_G_PARM
        assert struct.unpack_from("<I", arg, 0)[0] == 1          # V4L2_BUF_TYPE_VIDEO_CAPTURE
        struct.pack_into("<II", arg, 12, 63621, 10000000)        # timeperframe num/den
        return 0

    monkeypatch.setattr(m.fcntl, "ioctl", fake)
    assert m.read_frame_interval(str(node)) == 63621


def test_read_xu_other_errors_are_not_blamed_on_firmware(tmp_path, monkeypatch):
    node = tmp_path / "video0"
    node.write_bytes(b"")

    def fail(*a, **k):
        raise OSError(errno.EIO, "Input/output error")

    monkeypatch.setattr(m.fcntl, "ioctl", fail)
    with pytest.raises(DeviceError) as e:
        read_xu(str(node), 1, 156)
    assert "OpenLMC1" not in str(e.value) and "Input/output error" in str(e.value)


def test_read_xu_missing_control_names_firmware(tmp_path, monkeypatch):
    node = tmp_path / "video0"
    node.write_bytes(b"")

    def fail(*a, **k):
        raise OSError(errno.ENOENT, "No such file or directory")

    monkeypatch.setattr(m.fcntl, "ioctl", fail)
    with pytest.raises(DeviceError, match="needs OpenLMC1 with XU 6"):
        read_xu(str(node), 1, 156)


def test_parse_geometry_rejects_unknown_version():
    blob = bytes([2, 0, 57, 0, 4, 0, 0x80, 2, 0xe0, 1, 2, 0, 0x80, 2, 0xf0, 0, 0x30, 0, 0xf0, 0])
    with pytest.raises(ValueError, match="geometry version 2"):
        parse_geometry(blob)


def test_find_device_ignores_other_leap_products(tmp_path):
    _fake_usb(tmp_path, with_video=True)
    (tmp_path / "bus/usb/devices/1-2/idProduct").write_text("0b00\n")   # RAM loader
    with pytest.raises(DeviceError, match="LMC1 not found"):
        find_device(sysfs_root=tmp_path)
