"""Shared-focal rectified stereo camera of the LMC1 and triangulation.

Coordinate frame: metric mm, origin at the stereo midpoint, X along the baseline towards the
right camera, Y down the image rows, Z out of the sensor. Both views are rectified into one
pinhole camera (shared focal f, principal point (cx, cy)); the left camera sits at X = -B/2,
the right at X = +B/2. Used by lmc1.bridge and by downstream tracking code.
"""
from __future__ import annotations

from dataclasses import asdict, dataclass

import cv2
import numpy as np

from lmc1.v4l2 import Geometry, camera_intrinsics, default_geometry



@dataclass(frozen=True)
class RectCamera:
    out_w: int
    out_h: int
    f: float
    cx: float
    cy: float
    baseline_mm: float

    def to_dict(self) -> dict:
        return asdict(self)

    @classmethod
    def from_dict(cls, d: dict) -> "RectCamera":
        return cls(int(d["out_w"]), int(d["out_h"]), float(d["f"]), float(d["cx"]), float(d["cy"]),
                   float(d["baseline_mm"]))

    def K(self) -> np.ndarray:
        return np.array([[self.f, 0.0, self.cx], [0.0, self.f, self.cy], [0.0, 0.0, 1.0]])


def make_rect_camera(calib: dict, out_w: int = 576, out_h: int = 576, scale: float = 1.0) -> RectCamera:
    f = scale * (calib["left"]["focal_px"] + calib["right"]["focal_px"]) / 2
    return RectCamera(out_w, out_h, f, out_w / 2, out_h / 2, float(calib["baseline_mm"]))


def build_rect_maps(calib: dict, w: int, h: int, cam: RectCamera, geom: Geometry | None = None,
                    force: bool = False):
    """{"left": (map1, map2), "right": ...} from raw w x h views into `cam`.

    Source cameras come from lmc1.v4l2.camera_intrinsics (correct for every mode); geom
    defaults to the mode's default window. A calibration with a bad checksum is refused unless
    force is set.
    """
    geom = geom or default_geometry(w, h)
    maps = {}
    for side in ("left", "right"):
        K, dist, R = camera_intrinsics(calib, geom, side, force)
        maps[side] = cv2.initUndistortRectifyMap(K, dist, R, cam.K(), (cam.out_w, cam.out_h),
                                                 cv2.CV_16SC2)
    return maps


def rectify(left: np.ndarray, right: np.ndarray, maps) -> tuple[np.ndarray, np.ndarray]:
    return (cv2.remap(left, *maps["left"], cv2.INTER_LINEAR),
            cv2.remap(right, *maps["right"], cv2.INTER_LINEAR))


def triangulate(kp_l: np.ndarray, kp_r: np.ndarray, cam: RectCamera) -> np.ndarray:
    """(..., 2) rectified px in each view -> (..., 3) mm. Non-positive disparity -> NaN."""
    kp_l, kp_r = np.asarray(kp_l, float), np.asarray(kp_r, float)
    d = kp_l[..., 0] - kp_r[..., 0]
    with np.errstate(divide="ignore", invalid="ignore"):
        Z = np.where(d > 0, cam.f * cam.baseline_mm / d, np.nan)
    X = ((kp_l[..., 0] + kp_r[..., 0]) / 2 - cam.cx) * Z / cam.f
    Y = ((kp_l[..., 1] + kp_r[..., 1]) / 2 - cam.cy) * Z / cam.f
    return np.stack([X, Y, Z], axis=-1)


def project(points_mm: np.ndarray, cam: RectCamera, side: str) -> np.ndarray:
    """(..., 3) mm -> (..., 2) rectified px of the left or right camera."""
    p = np.asarray(points_mm, float)
    off = -cam.baseline_mm / 2 if side == "left" else cam.baseline_mm / 2
    u = cam.f * (p[..., 0] - off) / p[..., 2] + cam.cx
    v = cam.f * p[..., 1] / p[..., 2] + cam.cy
    return np.stack([u, v], axis=-1)

