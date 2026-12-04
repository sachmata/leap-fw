import hashlib
import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent
SDK = Path(os.environ.get("FX3_INSTALL_PATH", Path.home() / "opt/fx3-sdk"))
FW = ROOT / "firmware/custom"
ELF = FW / "build/lmc1_fw.elf"

# spi_flash.c holds pre-guard code (SpiFlashInit/SetSlotActive/DeInit): it must stay
# byte-identical to the Gate A reference build (spec 2026-12-01-resident-fw §5.1).
SPI_FLASH_C_SHA256 = "663a872cc7838370041f2e94437b9019eddda6eb1150203c25a3131e34280fc0"


@pytest.fixture(scope="module")
def built():
    if shutil.which("arm-none-eabi-gcc") is None or not SDK.exists():
        pytest.skip("arm-none-eabi-gcc or FX3 SDK missing")
    subprocess.run(["make", "-s", "-C", str(FW)], check=True, capture_output=True)
    return ELF


def _nm(elf):
    out = subprocess.run(["arm-none-eabi-nm", str(elf)], capture_output=True, text=True,
                         check=True).stdout
    return {l.split()[-1] for l in out.splitlines() if l.strip()}


def test_spi_flash_c_unchanged():
    assert hashlib.sha256((FW / "spi_flash.c").read_bytes()).hexdigest() == SPI_FLASH_C_SHA256


def test_fast_flash_linked_and_legacy_kept(built):
    syms = _nm(built)
    for s in ("FastFlashErase", "FastFlashProgram", "FastFlashRead", "FastFlashProgramByte",
              "SpiFlashEraseSlot", "SpiFlashWriteStreamWord"):
        assert s in syms, s


def test_legacy_flash_magics_retired(built):
    text = subprocess.run(["arm-none-eabi-objcopy", "-O", "binary", "--only-section=.text",
                           str(built), "/dev/stdout"], capture_output=True, check=True).stdout
    for magic in (0xE2817DA6, 0x91F15151):
        assert magic.to_bytes(4, "little") not in text, hex(magic)


def test_protocol_constants():
    h = (ROOT / "firmware/common/launcher_proto.h").read_text()
    want = {"VREQ_FLASH_ERASE": "0xE4u", "VREQ_FLASH_WRITE": "0xE5u", "VREQ_FLASH_READ": "0xE6u",
            "VREQ_FLASH_COMMIT": "0xE7u", "VREQ_DEV_RESET": "0xE8u", "LAUNCHER_VERSION_LO": "0x03u"}
    for name, val in want.items():
        assert re.search(rf"#define\s+{name}\s+{val}\b", h), name


def test_jump_to_loader_hygiene(built):
    """Loader handover: GPIO block off and WDT1 (OS tick) stopped before interrupts are masked."""
    out = subprocess.run(["arm-none-eabi-objdump", "-d", "--no-show-raw-insn", str(built)],
                         capture_output=True, text=True, check=True).stdout
    body = out.split("<jump_to_loader>:\n", 1)[1].split("\n\n", 1)[0]
    calls = re.findall(r"\bbl\s+[0-9a-f]+ <([^>]+)>", body)
    assert "CyU3PGpioDeInit" in calls, calls
    assert calls.index("CyU3PGpioDeInit") < calls.index("CyU3PVicDisableAllInterrupts")
    # GCTLAON->watchdog_cs: literal 0xe0050014, or base 0xe0050000 + #20; WDT1 off = MODE1 bits
    assert (re.search(r"\.word\s+0xe0050014", body) or
            (re.search(r"\.word\s+0xe0050000", body) and "#20]" in body)), "watchdog_cs not used"
    assert "#768" in body, "WDT1 disable mask (0x300) not set"


def _calls(built, func):
    """Call targets of `func` (bl, and b tail calls) plus those of its static callees one level
    down (helpers may or may not be inlined)."""
    out = subprocess.run(["arm-none-eabi-objdump", "-d", "--no-show-raw-insn", str(built)],
                         capture_output=True, text=True, check=True).stdout
    bodies = dict(re.findall(r"<([^>]+)>:\n(.*?)(?:\n\n|\Z)", out, re.S))
    call = r"\bbl?\s+[0-9a-f]+ <([^>+]+)>"  # bl, or b as a tail call (in-function: <f+0x..>)
    direct = re.findall(call, bodies[func])
    nested = [c for d in direct if d in bodies and not d.startswith(("Cy", "_tx"))
              for c in re.findall(call, bodies[d])]
    return set(direct) | set(nested)


