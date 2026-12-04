import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from tools.preguard_check import POST_GUARD, check, guard_path

ROOT = Path(__file__).resolve().parent.parent
REF = ROOT / "firmware/custom/reference/proven_slot0.elf"
SDK = Path(os.environ.get("FX3_INSTALL_PATH", Path.home() / "opt/fx3-sdk"))

needs_toolchain = pytest.mark.skipif(
    shutil.which("arm-none-eabi-gcc") is None or not SDK.exists(),
    reason="arm-none-eabi-gcc or FX3 SDK missing")


def build_variant(tmp_path, file, old, new):
    src = tmp_path / "firmware/custom"
    shutil.copytree(ROOT / "firmware/custom", src,
                    ignore=shutil.ignore_patterns("build", "reference"))
    shutil.copytree(ROOT / "firmware/common", tmp_path / "firmware/common")
    p = src / file
    text = p.read_text()
    assert text.count(old) == 1, f"{old!r} not unique in {file}"
    p.write_text(text.replace(old, new))
    subprocess.run(["make", "-s", "-C", str(src)], check=True, capture_output=True)
    return str(src / "build/lmc1_fw.elf")


@pytest.fixture(scope="module")
def current_build(tmp_path_factory):
    """The current tree, built as-is: the baseline for "post-guard edits are ignored", so those
    tests keep measuring the property even while a future transition makes the tree differ from
    proven_slot0.elf (as resident-fw did, spec 2026-12-01 §6)."""
    if shutil.which("arm-none-eabi-gcc") is None or not SDK.exists():
        pytest.skip("arm-none-eabi-gcc or FX3 SDK missing")
    return build_variant(tmp_path_factory.mktemp("cur"), "main.c", "#include \"spi_flash.h\"\n",
                         "#include \"spi_flash.h\"\n")


def test_identical_elf_passes():
    assert check(str(REF), str(REF), POST_GUARD) == []


def test_guard_path_covers_guard_calls():
    text = "\n".join(guard_path(str(REF)))
    for sym in ("CyU3PSysWatchDogConfigure", "SpiFlashInit", "SpiFlashSetSlotActive",
                "SpiFlashDeInit"):
        assert sym in text
    assert "0x4007f000" in text.lower()


@needs_toolchain
def test_preguard_change_detected(tmp_path):
    elf = build_variant(tmp_path, "spi_flash.c", "active ? 'C' : 0xFD;", "active ? 'C' : 0xFC;")
    diffs = check(str(REF), elf, POST_GUARD)
    assert diffs
    assert any("SpiFlashSetSlotActive" in d for d in diffs)


@needs_toolchain
def test_guard_condition_change_detected(tmp_path):
    elf = build_variant(tmp_path, "main.c",
                        "if (*(volatile uint8_t *)0x4007F000 == 1) {",
                        "if (*(volatile uint8_t *)0x4007F000 == 2) {")
    diffs = check(str(REF), elf, POST_GUARD)
    assert any("uvc_app_thread_entry" in d for d in diffs)


@needs_toolchain
def test_postguard_change_ignored(tmp_path, current_build):
    elf = build_variant(tmp_path, "main.c",
                        "if (*(volatile uint8_t *)0x4007F000 == 1) {",
                        "if (*(volatile uint8_t *)0x4007F000 == 1) {")  # sanity: identity rebuild
    assert check(current_build, elf, POST_GUARD) == []
    # a post-guard function the streaming thread does not inline (edits inlined into
    # uvc_app_thread_entry can move its stack frame, part of the pre-guard prologue)
    elf2 = build_variant(tmp_path / "b", "main.c", "if (g_reg_addr < 0x10 ||",
                         "if (g_reg_addr < 0x11 ||")
    assert check(current_build, elf2, POST_GUARD) == []


def test_cli_exit_code():
    r = subprocess.run([sys.executable, ROOT / "tools/preguard_check.py", REF, REF])
    assert r.returncode == 0


@needs_toolchain
def test_postguard_data_growth_ignored(tmp_path, current_build):
    """Adding a post-guard-only global moves the end of .bss (linker symbols used by the
    SDK startup) and the padding between functions; neither is a pre-guard code change."""
    elf = build_variant(tmp_path, "main.c",
                        "static void usb_event_cb(CyU3PUsbEventType_t evtype, uint16_t evdata)\n{\n",
                        "static volatile uint32_t g_usb_events[8];\n"
                        "static void usb_event_cb(CyU3PUsbEventType_t evtype, uint16_t evdata)\n{\n"
                        "    g_usb_events[evtype & 7u]++;\n")
    assert check(current_build, elf, POST_GUARD) == []


