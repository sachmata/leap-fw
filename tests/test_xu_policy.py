import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent


@pytest.mark.skipif(shutil.which("gcc") is None, reason="host gcc missing")
@pytest.mark.parametrize("name", ["test_sensor_window", "test_uvc_xu", "test_frame_meta", "test_stream_ctl"])
def test_c_policy(tmp_path, name):
    exe = tmp_path / name
    subprocess.run(["gcc", "-std=c99", "-Wall", "-Wextra", "-Werror",
                    f"-I{ROOT / 'firmware/common'}", "-o", str(exe),
                    str(ROOT / f"tests/c/{name}.c")], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout
