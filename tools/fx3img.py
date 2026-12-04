#!/usr/bin/env python3
"""FX3 boot image parser and stage-1 (CyUVCBootstrap) acceptance check.

Image layout: byte 0 slot flag ('C' / 'A' / 0xFF, ignored), byte 1 'Y', bytes 2-3 control/type,
then sections [u32 len_words, u32 addr, data], a terminator [0, entry], and a u32 word-sum
checksum of all section data.

Stage-1 rules (disassembly 0x400784b8-0x4007867c): byte 1 == 'Y'; each section
0 < bytes <= 0x100000 and NOT (addr + bytes > 0x40077fff and addr <= 0x4007ffff);
checksum must match. A rejected slot makes stage-1 fall back to the other slot.
"""
import struct
import sys
from dataclasses import dataclass, field

STAGE1_LO = 0x40077FFF
STAGE1_HI = 0x4007FFFF
MAX_SECTION = 0x100000


class ImgError(ValueError):
    pass


@dataclass
class Img:
    sections: list = field(default_factory=list)  # [(addr, bytes)]
    entry: int = 0
    checksum: int = 0
    stored_checksum: int = 0

    @property
    def checksum_ok(self) -> bool:
        return self.checksum == self.stored_checksum


def parse_img(data: bytes) -> Img:
    if len(data) < 4:
        raise ImgError(f"image too small ({len(data)} B)")
    if data[1:2] != b"Y":
        raise ImgError(f"bad signature byte 1: 0x{data[1]:02x} (expected 'Y')")
    img = Img()
    pos = 4
    total = 0
    while True:
        if pos + 8 > len(data):
            raise ImgError(f"truncated section header at offset {pos}")
        nwords, addr = struct.unpack_from("<II", data, pos)
        pos += 8
        if nwords == 0:
            if pos + 4 > len(data):
                raise ImgError("truncated checksum")
            img.entry = addr
            img.stored_checksum = struct.unpack_from("<I", data, pos)[0]
            img.checksum = total & 0xFFFFFFFF
            return img
        nbytes = nwords * 4
        if pos + nbytes > len(data):
            raise ImgError(f"truncated section at 0x{addr:08x} ({nbytes} B)")
        chunk = data[pos:pos + nbytes]
        total += sum(struct.unpack(f"<{nwords}I", chunk))
        img.sections.append((addr, chunk))
        pos += nbytes


def stage1_accepts(data: bytes) -> tuple:
    try:
        img = parse_img(data)
    except ImgError as e:
        return False, str(e)
    for addr, chunk in img.sections:
        n = len(chunk)
        if n > MAX_SECTION:
            return False, f"section 0x{addr:08x} too large ({n} B > 0x{MAX_SECTION:x})"
        if addr + n > STAGE1_LO and addr <= STAGE1_HI:
            return False, (f"section 0x{addr:08x}+0x{n:x} overlaps stage-1 region "
                           f"0x40078000-0x4007ffff")
    if not img.checksum_ok:
        return False, (f"checksum mismatch: computed 0x{img.checksum:08x} "
                       f"!= stored 0x{img.stored_checksum:08x}")
    return True, f"accepted: {len(img.sections)} sections, entry 0x{img.entry:08x}"


def sections_within(img: Img, ranges: list) -> list:
    msgs = []
    allowed = ", ".join(f"[0x{s:08x}, 0x{e:08x})" for s, e in ranges)
    for addr, chunk in img.sections:
        end = addr + len(chunk)
        if not any(s <= addr and end <= e for s, e in ranges):
            msgs.append(f"section [0x{addr:08x}, 0x{end:08x}) outside allowed {allowed}")
    return msgs


def _merge(chunks):
    """[(addr, bytes)] -> sorted list of contiguous (addr, bytes) runs."""
    out = []
    for addr, data in sorted(chunks, key=lambda c: c[0]):
        if out and out[-1][0] + len(out[-1][1]) == addr:
            out[-1] = (out[-1][0], out[-1][1] + data)
        else:
            out.append((addr, data))
    return out