def test_sized_function_excludes_trailing_data():
    """objdump attributes every byte up to the next symbol to the last function; a function
    with an ELF size (e.g. a linker veneer before .text's unnamed rodata) ends at its size."""
    from tools.preguard_check import normalized_functions
    body = normalized_functions(str(REF))["__CyU3PVicSetupIntVectors_veneer"]
    assert body == ["ldr pc, =<CyU3PVicSetupIntVectors+0x0>", ".word <CyU3PVicSetupIntVectors+0x0>"]


def _fake(lines):
    """[(addr, objdump text)] for walk_guard_path; no pc-relative literals, so elf is unused."""
    return [(0x1000 + 4 * i, t) for i, t in enumerate(lines)]


def test_walk_distinguishes_branch_targets_inside_a_block():
    """Two walks whose only difference is WHERE a backward branch lands inside an already
    emitted fall-through block must not render identically."""
    from tools.preguard_check import walk_guard_path
    common = ["mov\tr0, #1", "mov\tr1, #2", "mov\tr2, #3", "cmp\tr0, #0"]
    a = _fake(common + ["bne\t1004 <f+0x4>", "bl\t2000 <post_guard_call>"])
    b = _fake(common + ["bne\t1008 <f+0x8>", "bl\t2000 <post_guard_call>"])
    assert walk_guard_path(None, a, set()) != walk_guard_path(None, b, set())


def test_walk_stops_at_first_post_guard_call():
    from tools.preguard_check import walk_guard_path
    insns = _fake(["bl\t3000 <SpiFlashInit>", "bl\t2000 <post_guard_call>", "mov\tr0, #9"])
    out = "\n".join(walk_guard_path(None, insns, {"SpiFlashInit"}))
    assert "SpiFlashInit" in out and "post_guard_call" in out and "#9" not in out


def test_walk_marks_unfollowable_control_flow():
    """Control flow the walk cannot follow must be reported, never silently end a path."""
    from tools.preguard_check import walk_guard_path
    cases = [
        "blne\t2000 <post_guard_call>",   # conditional call outside the guard set
        "ldr\tpc, [r3, r2, lsl #2]",      # jump table
        "bx\tr3",                         # computed branch
        "mov\tpc, r2",
        "blx\tr3",                        # indirect call
        "addls\tpc, pc, r0, lsl #2",
    ]
    for insn in cases:
        out = walk_guard_path(None, _fake(["mov\tr0, #1", insn, "mov\tr1, #2",
                                           "bl\t2000 <post_guard_call>"]), set())
        assert any(line.startswith("!unfollowed") for line in out), (insn, out)


def test_walk_returns_are_not_unfollowed():
    from tools.preguard_check import walk_guard_path
    for insn in ("bx\tlr", "pop\t{r4, pc}", "ldmfd\tsp!, {r4, pc}"):
        out = walk_guard_path(None, _fake(["mov\tr0, #1", insn]), set())
        assert not any(line.startswith("!unfollowed") for line in out), (insn, out)


def test_check_fails_on_unfollowed_guard_path(monkeypatch):
    """Even if both ELFs have the same unfollowable instruction, Gate A must fail."""
    import tools.preguard_check as pc
    monkeypatch.setattr(pc, "normalized_functions", lambda elf: {pc.THREAD: []})
    monkeypatch.setattr(pc, "guard_path", lambda elf, *a, **k: ["@0:", "!unfollowed bx r3"])
    diffs = pc.check(str(REF), str(REF), pc.POST_GUARD)
    assert any("unfollowed" in d for d in diffs)


@needs_toolchain
def test_preguard_data_change_detected(tmp_path, current_build):
    """g_sensor's initializer (.data) is read by the Sensor* functions, which run before the
    guard is relevant (they are not POST_GUARD): its initial bytes are pre-guard state."""
    elf = build_variant(tmp_path, "sensor_mt9v024.c", ".frame_interval_100ns = 86956,",
                        ".frame_interval_100ns = 86957,")
    diffs = check(current_build, elf, POST_GUARD)
    assert any(d.startswith("data g_sensor") for d in diffs), diffs


@needs_toolchain
def test_postguard_data_change_ignored(tmp_path, current_build):
    """USB string descriptors are only referenced after the guard (USB setup in the app)."""
    elf = build_variant(tmp_path, "usb_desc.c", "0x2e, 0x03, 0x4c, 0x00", "0x2e, 0x03, 0x58, 0x00")
    assert check(current_build, elf, POST_GUARD) == []


def test_entry_symbol_checked(tmp_path):
    import struct
    from tools.preguard_check import Elf
    data = bytearray(REF.read_bytes())
    other = Elf(str(REF)).objects
    funcs = sorted(a for a, sz, n in Elf(str(REF)).symbols if n == "SpiFlashInit")
    struct.pack_into("<I", data, 0x18, funcs[0])
    patched = tmp_path / "patched.elf"
    patched.write_bytes(bytes(data))
    diffs = check(str(REF), str(patched), POST_GUARD)
    assert any(d.startswith("entry") for d in diffs), diffs
    assert other  # sanity: the reader parsed objects



