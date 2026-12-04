#!/usr/bin/env python3
"""
Patch CyPeripheral_1.7.0_stock.img to disable the adaptive bandwidth throttler
that causes permanent FPS decay across stream restarts (115 -> ~81 fps).

Patch:
  VA 0x40008254: 0x82433002 (subhi r3, r3, #2) -> 0xe1a00000 (nop)

Recomputes the FX3 32-bit additive image checksum and verifies the output.
"""

import hashlib
import os
import struct
import sys

DEFAULT_IN = "firmware/stock/CyPeripheral_1.7.0_stock.img"
DEFAULT_OUT = "firmware/patched/CyPeripheral_1.7.0_nothrottle.img"

PATCH_VA = 0x40008254
ORIG_INSN = 0x82433002  # subhi r3, r3, #2
NEW_INSN = 0xE1A00000   # mov r0, r0 (nop)


def parse_fx3_sections(data: bytes):
    if len(data) < 16 or data[0] not in (0x43, 0xFF) or data[1] != 0x59 or data[3] != 0xB0:
        raise ValueError(f"Bad FX3 header: {data[:4].hex()}")
    pos = 4
    sections = []
    checksum = 0
    while pos + 8 <= len(data):
        wlen, addr = struct.unpack_from("<II", data, pos)
        pos += 8
        if wlen == 0:
            if pos + 4 > len(data):
                raise ValueError("Truncated FX3 checksum")
            stored_csum = struct.unpack_from("<I", data, pos)[0]
            return sections, addr, pos, checksum & 0xFFFFFFFF, stored_csum
        blen = wlen * 4
        if pos + blen > len(data):
            raise ValueError(f"Truncated section at 0x{addr:08x}")
        for off in range(pos, pos + blen, 4):
            checksum = (checksum + struct.unpack_from("<I", data, off)[0]) & 0xFFFFFFFF
        sections.append((addr, pos, blen))
        pos += blen
    raise ValueError("Missing FX3 terminating section")


def va_to_file_offset(sections, va: int) -> int:
    for base, foff, blen in sections:
        if base <= va < base + blen:
            return foff + (va - base)
    raise ValueError(f"VA 0x{va:08x} not found in any FX3 section")


def main():
    in_path = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_IN
    out_path = sys.argv[2] if len(sys.argv) > 2 else DEFAULT_OUT

    orig = open(in_path, "rb").read()
    sections, entry, csum_off, comp_csum, stored_csum = parse_fx3_sections(orig)
    if comp_csum != stored_csum:
        raise ValueError(f"Input checksum mismatch: 0x{comp_csum:08x} != 0x{stored_csum:08x}")

    patch_off = va_to_file_offset(sections, PATCH_VA)
    found_insn = struct.unpack_from("<I", orig, patch_off)[0]
    if found_insn != ORIG_INSN:
        raise ValueError(
            f"Unexpected instruction at VA 0x{PATCH_VA:08x} (file 0x{patch_off:05x}): "
            f"0x{found_insn:08x}, expected 0x{ORIG_INSN:08x}"
        )

    patched = bytearray(orig)
    struct.pack_into("<I", patched, patch_off, NEW_INSN)

    # Recompute FX3 checksum over all payload words
    new_csum = (stored_csum - ORIG_INSN + NEW_INSN) & 0xFFFFFFFF
    struct.pack_into("<I", patched, csum_off, new_csum)

    # Full re-parse verification
    _, new_entry, _, verify_comp, verify_stored = parse_fx3_sections(bytes(patched))
    assert new_entry == entry
    assert verify_comp == verify_stored == new_csum

    # Verify only the 2 expected 32-bit words changed
    diffs = [i for i in range(len(orig)) if orig[i] != patched[i]]
    expected_range = set(range(patch_off, patch_off + 4)) | set(range(csum_off, csum_off + 4))
    assert set(diffs).issubset(expected_range), f"Unexpected diff bytes: {diffs}"

    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(patched)

    sha_in = hashlib.sha256(orig).hexdigest()
    sha_out = hashlib.sha256(patched).hexdigest()
    print(f"Input:    {in_path} ({len(orig)} B, sha256 {sha_in[:16]}...)")
    print(f"Output:   {out_path} ({len(patched)} B, sha256 {sha_out[:16]}...)")
    print(f"Patched:  VA 0x{PATCH_VA:08x} (file 0x{patch_off:05x}): 0x{ORIG_INSN:08x} -> 0x{NEW_INSN:08x}")
    print(f"Checksum: file 0x{csum_off:05x}: 0x{stored_csum:08x} -> 0x{new_csum:08x} (verified OK)")
    print(f"Changed:  {len(diffs)} bytes total")


if __name__ == "__main__":
    main()
