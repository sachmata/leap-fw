#!/usr/bin/env python3
"""Generate firmware/custom/usb_desc.c (USB/UVC descriptors of the OpenLMC1 firmware).

    python tools/gen_usb_desc.py > firmware/custom/usb_desc.c

The descriptors are built from a DescSpec, so the fields we change (format, frame intervals, clock,
extension unit) are named values and every length is computed. CURRENT is the stock-compatible
layout the firmware shipped with up to 197c74cb; V4L2 (the default output) is the vision-tools
layout (docs/design/2026-12-01-v4l2-vision-tools-design.md).
"""
from __future__ import annotations

import struct
import uuid
from dataclasses import dataclass, field, replace
from typing import Union

# --- fixed per-mode data -------------------------------------------------------------------
# (camera width, height, frame bytes) for frame indices 1..6
MODES = ((640, 480, 614400), (640, 240, 307200), (640, 120, 153600),
         (752, 480, 721920), (752, 240, 360960), (752, 120, 180480))
# dwMin/MaxBitRate as stock/today declare them (informational only)
BITRATES = {
    "hs": (282624000, 282624000, 262963200, 288768000, 288768000, 274329600),
    "ss": (384368640, 376995840, 362496000, 390414335, 380307455, 363125760),
}
DEFAULT_FRAME_INDEX = {"hs": 4, "ss": 2}

Interval = Union[list, tuple]   # [iv, ...] discrete, or (min, max, step) continuous


def _guid_bytes(g: str) -> bytes:
    return uuid.UUID(g).bytes_le


YUY2_GUID = "32595559-0000-0010-8000-00aa00389b71"
Y800_GUID = "30303859-0000-0010-8000-00aa00389b71"
XU_GUID = "0bd602fb-3247-445c-8078-8b7a50454259"


@dataclass(frozen=True)
class DescSpec:
    format_guid: str
    bits_per_pixel: int
    width_factor: int
    frame_intervals: dict = field(hash=False)   # {"hs": [Interval x6], "ss": [...]}
    clock_hz: int
    xu_guid: bytes                             # 16 descriptor bytes
    xu_controls: int                           # bmControls bitmask (bit n = selector n+1)


CURRENT = DescSpec(
    format_guid=YUY2_GUID, bits_per_pixel=16, width_factor=1,
    frame_intervals={
        "hs": [[173913], [86956], [46728], [200000], [100000], [52631]],
        "ss": [[127877], [65189], [33898], [147928], [75930], [39761]],
    },
    clock_hz=1000, xu_guid=b"\xff" * 16, xu_controls=0,
)

V4L2 = replace(
    CURRENT, format_guid=Y800_GUID, bits_per_pixel=8, width_factor=2,
    frame_intervals={
        # fastest = measured 0-bad-frame rate per link (README); slowest = 30 fps
        "hs": [(173913, 333333, 1), (86806, 333333, 1), (43253, 333333, 1),
               (181949, 333333, 1), (91726, 333333, 1), (46615, 333333, 1)],
        "ss": [(126199, 333333, 1), (63621, 333333, 1), (32332, 333333, 1),
               (145738, 333333, 1), (73472, 333333, 1), (37338, 333333, 1)],
    },
    clock_hz=1000000, xu_guid=_guid_bytes(XU_GUID), xu_controls=0x03,
)


# --- builders --------------------------------------------------------------------------------
def _d(dtype: int, body: bytes) -> bytes:
    return bytes([len(body) + 2, dtype]) + body


def _cs(subtype: int, body: bytes) -> bytes:
    return _d(0x24, bytes([subtype]) + body)


def _frame(idx: int, link: str, spec: DescSpec) -> bytes:
    w, h, size = MODES[idx - 1]
    br = BITRATES[link][idx - 1]
    iv = spec.frame_intervals[link][idx - 1]
    if isinstance(iv, tuple):
        default = iv[0]
        tail = bytes([0]) + struct.pack("<III", *iv)
    else:
        default = iv[0]
        tail = bytes([len(iv)]) + struct.pack(f"<{len(iv)}I", *iv)
    return _cs(0x05, struct.pack("<BBHHIIII", idx, 0, w * spec.width_factor, h, br, br, size,
                                 default) + tail)


def _video_control(spec: DescSpec) -> bytes:
    it = _cs(0x02, struct.pack("<BHBB", 2, 0x0201, 0, 0) + struct.pack("<HHHB", 0, 0, 0, 3)
             + bytes([0x28, 0x02, 0x00]))
    pu = _cs(0x05, struct.pack("<BBHB", 5, 2, 0, 3) + bytes([0x7b, 0x02, 0x00, 0x00]))
    ctl = spec.xu_controls
    xu = _cs(0x06, bytes([6]) + spec.xu_guid + bytes([bin(ctl).count("1"), 1, 5, 3])
             + bytes([ctl & 0xFF, (ctl >> 8) & 0xFF, (ctl >> 16) & 0xFF, 0]))
    ot = _cs(0x03, struct.pack("<BHBBB", 3, 0x0101, 0, 6, 0))
    units = it + pu + xu + ot
    header_len = 13
    hdr = _cs(0x01, struct.pack("<HHI", 0x0100, header_len + len(units), spec.clock_hz)
              + bytes([1, 1]))
    return hdr + units


