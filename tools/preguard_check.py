#!/usr/bin/env python3
"""Gate A for Slot 0 flashes: prove that every instruction that can run before the boot
guard finishes is identical to the reference ELF (the build that booted on 2026-12-01).

Normalization drops absolute addresses so unchanged code that merely moved still matches:
branch/call targets become <symbol+off>, PC-relative literal loads become the literal's value
mapped to <symbol+off> (or, for unnamed data such as
strings, the section name and its first 16 bytes), `.word` pool entries
likewise.

Rules:
- Every function in the reference that is not in POST_GUARD and is not the app thread entry
  must be identical after normalization (missing = difference).
- `uvc_app_thread_entry` is compared along its control-flow paths from entry until each path
  calls a function outside GUARD_CALLS (the first post-guard call). GCC places the guard body
  out of line, so a linear cut at `bl SpiFlashDeInit` would include most of the main loop.
- Initialized data objects (with file bytes: .data, and the rodata the SDK .ld folds into .text)
  must have the same initial contents, pointer words normalized like code literals, unless every
  literal reference to them comes from post-guard code (POST_GUARD functions, the app thread
  past its guard path) and no pre-guard object points at them. Unreferenced objects ARE
  compared: ThreadX/SDK code reaches neighbouring globals by base + offset, without a literal
  per symbol. .bss starts zeroed and is skipped.
- The ELF entry point must resolve to the same symbol.
- Functions only in the new ELF are informational, not failures.
"""
import re
import struct
import subprocess
import sys

THREAD = "uvc_app_thread_entry"
GUARD_CALLS = {"CyU3PSysWatchDogConfigure", "SpiFlashInit", "SpiFlashSetSlotActive",
               "SpiFlashDeInit"}
# Functions that run only after USB enumeration (i.e. after the guard).
POST_GUARD = {"usb_setup_cb", "usb_event_cb", "handle_uvc_control", "handle_reg_write",
              "gpif_event_cb", "gpif_sm_isr", "SensorGetGeometry", "SensorFrameLeadUs", "pib_event_cb", "dma_cb", "update_status_led", "set_status_led",
              "update_ir_leds_eof", "write_frame_footer", "uvc_ctrl_thread_entry",
              # resident-fw (spec 2026-12-01 §5.2): app_main is everything after the guard
              "app_main", "handle_flash_request", "flash_session_close", "flash_stall",
              "jump_to_loader", "stream_ep_cleanup",
              # spi_flash_fast.c: called only from handle_flash_request (ctrl thread, after USB)
              "FastFlashErase", "FastFlashProgram", "FastFlashRead", "FastFlashProgramByte",
              "allowed", "cmd_only", "wait_ready", "wait_ready_sleeping", "addr_cmd"}

_COND = "eq|ne|cs|cc|hs|lo|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al"
_BRANCH_RE = re.compile(rf"^b(?:{_COND})?(?:\.[nw])?$")
_CALL_RE = re.compile(rf"^blx?(?:{_COND})?(?:\.[nw])?$")


# Linker section-group markers (__ARM_grp_.debug_frame$N ...). objdump may label a code address
# after one of them instead of the function there, and which one shifts when unrelated library
# objects drop out of the link; such labels are re-resolved against real function headers.
_GRP = "__ARM_grp_"


def _is_addr(w):
    """Looks like an FX3 SYSMEM/DTCM pointer (would move between builds)."""
    return 0x40000000 <= w < 0x40080000 or 0x10000000 <= w < 0x10002000


def _content_token(body, off):
    """Identify unnamed constant data by content: a C string if it is one, else its first word
    (its size is unknown, so reading further would compare unrelated neighbouring data)."""
    end = body.find(b"\0", off, off + 256)
    if end - off >= 2 and all(0x20 <= c < 0x7F for c in body[off:end]):
        return "str:" + body[off:end].decode()
    raw = body[off:off + 4]
    if len(raw) < 4:
        return raw.hex()
    w = struct.unpack("<I", raw)[0]
    return "ptr" if _is_addr(w) else f"{w:08x}"