def test_erase_poll_yields_cpu(built):
    """A block erase takes ~0.7 s: its ready-poll must sleep, not busy-wait, so the app thread
    (same priority, no time slicing) keeps running and feeding the watchdog. Page programming
    (~1 ms) keeps the tight busy poll."""
    assert "_tx_thread_sleep" in _calls(built, "FastFlashErase")
    assert "_tx_thread_sleep" not in _calls(built, "FastFlashProgram")


def test_ctrl_thread_backs_off_on_event_error(built):
    """If CyU3PEventGet fails (e.g. before CyU3PEventCreate on a Slot 0 boot) the ctrl thread must
    sleep, not spin at the app thread's priority."""
    assert "_tx_thread_sleep" in _calls(built, "uvc_ctrl_thread_entry")


def test_eof_gate_runs_in_isr(built):
    """End-of-frame wrap-up and gate reopen run in the GPIF SM interrupt, not in the PIB thread
    (CyU3PGpifRegisterCallback), whose latency overran mode 4's 150 us vblank (capture started
    mid-row, frames short by < 1 row), and take no DMA channel mutex."""
    app = _calls(built, "app_main")
    assert "CyU3PGpifRegisterSMIntrCallback" in app
    assert "CyU3PGpifRegisterCallback" not in app
    isr = _calls(built, "gpif_sm_isr")
    assert "CyU3PDmaSocketSetWrapUp" in isr and "CyU3PGpifControlSWInput" in isr
    assert not isr & {"CyU3PDmaMultiChannelSetWrapUp", "_tx_mutex_get", "_txe_mutex_get"}, isr


def test_connects_superspeed():
    """USB 3 (5000M) when the port and cable carry it; the FX3 falls back to USB 2 otherwise.
    Stock v1.7.0 has the same SS descriptors but connects with ssEnable = 0."""
    src = (FW / "main.c").read_text()
    assert re.search(r"CyU3PConnectState\(CyTrue,\s*CyTrue\)", src)
    assert not re.search(r"CyU3PConnectState\(CyTrue,\s*CyFalse\)", src)


def test_stream_cleanup_sends_erdy_at_superspeed(built):
    """At SS, SetEpNak(ep, CyFalse) only clears the forced NRDY; a host that polled during the
    cleanup waits for an ERDY until its transfers time out (1 s lost, then a bad frame)."""
    calls = _calls(built, "stream_ep_cleanup")
    assert {"CyU3PUsbSendErdy", "CyU3PUsbGetSpeed"} <= calls, calls


def test_uvcflash_builds():
    if shutil.which("gcc") is None or shutil.which("pkg-config") is None:
        pytest.skip("gcc/pkg-config missing")
    flags = subprocess.run(["pkg-config", "--cflags", "--libs", "libusb-1.0"],
                           capture_output=True, text=True, check=True).stdout.split()
    subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", f"-I{ROOT / 'firmware/common'}",
                    "-o", "/dev/null", str(ROOT / "tools/uvcflash.c"), *flags], check=True)


def _sizes(elf):
    out = subprocess.run(["arm-none-eabi-nm", "-S", str(elf)], capture_output=True, text=True,
                         check=True).stdout
    return {p[-1]: int(p[1], 16) for p in (l.split() for l in out.splitlines()) if len(p) == 4}


def test_xu_controls_handled(built):
    """XU 6 replies come from the geometry getter and a buffer that holds the 156-byte block."""
    assert "SensorGetGeometry" in _calls(built, "uvc_ctrl_thread_entry")
    assert _sizes(built).get("g_xu_buf", 0) >= 156


def test_frame_clock_used(built):
    """PTS and footer time come from frame_clock_now (OS tick + WDT1 counter), once per frame."""
    assert "frame_clock_now" in _nm(built)
    assert "_tx_time_get" in _calls(built, "frame_clock_now")   # CyU3PGetTime() is a macro
    assert "frame_clock_now" in _calls(built, "uvc_app_thread_entry")   # first frame / after resync
    assert "frame_clock_now" in _calls(built, "gpif_sm_isr")            # frame end, in the ISR