def _file_offset(elf_bytes, addr):
    import struct
    shoff, = struct.unpack_from("<I", elf_bytes, 0x20)
    shentsize, shnum = struct.unpack_from("<HH", elf_bytes, 0x2E)
    for i in range(shnum):
        sh = struct.unpack_from("<10I", elf_bytes, shoff + i * shentsize)
        typ, flags, a, off, size = sh[1], sh[2], sh[3], sh[4], sh[5]
        if flags & 2 and typ != 8 and a <= addr < a + size:
            return off + addr - a
    raise ValueError(hex(addr))


def test_unreferenced_initialized_data_compared(tmp_path):
    """ThreadX reaches _tx_timer_priority by base + offset (no literal names it): an object no
    code names must still be compared, or SDK init state could change unseen."""
    from tools.preguard_check import Elf
    data = bytearray(REF.read_bytes())
    addr, _ = Elf(str(REF)).objects["_tx_timer_priority"]
    data[_file_offset(data, addr)] ^= 0x01
    patched = tmp_path / "patched.elf"
    patched.write_bytes(bytes(data))
    diffs = check(str(REF), str(patched), POST_GUARD)
    assert "data _tx_timer_priority: initial bytes differ" in diffs, diffs


def _frame_insn(elf):
    return next(l for l in guard_path(elf) if l.startswith("sub sp, sp"))


@needs_toolchain
def test_app_main_edit_ignored_against_split_build(tmp_path, current_build):
    """After the guard/app_main split, an edit inside the streaming loop must not move the
    entry's stack frame (the pre-split build inlined the loop into uvc_app_thread_entry)."""
    elf = build_variant(tmp_path, "main.c", "g_prod_count++;",
                        "{ volatile uint32_t dbg[16]; dbg[g_prod_count & 15u] = 1u; }\n"
                        "                g_prod_count++;")
    assert check(current_build, elf, POST_GUARD) == []
    assert _frame_insn(elf) == _frame_insn(current_build)


def test_branch_target_label_choice_ignored():
    """objdump labels a branch target with any local symbol at that address (e.g. the linker's
    __ARM_grp_.debug_frame$N markers, which shift when unrelated library objects drop out). The
    gate resolves targets through the ELF's FUNC/OBJECT symbols instead, so only the address
    decides."""
    from tools.preguard_check import Elf, _norm
    elf = Elf(str(REF))
    a = _norm(elf, "beq\t23a4 <_tx_thread_vectored_context_save+0x20>")
    b = _norm(elf, "beq\t23a4 <__ARM_grp_.debug_frame$14+0x18>")
    assert a == b == "beq <_tx_thread_vectored_context_save+0x20>"
    assert _norm(elf, "beq\t23a8 <x>") != a


def _fake_check(monkeypatch, ref, new):
    import tools.preguard_check as pc
    funcs = {str(REF): ref, "new": new}
    monkeypatch.setattr(pc, "normalized_functions", lambda elf: funcs[elf])
    monkeypatch.setattr(pc, "guard_path", lambda elf, *a, **k: [])
    monkeypatch.setattr(pc, "check_entry", lambda a, b: [])
    monkeypatch.setattr(pc, "Elf", lambda p: type("E", (), {"objects": {}})())
    return pc.check(str(REF), "new", {"post"})


def test_function_dropped_with_only_post_guard_callers_ok(monkeypatch):
    """An SDK function only post-guard code called (CyU3PGpifRegisterCallback once app_main
    switched to the SM interrupt callback) drops out of the link: not a pre-guard change."""
    ref = {"pre": ["bl <Kept>"], "Kept": ["bx lr"], "post": ["bl <Gone>"], "Gone": ["bx lr"]}
    new = {"pre": ["bl <Kept>"], "Kept": ["bx lr"], "post": []}
    assert _fake_check(monkeypatch, ref, new) == []


def test_function_dropped_with_pre_guard_reference_fails(monkeypatch):
    ref = {"pre": ["bl <Gone+0x4>"], "Gone": ["bx lr"]}
    new = {"pre": ["bl <Gone+0x4>"]}
    assert any("Gone: missing" in d for d in _fake_check(monkeypatch, ref, new))


def test_function_dropped_with_literal_pre_guard_reference_fails(monkeypatch):
    ref = {"pre": ["ldr r0, =<Gone+0x0>"], "Gone": ["bx lr"]}
    new = {"pre": ["ldr r0, =<Gone+0x0>"]}
    assert any("Gone: missing" in d for d in _fake_check(monkeypatch, ref, new))


def test_dropped_function_own_branches_do_not_count(monkeypatch):
    ref = {"post": ["bl <Gone>"], "Gone": ["bne <Gone+0x8>", "bx lr"]}
    assert _fake_check(monkeypatch, ref, {"post": []}) == []