class Elf:
    """Minimal little-endian ELF32 reader: alloc sections and FUNC/OBJECT symbols."""

    def __init__(self, path):
        d = open(path, "rb").read()
        if d[:4] != b"\x7fELF" or d[4] != 1 or d[5] != 1:
            raise ValueError(f"{path}: not a little-endian ELF32 file")
        shoff, = struct.unpack_from("<I", d, 0x20)
        shentsize, shnum, shstrndx = struct.unpack_from("<HHH", d, 0x2E)
        shdrs = [struct.unpack_from("<10I", d, shoff + i * shentsize) for i in range(shnum)]
        names_off = shdrs[shstrndx][4]

        def cstr(off):
            return d[off:d.index(b"\0", off)].decode()

        self.sections = []  # (name, addr, size, file_bytes or None)
        symtab = strtab_off = None
        alloc = set()
        for idx, sh in enumerate(shdrs):
            name, typ, flags, addr, off, size, link = sh[0], sh[1], sh[2], sh[3], sh[4], sh[5], sh[6]
            if typ == 2:  # SHT_SYMTAB
                symtab = (off, size, shdrs[link][4])
            if flags & 2 and size:  # SHF_ALLOC
                alloc.add(idx)
                body = d[off:off + size] if typ != 8 else None  # NOBITS
                self.sections.append((cstr(names_off + name), addr, size, body))
        self.symbols = []  # (addr, size, name)
        self.objects = {}  # name -> (addr, size) for data objects
        self.func_sizes = {}  # name -> ELF size (0 = unknown) for functions
        seen = {}
        if symtab:
            off, size, strtab_off = symtab
            for i in range(0, size, 16):
                st_name, value, sz, info, _, shndx = struct.unpack_from("<IIIBBH", d, off + i)
                typ = info & 0xF
                if typ == 0 and shndx in alloc and (info >> 4) == 1 and sz == 0:
                    # untyped global linker symbol (_bss_end, __exidx_start...): exact match only
                    self.symbols.append((value, 0, cstr(strtab_off + st_name)))
                    continue
                if typ in (1, 2) and shndx in alloc:  # OBJECT, FUNC
                    name = cstr(strtab_off + st_name)
                    if (info & 0xF) == 2:
                        value &= ~1
                    n = seen.get(name, 0)
                    seen[name] = n + 1
                    self.symbols.append((value, sz, name if n == 0 else f"{name}#{n}"))
                    if (info & 0xF) == 1 and n == 0:
                        self.objects[name] = (value, sz)
                    if (info & 0xF) == 2 and n == 0:
                        self.func_sizes[name] = sz
        self.symbols.sort()
        self.entry, = struct.unpack_from("<I", d, 0x18)
        self.path, self._heads = path, None

    def has_file_bytes(self, name):
        addr, _ = self.objects[name]
        return any(body is not None and a <= addr < a + size
                   for _, a, size, body in self.sections)

    def object_words(self, name):
        addr, size = self.objects[name]
        out = []
        for off in range(0, size - size % 4, 4):
            w = self.word(addr + off)
            out.append("?" if w is None else (self.norm_value(w) if self._plausible_ptr(w)
                                              else f"0x{w:x}"))
        return out

    def _plausible_ptr(self, w):
        """In data objects (no relocations in the final ELF), a word is a pointer only if it hits
        a symbol start (thumb bit allowed) or lands inside a data object or unnamed data; a hit in
        the middle of a function is a coincidence (e.g. descriptor bytes 0x12 0x01 0x00 0x40)."""
        if not _is_addr(w):
            return False
        for a, sz, name in self.symbols:
            if w in (a, a | 1):
                return True
            if a < w < a + sz:
                return name.split("#")[0] in self.objects
        return True

    def word(self, addr):
        for _, a, size, body in self.sections:
            if body is not None and a <= addr and addr + 4 <= a + size:
                return struct.unpack_from("<I", body, addr - a)[0]
        return None

    def code_label(self, addr):
        """<func+0xoff> for a code address, from objdump's function headers, ignoring _GRP."""
        if self._heads is None:
            self._heads = sorted((insns[0][0], name.split("#")[0])
                                 for name, insns in _disasm(self.path).items()
                                 if insns and not name.startswith(_GRP))
        best = None
        for a, name in self._heads:
            if a > addr:
                break
            best = (a, name)
        if best is None:
            return f"0x{addr:x}"
        return best[1] if best[0] == addr else f"{best[1]}+0x{addr - best[0]:x}"

    def norm_value(self, v):
        for cand in (v, v & ~1):
            for a, sz, name in self.symbols:
                if a == cand or (a < cand < a + sz):
                    return f"<{name}+0x{cand - a:x}>"
        for name, a, size, body in self.sections:
            if a <= v < a + size:
                if body is not None:  # unnamed rodata (strings/tables; the SDK .ld folds them into .text)
                    return f"<{name}:{_content_token(body, v - a)}>"
                return f"<{name}+0x{v - a:x}>"
        return f"0x{v:x}"


