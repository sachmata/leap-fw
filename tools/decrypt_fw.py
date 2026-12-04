#!/usr/bin/env python3
"""Decrypt Leap Motion FX3 firmware blobs (.dat and unencrypted-LMD .ldat).

Format reverse-engineered from Leap's official FirmwareReset.exe (2013 & 2018):
  - Optional LMD container header (starts with 0x0a <varint len> <hdr_len> ... \\x89LMD\\r\\n\\x1a).
    The byte immediately preceding the payload is the LMD outer-encryption flag
    (0x00 in leapuvc recovery tools; 0x01 in leapd 6.2.0, which requires the LMD key).
  - Inner .dat payload: <u32 uncomp_len><u32 comp_len><XOR'd zlib stream>
  - 128-byte repeating XOR key derived from seed 0x6291f4b1:
      a = seed; for i in range(128): key[i] = a & 0xff; a >>= 1; if a == 0: a = seed
  - Decompressed output is a standard Cypress EZ-USB FX3 .img (ARM9 ThreadX).

Usage:
  decrypt_fw.py <input.ldat|input.dat> [-o out.img]
  decrypt_fw.py <file1> <file2> ... [--out-dir dir]
"""
import argparse
import hashlib
import os
import struct
import sys
import zlib

XOR_SEED = 0x6291F4B1
XOR_KEY_LEN = 0x80
LMD_MAGIC = b"\x89LMD\r\n\x1a"


def make_xor_key(seed: int = XOR_SEED, length: int = XOR_KEY_LEN) -> bytes:
    a = seed
    key = bytearray(length)
    for i in range(length):
        key[i] = a & 0xFF
        a >>= 1
        if a == 0:
            a = seed
    return bytes(key)


def _read_varint(buf: bytes, pos: int) -> tuple[int, int]:
    val = 0
    shift = 0
    while True:
        b = buf[pos]
        pos += 1
        val |= (b & 0x7F) << shift
        if not (b & 0x80):
            return val, pos
        shift += 7


def unwrap_lmd(raw: bytes) -> tuple[bytes, dict | None]:
    """If raw is an LMD container, return (inner_dat, metadata); else (raw, None)."""
    magic_off = raw.find(LMD_MAGIC, 0, 32)
    if magic_off == -1:
        return raw, None

    if raw[0] != 0x0A:
        raise ValueError(f"Unexpected LMD leading byte 0x{raw[0]:02x}")
    _, pos = _read_varint(raw, 1)
    hdr_len = raw[pos]
    payload_start = pos + 1 + hdr_len
    if payload_start > len(raw):
        raise ValueError("Truncated LMD header")

    q = magic_off + len(LMD_MAGIC)
    nlen = struct.unpack_from("<I", raw, q + 5)[0]
    name = raw[q + 9 : q + 9 + nlen].decode("utf-8", errors="replace")
    q2 = q + 9 + nlen
    clen = struct.unpack_from("<I", raw, q2)[0]
    category = raw[q2 + 4 : q2 + 4 + clen].decode("utf-8", errors="replace")
    q3 = q2 + 4 + clen
    version = tuple(raw[q3 : q3 + 3])
    enc_flag = raw[payload_start - 1]

    meta = {
        "name": name,
        "category": category,
        "version": ".".join(str(v) for v in version),
        "encrypted": bool(enc_flag),
        "payload_offset": payload_start,
    }
    if enc_flag:
        raise ValueError(
            f"LMD outer encryption flag is set (0x{enc_flag:02x}) for {name} "
            f"v{meta['version']}; cannot decrypt without the LMD key"
        )
    return raw[payload_start:], meta


def decrypt_dat(dat: bytes) -> bytes:
    if len(dat) < 8:
        raise ValueError("Input too short for .dat header")
    uncomp_len, comp_len = struct.unpack_from("<II", dat, 0)
    if 8 + comp_len > len(dat):
        raise ValueError(
            f"Truncated .dat payload: header says {comp_len} B, only {len(dat) - 8} B available"
        )
    key = make_xor_key()
    xored = bytes(b ^ key[i % len(key)] for i, b in enumerate(dat[8 : 8 + comp_len]))
    out = zlib.decompress(xored)
    if len(out) != uncomp_len:
        raise ValueError(f"Decompressed length {len(out)} != header {uncomp_len}")
    return out


def parse_fx3_img(img: bytes) -> dict:
    magic = img[:2]
    ctl, itype = img[2], img[3]
    pos = 4
    sections = []
    entry = 0
    checksum = 0
    while pos + 8 <= len(img):
        dlen, daddr = struct.unpack_from("<II", img, pos)
        pos += 8
        if dlen == 0:
            entry = daddr
            if pos + 4 <= len(img):
                checksum = struct.unpack_from("<I", img, pos)[0]
                pos += 4
            break
        sections.append((daddr, dlen * 4))
        pos += dlen * 4
    return {
        "magic": magic,
        "ctl": ctl,
        "type": itype,
        "sections": sections,
        "entry": entry,
        "checksum": checksum,
        "used": pos,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("inputs", nargs="+", help="Input .ldat or .dat firmware file(s)")
    ap.add_argument("-o", "--output", help="Output .img path (single input only)")
    ap.add_argument("--out-dir", help="Directory to write decrypted .img files")
    args = ap.parse_args()

    if args.output and len(args.inputs) != 1:
        ap.error("-o/--output can only be used with a single input file")

    rc = 0
    for path in args.inputs:
        raw = open(path, "rb").read()
        try:
            inner, meta = unwrap_lmd(raw)
            img = decrypt_dat(inner)
        except Exception as e:
            print(f"{path}: ERROR: {e}", file=sys.stderr)
            rc = 1
            continue

        info = parse_fx3_img(img)
        sha = hashlib.sha256(img).hexdigest()[:16]
        hdr = f"LMD({meta['name']} v{meta['version']})" if meta else "raw .dat"
        print(
            f"{path}: {hdr} -> {len(img)} B, sha256={sha}…, "
            f"magic={info['magic']!r} ctl=0x{info['ctl']:02x} "
            f"entry=0x{info['entry']:08x} sections={len(info['sections'])}"
        )
        for addr, sz in info["sections"]:
            print(f"    0x{addr:08x}  {sz:6d} B (0x{sz:x})")

        out_path = args.output
        if not out_path and args.out_dir:
            os.makedirs(args.out_dir, exist_ok=True)
            stem = os.path.splitext(os.path.basename(path))[0]
            out_path = os.path.join(args.out_dir, stem + ".img")
        if out_path:
            with open(out_path, "wb") as f:
                f.write(img)
            print(f"  wrote {out_path}")

    return rc


if __name__ == "__main__":
    raise SystemExit(main())
