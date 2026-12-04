import os
import shutil
import subprocess
from pathlib import Path

import pytest

from tools.fx3img import parse_img, sections_within, stage1_accepts

ROOT = Path(__file__).resolve().parent.parent
SDK = Path(os.environ.get("FX3_INSTALL_PATH", Path.home() / "opt/fx3-sdk"))
IMG = ROOT / "firmware/loader/build/loader.img"


@pytest.fixture(scope="module")
def loader_img():
    if shutil.which("arm-none-eabi-gcc") is None or not SDK.exists():
        pytest.skip("arm-none-eabi-gcc or FX3 SDK missing")
    subprocess.run(["make", "-s", "-C", str(ROOT / "firmware/loader")], check=True)
    return IMG.read_bytes()


def test_loader_sections_in_window(loader_img):
    img = parse_img(loader_img)
    assert sections_within(img, [(0x40068000, 0x40070000)]) == []
    assert img.checksum_ok
    assert 0x40068000 <= img.entry < 0x40070000


def test_loader_never_mapped_over_stage1(loader_img):
    ok, reason = stage1_accepts(loader_img)
    assert ok, reason


def test_loader_arms_own_watchdog(loader_img):
    """CyFx3BootWatchdogClear is a no-op unless CyFx3BootWatchdogConfigure set a period, and
    CyFx3BootDeviceInit sets one only when WDT_CS bit 31 is clear. main() must arm 30 s itself
    so its clears keep the loader alive (and a hang still resets into stock)."""
    out = subprocess.run(["arm-none-eabi-objdump", "-d", str(ROOT / "firmware/loader/build/loader.elf")],
                         capture_output=True, text=True, check=True).stdout
    main = out.split("<main>:", 1)[1].split("\n\n", 1)[0]
    assert "bl" in main and "<CyFx3BootWatchdogConfigure>" in main
    assert main.index("<CyFx3BootDeviceInit>") < main.index("<CyFx3BootWatchdogConfigure>")
    assert "0x00007530" in main or "#30000" in main


def test_loader_disables_watchdog_before_jump(loader_img):
    """A RAM-loaded stock image never clears the watchdog, so the loader's 30 s period would
    reset it mid-flash (measured: stock-from-RAM rebooted within ~30 s). The jump path must
    call CyFx3BootWatchdogConfigure(CyFalse, ...) after the last configure/clear and before
    CyFx3BootJumpToProgramEntry. Our own app re-arms its guard first thing."""
    out = subprocess.run(["arm-none-eabi-objdump", "-d", str(ROOT / "firmware/loader/build/loader.elf")],
                         capture_output=True, text=True, check=True).stdout
    main = out.split("<main>:", 1)[1].split("\n\n", 1)[0].splitlines()
    jump = next(i for i, l in enumerate(main) if "<CyFx3BootJumpToProgramEntry>" in l)
    cfg = max(i for i, l in enumerate(main[:jump]) if "<CyFx3BootWatchdogConfigure>" in l)
    assert not any("<CyFx3BootWatchdogClear>" in l for l in main[cfg:jump])
    assert any("<CyFx3BootUsbConnect>" in l for l in main[:cfg])
    # exactly two configures in main: arm 30 s at start, disable before the jump
    assert sum("<CyFx3BootWatchdogConfigure>" in l for l in main) == 2
    assert jump - cfg <= 3, main[cfg:jump + 1]