def _disasm(elf_path):
    out = subprocess.run(["arm-none-eabi-objdump", "-d", "--no-show-raw-insn", elf_path],
                         check=True, capture_output=True, text=True).stdout
    funcs, cur = {}, None
    for line in out.splitlines():
        m = re.match(r"^([0-9a-f]+) <(.+)>:$", line)
        if m:
            cur = m.group(2)
            if cur in funcs:
                cur = f"{cur}#{sum(1 for k in funcs if k.split('#')[0] == cur)}"
            funcs[cur] = []
            continue
        m = re.match(r"^\s*([0-9a-f]+):\s+(.*)$", line)
        if m and cur is not None:
            funcs[cur].append((int(m.group(1), 16), m.group(2).strip()))
    return funcs


def _split(text):
    """-> (mnemonic, operands, comment)"""
    body, _, comment = text.partition("@")
    body, _, semi = body.partition(";")
    parts = body.split(None, 1) or [""]
    return parts[0], (parts[1].strip() if len(parts) > 1 else ""), (comment or semi).strip()


def _norm(elf, text, local=None):
    """Normalize one instruction. local(addr) -> label for intra-function targets, or None."""
    mn, ops, comment = _split(text)
    if mn == ".word":
        return f".word {elf.norm_value(int(ops, 16))}"
    if "pc" in ops and comment:
        m = re.match(r"^\(?([0-9a-f]+)", comment)
        if m:
            target = int(m.group(1), 16)
            if mn.startswith("ldr") and "[pc" in ops:
                w = elf.word(target)
                lit = elf.norm_value(w) if w is not None else "?"
                return f"{mn} {ops.split(',')[0]}, ={lit}"
            return f"{mn} {ops.split(',')[0]}, &{elf.norm_value(target)}"
    m = re.match(r"^([0-9a-f]+) <([^>]+)>$", ops)
    if m and (_BRANCH_RE.match(mn) or _CALL_RE.match(mn) or mn.startswith("cb")):
        target = int(m.group(1), 16)
        if local is not None and _BRANCH_RE.match(mn):
            lbl = local(target)
            if lbl:
                return f"{mn} {lbl}"
        label = m.group(2)
        if label.startswith(_GRP) and elf is not None:
            label = elf.code_label(target)
        return f"{mn} <{label}>"
    return f"{mn} {ops}".strip()


def normalized_functions(elf_path):
    elf = Elf(elf_path)
    out = {}
    for name, insns in _disasm(elf_path).items():
        if name in elf.objects:
            out[name] = elf.object_words(name)
            continue
        size = elf.func_sizes.get(name, 0)
        if size and insns:  # bytes past the symbol's size are not this function's
            insns = [(a, t) for a, t in insns if a < insns[0][0] + size]
        body = [_norm(elf, t) for _, t in insns]
        while body and body[-1] in ("andeq r0, r0, r0", ".word 0x0"):  # alignment padding
            body.pop()
        out[name] = body
    return out


