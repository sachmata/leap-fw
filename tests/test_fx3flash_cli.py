import os
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent
SDK = Path(os.environ.get("FX3_INSTALL_PATH", Path.home() / "opt/fx3-sdk"))
APP_IMG = ROOT / "firmware/custom/build/lmc1_fw.img"
LOADER_IMG = ROOT / "firmware/loader/build/loader.img"


@pytest.fixture(scope="module")
def fx3flash(tmp_path_factory):
    if shutil.which("gcc") is None or shutil.which("pkg-config") is None:
        pytest.skip("gcc/pkg-config missing")
    exe = tmp_path_factory.mktemp("bin") / "fx3flash"
    flags = subprocess.run(["pkg-config", "--cflags", "--libs", "libusb-1.0"],
                           capture_output=True, text=True, check=True).stdout.split()
    subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{ROOT / 'firmware/common'}",
                    "-o", str(exe), str(ROOT / "tools/fx3flash.c"), *flags], check=True)
    return str(exe)


@pytest.fixture(scope="module")
def loader_img():
    if shutil.which("arm-none-eabi-gcc") is None or not SDK.exists():
        pytest.skip("arm-none-eabi-gcc or FX3 SDK missing")
    subprocess.run(["make", "-s", "-C", str(ROOT / "firmware/loader")], check=True,
                   capture_output=True)
    return LOADER_IMG


def run(exe, *args):
    return subprocess.run([exe, *map(str, args)], capture_output=True, text=True, timeout=30)


def assert_rejected_before_usb(r):
    assert r.returncode == 1, r.stdout + r.stderr
    assert "not found" not in r.stderr, "device was opened before the image check"
    assert "loader up" not in r.stdout
    assert "error:" in r.stderr and "Usage" not in r.stderr, r.stderr


def test_launch_rejects_app_image(fx3flash):
    if not APP_IMG.exists():
        pytest.skip("custom app build missing")
    r = run(fx3flash, "launch", APP_IMG)
    assert_rejected_before_usb(r)
    assert "0x40003000" in r.stderr
    assert "0x40068000" in r.stderr


def test_ram_loader_rejects_loader_image(fx3flash, loader_img):
    r = run(fx3flash, "ram", "--loader", loader_img)
    assert_rejected_before_usb(r)
    assert "0x40068000" in r.stderr


def test_launch_rejects_bad_checksum(fx3flash, loader_img, tmp_path):
    data = bytearray(loader_img.read_bytes())
    data[40] ^= 0xFF  # inside the first section's data
    bad = tmp_path / "bad.img"
    bad.write_bytes(bytes(data))
    r = run(fx3flash, "launch", bad)
    assert_rejected_before_usb(r)
    assert "checksum" in r.stderr


def test_launch_rejects_truncated_image(fx3flash, loader_img, tmp_path):
    bad = tmp_path / "short.img"
    bad.write_bytes(loader_img.read_bytes()[:100])
    r = run(fx3flash, "launch", bad)
    assert_rejected_before_usb(r)


def test_usage_lists_launch(fx3flash):
    r = run(fx3flash)
    assert r.returncode == 1
    assert "launch <loader.img>" in r.stderr
    assert "ram --loader <image.img>" in r.stderr


def test_jump_result_classification(tmp_path):
    """`ram --loader` must fail when the loader STALLs the jump (it refused the entry)."""
    if shutil.which("gcc") is None or shutil.which("pkg-config") is None:
        pytest.skip("gcc/pkg-config missing")
    exe = tmp_path / "test_fx3flash_jump"
    flags = subprocess.run(["pkg-config", "--cflags", "--libs", "libusb-1.0"],
                           capture_output=True, text=True, check=True).stdout.split()
    subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-Wno-unused-function",
                    f"-I{ROOT / 'firmware/common'}", "-o", str(exe),
                    str(ROOT / "tests/c/test_fx3flash_jump.c"), *flags], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout


def make_img(sections, entry):
    """FX3 image ('C' flag) from [(addr, bytes)], len(bytes) % 4 == 0, valid checksum."""
    import struct
    out = bytearray(b"CY\x1c\xb0")
    total = 0
    for addr, data in sections:
        out += struct.pack("<II", len(data) // 4, addr) + data
        total += sum(struct.unpack(f"<{len(data) // 4}I", data))
    out += struct.pack("<II", 0, entry) + struct.pack("<I", total & 0xFFFFFFFF)
    return bytes(out)


def test_slot_flash_requires_confirm(fx3flash):
    if not APP_IMG.exists():
        pytest.skip("custom app build missing")
    r = run(fx3flash, "slot-flash", APP_IMG)
    assert_rejected_before_usb(r)
    assert "--yes-write-flash" in r.stderr


def test_slot_flash_rejects_bad_checksum(fx3flash, tmp_path):
    data = bytearray(make_img([(0x40003000, b"\x01\x02\x03\x04" * 64)], 0x40003000))
    data[20] ^= 0xFF
    bad = tmp_path / "bad.img"
    bad.write_bytes(bytes(data))
    r = run(fx3flash, "slot-flash", bad, "--yes-write-flash")
    assert_rejected_before_usb(r)
    assert "checksum" in r.stderr


def test_slot_flash_rejects_oversize(fx3flash, tmp_path):
    big = tmp_path / "big.img"
    big.write_bytes(make_img([(0x40003000, b"\x00" * 0x70000)], 0x40003000))  # > 7 x 64 KB
    r = run(fx3flash, "slot-flash", big, "--yes-write-flash")
    assert_rejected_before_usb(r)
    assert "slot" in r.stderr


def test_slot_flash_rejects_stage1_window(fx3flash, tmp_path):
    img = tmp_path / "s1.img"
    img.write_bytes(make_img([(0x40003000, b"\x00" * 64), (0x40078000, b"\x00" * 16)], 0x40003000))
    r = run(fx3flash, "slot-flash", img, "--yes-write-flash")
    assert_rejected_before_usb(r)
    assert "0x40078000" in r.stderr


def test_usage_lists_slot_flash(fx3flash):
    r = run(fx3flash)
    assert "slot-flash <image.img> --yes-write-flash" in r.stderr


def test_usage_lists_slot_flash_options(fx3flash):
    r = run(fx3flash)
    assert "--slot1" in r.stderr and "--dry-run" in r.stderr
