import struct
import subprocess
import sys
from pathlib import Path

import pytest

from tools.fx3img import parse_img, sections_within, stage1_accepts

ROOT = Path(__file__).resolve().parent.parent
STOCK = ROOT / "firmware/stock/CyPeripheral_1.7.0_stock.img"
needs_stock = pytest.mark.skipif(not STOCK.exists(), reason="stock image not in the repo: "
                                 "regenerate it with tools/decrypt_fw.py (see firmware/stock/SHA256SUMS)")
CUSTOM = ROOT / "firmware/custom/build/lmc1_fw.img"


def make_img(sections, entry, flag=b"C", sig=b"Y", bad_checksum=False):
    """sections: list of (addr, bytes) with len(bytes) % 4 == 0."""
    out = bytearray(flag + sig + b"\x1c\xb0")
    total = 0
    for addr, data in sections:
        assert len(data) % 4 == 0
        out += struct.pack("<II", len(data) // 4, addr) + data
        total += sum(struct.unpack(f"<{len(data) // 4}I", data))
    out += struct.pack("<II", 0, entry)
    out += struct.pack("<I", (total + (1 if bad_checksum else 0)) & 0xFFFFFFFF)
    return bytes(out)


GOOD = [(0x40003000, b"\x01\x02\x03\x04" * 8), (0x100, b"\xaa\xbb\xcc\xdd" * 4)]


@needs_stock
def test_stock_image_accepted():
    ok, _ = stage1_accepts(STOCK.read_bytes())
    assert ok


def test_custom_build_accepted():
    if not CUSTOM.exists():
        pytest.skip("custom build missing")
    ok, reason = stage1_accepts(CUSTOM.read_bytes())
    assert ok, reason


def test_section_in_stage1_window_rejected():
    ok, reason = stage1_accepts(make_img(GOOD + [(0x40078000, b"\0" * 16)], 0x40003000))
    assert not ok
    assert "0x40078000" in reason


def test_section_ending_past_0x40077fff_rejected():
    ok, _ = stage1_accepts(make_img([(0x40077ff0, b"\0" * 32)], 0x40003000))
    assert not ok


def test_bad_checksum_rejected():
    ok, reason = stage1_accepts(make_img(GOOD, 0x40003000, bad_checksum=True))
    assert not ok
    assert "checksum" in reason


def test_truncated_rejected():
    data = make_img(GOOD, 0x40003000)
    for cut in (3, 20, len(data) - 2):
        ok, _ = stage1_accepts(data[:cut])
        assert not ok


def test_bad_signature_rejected():
    ok, _ = stage1_accepts(make_img(GOOD, 0x40003000, sig=b"X"))
    assert not ok


def test_slot_flag_byte_ignored():
    for flag in (b"\xff", b"C", b"A"):
        ok, reason = stage1_accepts(make_img(GOOD, 0x40003000, flag=flag))
        assert ok, reason


def test_parse_img_fields():
    img = parse_img(make_img(GOOD, 0x40003010))
    assert img.entry == 0x40003010
    assert img.checksum_ok
    assert [a for a, _ in img.sections] == [0x40003000, 0x100]
    assert not parse_img(make_img(GOOD, 0x40003010, bad_checksum=True)).checksum_ok


@needs_stock
def test_sections_within():
    img = parse_img(STOCK.read_bytes())
    assert sections_within(img, [(0x100, 0x4000), (0x40003000, 0x40068000)]) == []
    msgs = sections_within(img, [(0x40068000, 0x40070000)])
    assert len(msgs) == 4
    assert all("0x40068000" in m for m in msgs)


@needs_stock
def test_cli_stage1_exit_codes(tmp_path):
    bad = tmp_path / "bad.img"
    bad.write_bytes(make_img(GOOD, 0x40003000, bad_checksum=True))
    tool = ROOT / "tools/fx3img.py"
    assert subprocess.run([sys.executable, tool, "stage1", STOCK]).returncode == 0
    assert subprocess.run([sys.executable, tool, "stage1", bad]).returncode == 1
    assert subprocess.run([sys.executable, tool, "within", STOCK, "0x40068000:0x40070000"]).returncode == 1
    assert subprocess.run([sys.executable, tool, "within", STOCK,
                           "0x100:0x4000", "0x40003000:0x40068000"]).returncode == 0


REF_DIR = ROOT / "firmware/custom/reference"
LAUNCHER_IMG = REF_DIR / "launcher_slot0.img"
LAUNCHER_ELF = REF_DIR / "launcher_slot0.elf"


def test_reference_launcher_is_the_flashed_image():
    """The re-arm flash must use exactly the bytes that were verified on hardware."""
    import hashlib
    recorded = (REF_DIR / "launcher_slot0.img.sha256").read_text().split()[0]
    assert hashlib.sha256(LAUNCHER_IMG.read_bytes()).hexdigest() == recorded
    ok, reason = stage1_accepts(LAUNCHER_IMG.read_bytes())
    assert ok, reason


def test_matches_elf_accepts_its_own_build():
    from tools.fx3img import matches_elf
    assert matches_elf(LAUNCHER_IMG.read_bytes(), str(LAUNCHER_ELF)) == []


def test_matches_elf_detects_changed_byte():
    from tools.fx3img import matches_elf
    data = bytearray(LAUNCHER_IMG.read_bytes())
    data[4 + 8 + 16] ^= 0x01  # inside the first section's data
    msgs = matches_elf(bytes(data), str(LAUNCHER_ELF))
    assert msgs and any("0x" in m for m in msgs)


@needs_stock
def test_matches_elf_detects_other_image():
    from tools.fx3img import matches_elf
    assert matches_elf(STOCK.read_bytes(), str(LAUNCHER_ELF)) != []


@needs_stock
def test_cli_matches_elf_exit_codes():
    tool = ROOT / "tools/fx3img.py"
    assert subprocess.run([sys.executable, tool, "matches-elf", LAUNCHER_IMG, LAUNCHER_ELF]).returncode == 0
    assert subprocess.run([sys.executable, tool, "matches-elf", STOCK, LAUNCHER_ELF]).returncode == 1


def test_resident_slot1_is_the_flashed_image():
    """Slot 1 holds exactly these bytes (booted from Slot 0 first); any rewrite must match."""
    import hashlib
    from tools.fx3img import matches_elf
    img = REF_DIR / "resident_slot1.img"
    recorded = (REF_DIR / "resident_slot1.img.sha256").read_text().split()[0]
    assert hashlib.sha256(img.read_bytes()).hexdigest() == recorded
    ok, reason = stage1_accepts(img.read_bytes())
    assert ok, reason
    assert matches_elf(img.read_bytes(), str(REF_DIR / "resident_slot1.elf")) == []


def test_proven_slot0_is_the_booted_image():
    """Gate A reference = the image that booted from Slot 0 on 2026-12-01 (resident-fw); only
    these bytes may be promoted to Slot 1."""
    import hashlib
    from tools.fx3img import matches_elf
    img = REF_DIR / "proven_slot0.img"
    recorded = (REF_DIR / "proven_slot0.img.sha256").read_text().split()[0]
    assert hashlib.sha256(img.read_bytes()).hexdigest() == recorded
    ok, reason = stage1_accepts(img.read_bytes())
    assert ok, reason
    assert matches_elf(img.read_bytes(), str(REF_DIR / "proven_slot0.elf")) == []