def _unfollowable(mn, ops):
    """Control flow the walk cannot resolve statically: computed branches, jump tables,
    indirect or conditional calls. Returns (bx lr, pop/ldm ... pc, ldr pc, [sp]...) excluded."""
    base = mn.split(".")[0]
    if _CALL_RE.match(mn):
        if not re.match(r"^[0-9a-f]+ <", ops):
            return True                              # blx rN
        return base not in ("bl", "blx")             # conditional call (blne ...)
    if base.startswith("bx") and ops != "lr":
        return True
    dest = ops.split(",")[0].strip()
    if dest == "pc" and not ops.replace(" ", "").startswith("pc,[sp]"):
        return True                                  # ldr/mov/add pc, ...
    return False


def _ends_path(mn, ops):
    if mn in ("bx",) and ops == "lr":
        return True
    if mn.startswith(("pop", "ldm")) and "pc" in ops:
        return True
    return False


def walk_guard_path(elf, insns, guard_calls):
    """Walk `insns` [(addr, text)] from the first instruction, following branches, and stop
    each path at the first call outside `guard_calls`. Two passes: the walk fixes the visit
    order; rendering then names every intra-function branch target by the visit index of the
    instruction it lands on (@k), so a branch to a different already-emitted instruction can
    never render the same."""
    index = {a: i for i, (a, _) in enumerate(insns)}
    order, visited, seq = [], set(), []  # seq: ("insn", addr) | ("join", addr) | ("block", addr)
    work = [insns[0][0]] if insns else []
    while work:
        i = index[work.pop(0)]
        if insns[i][0] in visited:
            continue
        seq.append(("block", insns[i][0]))
        while i < len(insns):
            addr, text = insns[i]
            if addr in visited:
                seq.append(("join", addr))
                break
            visited.add(addr)
            order.append(addr)
            seq.append(("insn", addr))
            mn, ops, _ = _split(text)
            m = re.match(r"^([0-9a-f]+) <([^>+]+)", ops)
            if _unfollowable(mn, ops):
                seq.append(("unfollowed", addr))
                break
            if _CALL_RE.match(mn):
                callee = m.group(2) if m else ops
                if callee not in guard_calls:
                    break
            elif _BRANCH_RE.match(mn) and m:
                target = int(m.group(1), 16)
                if target in index:
                    work.append(target)
                if mn.split(".")[0] in ("b", "bal"):
                    break
            elif _ends_path(mn, ops):
                break
            i += 1

    pos = {a: k for k, a in enumerate(order)}

    def label(addr):
        if addr not in index:
            return None
        return f"@{pos[addr]}" if addr in pos else "@unvisited"

    text_of = dict(insns)
    out = []
    for kind, addr in seq:
        if kind == "block":
            out.append(f"{label(addr)}:")
        elif kind == "join":
            out.append(f"-> {label(addr)}")
        elif kind == "unfollowed":
            out.append(f"!unfollowed {_norm(elf, text_of[addr], label)}")
        else:
            out.append(_norm(elf, text_of[addr], label))
    return out


def guard_path(elf_path, func=THREAD, guard_calls=GUARD_CALLS):
    """Normalized instructions reachable from `func` entry before the first post-guard call."""
    return walk_guard_path(Elf(elf_path), _disasm(elf_path)[func], guard_calls)


_REF_RE = re.compile(r"<([^>+:]+)\+0x[0-9a-f]+>")


def _referenced_objects(lines, elf):
    """Initialized data objects reachable from normalized instructions: named in a literal, or
    pointed to by a word of an object already reached (transitive closure). Used for both the
    pre-guard and the post-guard side."""
    out, work = set(), [n for l in lines for n in _REF_RE.findall(l)]
    while work:
        name = work.pop()
        if name in out or name not in elf.objects or not elf.has_file_bytes(name):
            continue
        out.add(name)
        work.extend(n for w in elf.object_words(name) for n in _REF_RE.findall(w))
    return out