def elf_load_image(elf_path: str):
    """(entry, [(addr, bytes)]) of an ELF32 LE file's PT_LOAD segments, memsz zero-filled."""
    d = open(elf_path, "rb").read()
    if d[:4] != b"\x7fELF" or d[4] != 1 or d[5] != 1:
        raise ImgError(f"{elf_path}: not a little-endian ELF32 file")
    entry, phoff, shoff = struct.unpack_from("<III", d, 0x18)
    phentsize, phnum, shentsize, shnum = struct.unpack_from("<HHHH", d, 0x2A)
    # allocated section start addresses: a segment that also maps the ELF header (file
    # offset 0) begins before its first section, and elf2img starts at the section
    starts = []
    for i in range(shnum):
        _n, _t, flags, addr, _o, size = struct.unpack_from("<6I", d, shoff + i * shentsize)
        if flags & 2 and size:
            starts.append(addr)
    chunks = []
    for i in range(phnum):
        p_type, off, vaddr, _paddr, filesz, memsz = struct.unpack_from("<6I", d, phoff + i * phentsize)
        if p_type != 1 or not memsz:
            continue
        seg = d[off:off + filesz] + bytes(memsz - filesz)
        inside = [a for a in starts if vaddr <= a < vaddr + memsz]
        if not inside:
            continue
        first = min(inside)
        chunks.append((first, seg[first - vaddr:]))
    return entry, chunks


def matches_elf(data: bytes, elf_path: str) -> list:
    """Check that an FX3 image holds exactly the ELF's loadable bytes and entry point (what
    elf2img produces), so the gates run on the ELF really describe the flashed image."""
    try:
        img = parse_img(data)
    except ImgError as e:
        return [f"image: {e}"]
    entry, chunks = elf_load_image(elf_path)
    msgs = []
    if img.entry != entry:
        msgs.append(f"entry 0x{img.entry:08x} != ELF entry 0x{entry:08x}")
    want, got = _merge(chunks), _merge(img.sections)
    # elf2img rounds each segment up to whole words; compare on the image's padded length
    for (wa, wd), (ga, gd) in zip(want, got):
        if wa != ga:
            msgs.append(f"run at 0x{ga:08x} != ELF run at 0x{wa:08x}")
            continue
        if len(gd) != (len(wd) + 3) & ~3 or gd[:len(wd)] != wd or any(gd[len(wd):]):
            n = next((i for i in range(min(len(wd), len(gd))) if wd[i] != gd[i]),
                     min(len(wd), len(gd)))
            msgs.append(f"run at 0x{wa:08x}: first difference at 0x{wa + n:08x} "
                        f"(ELF {len(wd)} B, image {len(gd)} B)")
    if len(want) != len(got):
        msgs.append(f"{len(got)} image run(s) != {len(want)} ELF run(s)")
    return msgs


def _main(argv: list) -> int:
    if len(argv) < 3 or argv[1] not in ("stage1", "within", "matches-elf"):
        print("usage: fx3img.py stage1 <img> | within <img> <start>:<end> [...] | "
              "matches-elf <img> <elf>", file=sys.stderr)
        return 2
    data = open(argv[2], "rb").read()
    if argv[1] == "stage1":
        ok, reason = stage1_accepts(data)
        print(("OK " if ok else "REJECT ") + reason)
        return 0 if ok else 1
    if argv[1] == "matches-elf":
        if len(argv) != 4:
            print("usage: fx3img.py matches-elf <img> <elf>", file=sys.stderr)
            return 2
        msgs = matches_elf(data, argv[3])
        for m in msgs:
            print(m)
        print("OK image matches ELF" if not msgs else "MISMATCH")
        return 1 if msgs else 0
    ranges = [tuple(int(x, 0) for x in r.split(":")) for r in argv[3:]]
    try:
        msgs = sections_within(parse_img(data), ranges)
    except ImgError as e:
        print(f"REJECT {e}")
        return 1
    for m in msgs:
        print(m)
    return 1 if msgs else 0


if __name__ == "__main__":
    sys.exit(_main(sys.argv))