def _video_streaming(spec: DescSpec, link: str) -> bytes:
    fmt = _cs(0x04, bytes([1, 6]) + _guid_bytes(spec.format_guid)
              + bytes([spec.bits_per_pixel, DEFAULT_FRAME_INDEX[link], 0, 0, 0, 0]))
    frames = b"".join(_frame(i, link, spec) for i in range(1, 7))
    body_len = 14 + len(fmt) + len(frames)
    hdr = _cs(0x01, struct.pack("<BHBBBBBBB", 1, body_len, 0x83, 0, 3, 0, 0, 0, 1) + bytes([0]))
    return hdr + fmt + frames


def _config(spec: DescSpec, link: str) -> bytes:
    ss = link == "ss"
    iad = _d(0x0b, bytes([0, 2, 0x0e, 0x03, 0, 0]))
    vc_intf = _d(0x04, bytes([0, 0, 1, 0x0e, 0x01, 0, 0]))
    int_ep = _d(0x05, bytes([0x82, 0x03]) + (b"\x00\x04\x01" if ss else b"\x40\x00\x08"))
    if ss:
        int_ep += _d(0x30, bytes([0, 0, 0x00, 0x04]))
    cs_ep = _d(0x25, bytes([0x03, 0x40, 0x00]))
    vs_intf = _d(0x04, bytes([1, 0, 1, 0x0e, 0x02, 0, 0]))
    bulk = _d(0x05, bytes([0x83, 0x02]) + (b"\x00\x04\x01" if ss else b"\x00\x02\x01"))
    if ss:
        bulk += _d(0x30, bytes([0x0f, 0, 0, 0]))
    body = (iad + vc_intf + _video_control(spec) + int_ep + cs_ep + vs_intf
            + _video_streaming(spec, link) + bulk)
    head = struct.pack("<BBHBBBBB", 9, 0x02, 9 + len(body), 2, 1, 0, 0x80, 0x64 if ss else 0xfa)
    return head + body


def _string(text: str) -> bytes:
    return _d(0x03, text.encode("utf-16-le"))


def build_descriptors(spec: DescSpec) -> dict[str, bytes]:
    return {
        "CyFxUSB20DeviceDscr": bytes.fromhex("12010002ef020140 82f10300 0000 01020001".replace(" ", "")),
        "CyFxUSB30DeviceDscr": bytes.fromhex("12010003ef020109 82f10300 0000 01020001".replace(" ", "")),
        "CyFxUSBDeviceQualDscr": bytes.fromhex("0a060002ef0201400100"),
        "CyFxUSBFSConfigDscr": bytes.fromhex("090209000001008032"),
        "CyFxUSBHSConfigDscr": _config(spec, "hs"),
        "CyFxUSBBOSDscr": bytes.fromhex("050f16000207100200000000" "0a1003000e0003000000"),
        "CyFxUSBSSConfigDscr": _config(spec, "ss"),
        "CyFxUSBStringLangIDDscr": bytes.fromhex("04030904"),
        "CyFxUSBManufactureDscr": _string("Leap Motion"),
        "CyFxUSBProductDscr": _string("Leap Motion Controller"),
    }


def interval_tables(spec: DescSpec) -> dict[str, list[int]]:
    """Fastest interval per mode and link, for the firmware's probe clamp."""
    def fastest(iv):
        return iv[0] if isinstance(iv, tuple) else min(iv)
    return {"LmcMinFrameIntervalHS": [fastest(iv) for iv in spec.frame_intervals["hs"]],
            "LmcMinFrameIntervalSS": [fastest(iv) for iv in spec.frame_intervals["ss"]]}


HEADER = ('/* Generated by tools/gen_usb_desc.py; do not edit. Regenerate with\n'
          ' *   python tools/gen_usb_desc.py > firmware/custom/usb_desc.c */\n'
          '#include "cyu3types.h"\n\n')


def render_c(descs: dict[str, bytes], tables: dict[str, list[int]] | None = None) -> str:
    out = [HEADER]
    for name, blob in descs.items():
        out.append(f"const uint8_t {name}[] __attribute__ ((aligned (32))) = {{\n")
        for i in range(0, len(blob), 12):
            out.append("    " + " ".join(f"0x{b:02x}," for b in blob[i:i + 12]) + "\n")
        out.append("};\n\n")
    for name, vals in (tables or {}).items():
        out.append(f"const uint32_t {name}[{len(vals)}] = {{ {', '.join(map(str, vals))} }};\n")
    if tables:
        out.append("\n")
    return "".join(out)


# --- parsing (tests, tooling) -----------------------------------------------------------------
def parse_config(blob: bytes) -> list[dict]:
    """Split a configuration descriptor into its descriptors. Each dict has `type`, `subtype`
    (class-specific only, else None), `intf_class` ((class, subclass) of the enclosing interface)
    and `raw` bytes."""
    out, i, intf = [], 0, (None, None)
    while i < len(blob):
        n = blob[i]
        raw = blob[i:i + n]
        if raw[1] == 0x04:
            intf = (raw[5], raw[6])
        out.append({"type": raw[1], "subtype": raw[2] if raw[1] in (0x24, 0x25) else None,
                    "intf_class": intf, "raw": raw})
        i += n
    return out


if __name__ == "__main__":
    import sys
    spec = CURRENT if "--current" in sys.argv else V4L2
    sys.stdout.write(render_c(build_descriptors(spec), interval_tables(spec)))