def check_entry(ref_elf, new_elf):
    r, n = Elf(ref_elf), Elf(new_elf)
    rs, ns = r.norm_value(r.entry), n.norm_value(n.entry)
    return [] if rs == ns else [f"entry: {rs} != {ns}"]


def check(ref_elf, new_elf, post_guard=POST_GUARD):
    ref, new = normalized_functions(ref_elf), normalized_functions(new_elf)
    diffs = check_entry(ref_elf, new_elf)
    gr = guard_path(ref_elf) if THREAD in ref else []
    gn = guard_path(new_elf) if THREAD in new else []
    relf, nelf = Elf(ref_elf), Elf(new_elf)
    code = {n: b for n, b in ref.items() if n not in relf.objects}
    pre_by_func = {n: b for n, b in code.items() if n not in post_guard and n != THREAD}
    pre = _referenced_objects([l for b in pre_by_func.values() for l in b] + gr, relf)
    post = _referenced_objects([l for n, b in code.items() if n in post_guard or n == THREAD
                                for l in b], relf)
    data = [n for n in relf.objects if relf.has_file_bytes(n) and (n in pre or n not in post)]
    for name, body in ref.items():
        if name in post_guard or name == THREAD:
            continue
        if name in relf.objects:  # rodata the SDK .ld folds into .text: checked as data below
            continue
        if name not in new:
            # Dropped from the link (e.g. an SDK function only post-guard code called). Every
            # other pre-guard body is compared verbatim, so a pre-guard reference to it (call or
            # literal) would remain; only such a reference makes the drop a pre-guard change.
            ref_re = re.compile(rf"<{re.escape(name)}[+>]")
            if any(ref_re.search(l) for n, b in pre_by_func.items() if n != name for l in b) or \
                    any(ref_re.search(l) for l in gr):
                diffs.append(f"{name}: missing from new ELF")
            continue
        if body != new[name]:
            n = next((i for i, (a, b) in enumerate(zip(body, new[name])) if a != b),
                     min(len(body), len(new[name])))
            r = body[n] if n < len(body) else "<end>"
            w = new[name][n] if n < len(new[name]) else "<end>"
            diffs.append(f"{name}: insn {n}: ref '{r}' != new '{w}'")
    for name in sorted(data):
        if name not in nelf.objects:
            diffs.append(f"data {name}: missing from new ELF")
        elif relf.object_words(name) != nelf.object_words(name):
            diffs.append(f"data {name}: initial bytes differ")
    if THREAD in ref or THREAD in new:
        for line in gn:
            if line.startswith("!unfollowed"):
                diffs.append(f"{THREAD} (guard path): unfollowed control flow (gate cannot verify): "
                             f"'{line[len('!unfollowed '):]}' — review by hand")
        if gr != gn:
            n = next((i for i, (a, b) in enumerate(zip(gr, gn)) if a != b), min(len(gr), len(gn)))
            diffs.append(f"{THREAD} (guard path): step {n}: ref "
                         f"'{gr[n] if n < len(gr) else '<end>'}' != new "
                         f"'{gn[n] if n < len(gn) else '<end>'}'")
    return diffs


def new_functions(ref_elf, new_elf):
    return sorted(set(_disasm(new_elf)) - set(_disasm(ref_elf)))


def _main(argv):
    if len(argv) != 3:
        print("usage: preguard_check.py <ref.elf> <new.elf>", file=sys.stderr)
        return 2
    diffs = check(argv[1], argv[2])
    for f in new_functions(argv[1], argv[2]):
        print(f"info: new function {f}")
    for d in diffs:
        print(f"DIFF {d}")
    print("PASS: pre-guard code identical" if not diffs else f"FAIL: {len(diffs)} difference(s)")
    return 1 if diffs else 0


if __name__ == "__main__":
    sys.exit(_main(sys.argv))
