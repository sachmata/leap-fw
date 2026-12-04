import copy

import numpy as np
import pytest

from lmc1.rectify import RectCamera, build_rect_maps, make_rect_camera, project, rectify, triangulate
from lmc1.v4l2 import MODES, SYNTHETIC_CALIB, camera_intrinsics, default_geometry


def json_copy(d):
    return copy.deepcopy(d)


def test_project_triangulate_roundtrip():
    cam = RectCamera(576, 576, 134.0, 288.0, 288.0, 40.0)
    pts = np.array([[0, 0, 200], [-80, 50, 120], [120, -90, 450]], float)
    back = triangulate(project(pts, cam, "left"), project(pts, cam, "right"), cam)
    np.testing.assert_allclose(back, pts, atol=1e-6)


def test_midpoint_origin_is_symmetric_and_disparity_gives_depth():
    cam = RectCamera(576, 576, 134.0, 288.0, 288.0, 40.0)
    l, r = project(np.array([0.0, 0, 268]), cam, "left"), project(np.array([0.0, 0, 268]), cam, "right")
    assert l[0] - cam.cx == pytest.approx(-(r[0] - cam.cx))
    assert l[0] - r[0] == pytest.approx(134.0 * 40.0 / 268)   # 20 px


def test_non_positive_disparity_is_nan():
    cam = RectCamera(576, 576, 134.0, 288.0, 288.0, 40.0)
    out = triangulate(np.array([[300.0, 200]]), np.array([[300.0, 200]]), cam)
    assert np.isnan(out).all()


def test_rect_camera_uses_one_shared_focal():
    calib = json_copy(SYNTHETIC_CALIB); calib["left"]["focal_px"] = 134.035; calib["right"]["focal_px"] = 134.07
    cam = make_rect_camera(calib)
    assert cam.f == pytest.approx((134.035 + 134.07) / 2)
    assert (cam.out_w, cam.out_h, cam.cx, cam.cy) == (576, 576, 288.0, 288.0)
    assert RectCamera.from_dict(cam.to_dict()) == cam


def _dot_image(w, h, u, v, sigma=1.5):
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float64)
    return np.clip(255 * np.exp(-((xx - u) ** 2 + (yy - v) ** 2) / (2 * sigma ** 2)), 0, 255).astype(np.uint8)


def _centroid(img, near, win=15):
    x0, y0 = int(round(near[0])), int(round(near[1]))
    sub = img[y0 - win:y0 + win + 1, x0 - win:x0 + win + 1].astype(np.float64)
    iy, ix = np.unravel_index(np.argmax(sub), sub.shape)
    cy, cx = y0 - win + iy, x0 - win + ix
    h = win // 2
    patch = img[cy - h:cy + h + 1, cx - h:cx + h + 1].astype(np.float64)
    yy, xx = np.mgrid[cy - h:cy + h + 1, cx - h:cx + h + 1]
    return np.array([(patch * xx).sum() / patch.sum(), (patch * yy).sum() / patch.sum()])


def _roundtrip(mode, point_mm=np.array([30.0, -20.0, 200.0])):
    calib = json_copy(SYNTHETIC_CALIB)
    w, h = MODES[mode]
    geom = default_geometry(w, h)
    cam = make_rect_camera(calib)
    maps = build_rect_maps(calib, w, h, cam)
    B = calib["baseline_mm"]
    views = {}
    for side, off in (("left", -B / 2), ("right", B / 2)):
        K, _, _ = camera_intrinsics(calib, geom, side)
        X, Y, Z = point_mm[0] - off, point_mm[1], point_mm[2]
        views[side] = _dot_image(w, h, K[0, 0] * X / Z + K[0, 2], K[1, 1] * Y / Z + K[1, 2])
    rl, rr = rectify(views["left"], views["right"], maps)
    kl = _centroid(rl, project(point_mm, cam, "left"))
    kr = _centroid(rr, project(point_mm, cam, "right"))
    return triangulate(kl, kr, cam)


@pytest.mark.parametrize("mode", [1, 2])
def test_rectified_point_roundtrips_through_raw_mode_frames(mode):
    np.testing.assert_allclose(_roundtrip(mode), [30.0, -20.0, 200.0], atol=0.5)


def test_rect_maps_752_mode():
    np.testing.assert_allclose(_roundtrip(4), [30.0, -20.0, 200.0], atol=0.5)


def test_rect_maps_refuse_bad_checksum_unless_forced():
    calib = json_copy(SYNTHETIC_CALIB); calib["checksum_ok"] = False
    cam = make_rect_camera(calib)
    with pytest.raises(ValueError, match="checksum"):
        build_rect_maps(calib, 640, 240, cam)
    build_rect_maps(calib, 640, 240, cam, force=True)
