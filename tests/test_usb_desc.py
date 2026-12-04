from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent

from tools.gen_usb_desc import CURRENT, build_descriptors, parse_config, render_c  # noqa: E402

CONFIGS = ("CyFxUSBHSConfigDscr", "CyFxUSBSSConfigDscr")


@pytest.mark.parametrize("name", CONFIGS)
def test_parse_config_totals(name):
    blob = build_descriptors(CURRENT)[name]
    descs = parse_config(blob)
    assert descs[0]["type"] == 0x02
    assert int.from_bytes(blob[2:4], "little") == len(blob)
    assert sum(d["raw"][0] for d in descs) == len(blob)

    vc = next(i for i, d in enumerate(descs) if d["type"] == 0x24 and d["subtype"] == 0x01 and d["intf_class"] == (0x0e, 0x01))
    vc_total = int.from_bytes(descs[vc]["raw"][5:7], "little")
    vc_cs = 0
    for d in descs[vc:]:
        if d["type"] != 0x24:
            break
        vc_cs += len(d["raw"])
    assert vc_total == vc_cs

    vs = next(i for i, d in enumerate(descs) if d["type"] == 0x24 and d["subtype"] == 0x01 and d["intf_class"] == (0x0e, 0x02))
    vs_total = int.from_bytes(descs[vs]["raw"][4:6], "little")
    vs_cs = 0
    for d in descs[vs:]:
        if d["type"] != 0x24:
            break
        vs_cs += len(d["raw"])
    assert vs_total == vs_cs


# --- Task 2: V4L2 layout ------------------------------------------------------------------
import struct  # noqa: E402
import uuid  # noqa: E402

from tools import gen_usb_desc  # noqa: E402

Y800 = uuid.UUID("30303859-0000-0010-8000-00aa00389b71").bytes_le
XU_GUID = bytes([0xfb, 0x02, 0xd6, 0x0b, 0x47, 0x32, 0x5c, 0x44,
                 0x80, 0x78, 0x8b, 0x7a, 0x50, 0x45, 0x42, 0x59])
MIN_IV = {"CyFxUSBSSConfigDscr": (126199, 63621, 32332, 145738, 73472, 37338),
          "CyFxUSBHSConfigDscr": (173913, 86806, 43253, 181949, 91726, 46615)}


def _v4l2(name):
    return parse_config(build_descriptors(gen_usb_desc.V4L2)[name])


def _cs(descs, intf_sub, subtype):
    return [d["raw"] for d in descs
            if d["type"] == 0x24 and d["intf_class"] == (0x0e, intf_sub) and d["subtype"] == subtype]


@pytest.mark.parametrize("name", CONFIGS)
def test_format_is_grey(name):
    descs = _v4l2(name)
    (fmt,) = _cs(descs, 2, 0x04)
    assert fmt[3] == 1 and fmt[4] == 6           # bFormatIndex, bNumFrameDescriptors
    assert fmt[5:21] == Y800
    assert fmt[21] == 8
    assert [f[3] for f in _cs(descs, 2, 0x05)] == [1, 2, 3, 4, 5, 6]


@pytest.mark.parametrize("name", CONFIGS)
def test_frame_widths_doubled(name):
    frames = _cs(_v4l2(name), 2, 0x05)
    old = _cs(parse_config(build_descriptors(CURRENT)[name]), 2, 0x05)
    assert [struct.unpack_from("<HH", f, 5) for f in frames] == [
        (1280, 480), (1280, 240), (1280, 120), (1504, 480), (1504, 240), (1504, 120)]
    assert [f[17:21] for f in frames] == [f[17:21] for f in old]   # dwMaxVideoFrameBufferSize


@pytest.mark.parametrize("name", CONFIGS)
def test_intervals_continuous(name):
    for f, mn in zip(_cs(_v4l2(name), 2, 0x05), MIN_IV[name]):
        assert f[0] == 38 and f[25] == 0
        assert struct.unpack_from("<III", f, 26) == (mn, 333333, 1)
        assert mn <= struct.unpack_from("<I", f, 21)[0] <= 333333


@pytest.mark.parametrize("name", CONFIGS)
def test_clock_1mhz(name):
    (hdr,) = _cs(_v4l2(name), 1, 0x01)
    assert struct.unpack_from("<I", hdr, 7)[0] == 1000000


@pytest.mark.parametrize("name", CONFIGS)
def test_xu6(name):
    descs = _v4l2(name)
    (xu,) = _cs(descs, 1, 0x06)
    assert xu[3] == 6 and xu[4:20] == XU_GUID
    assert xu[20] == 2                                   # bNumControls
    assert xu[21:23] == bytes([1, 5])                    # one input pin: PU 5
    assert xu[23] == 3 and xu[24] == 0x03                # bControlSize, bmControls[0]
    (ot,) = _cs(descs, 1, 0x03)
    assert ot[3] == 3 and ot[7] == 6                     # OT 3 fed by XU 6


@pytest.mark.parametrize("name", CONFIGS)
def test_only_intended_fields_changed(name):
    new, old = _v4l2(name), parse_config(build_descriptors(CURRENT)[name])
    assert len(new) == len(old)
    for n, o in zip(new, old):
        if n["type"] == 0x02:
            assert n["raw"][4:] == o["raw"][4:]          # all but wTotalLength
        elif n["type"] == 0x24 and n["intf_class"] == (0x0e, 1) and n["subtype"] == 0x01:
            assert n["raw"][:7] == o["raw"][:7] and n["raw"][11:] == o["raw"][11:]
        elif n["type"] == 0x24 and n["intf_class"] == (0x0e, 1) and n["subtype"] == 0x06:
            assert n["raw"][:4] == o["raw"][:4] and n["raw"][21:24] == o["raw"][21:24]
        elif n["type"] == 0x24 and n["intf_class"] == (0x0e, 2) and n["subtype"] == 0x01:
            assert n["raw"][:4] == o["raw"][:4] and n["raw"][6:] == o["raw"][6:]
        elif n["type"] == 0x24 and n["intf_class"] == (0x0e, 2) and n["subtype"] == 0x04:
            assert n["raw"][:5] == o["raw"][:5] and n["raw"][22:] == o["raw"][22:]
        elif n["type"] == 0x24 and n["intf_class"] == (0x0e, 2) and n["subtype"] == 0x05:
            assert n["raw"][3:5] == o["raw"][3:5] and n["raw"][7:21] == o["raw"][7:21]
        else:
            assert n["raw"] == o["raw"]


def test_cli_renders_v4l2():
    assert render_c(build_descriptors(gen_usb_desc.V4L2), gen_usb_desc.interval_tables(gen_usb_desc.V4L2)) \
        == (ROOT / "firmware/custom/usb_desc.c").read_text()


def test_min_interval_tables_match_descriptors():
    """usb_desc.c exports the fastest interval per mode and link for the probe clamp."""
    tables = gen_usb_desc.interval_tables(gen_usb_desc.V4L2)
    for name, key in (("CyFxUSBHSConfigDscr", "LmcMinFrameIntervalHS"),
                      ("CyFxUSBSSConfigDscr", "LmcMinFrameIntervalSS")):
        frames = _cs(_v4l2(name), 2, 0x05)
        assert tables[key] == [struct.unpack_from("<I", f, 26)[0] for f in frames]
    text = (ROOT / "firmware/custom/usb_desc.c").read_text()
    assert "const uint32_t LmcMinFrameIntervalSS[6] = { 126199, 63621, 32332, 145738, 73472, 37338 };" in text
