import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent


@pytest.mark.skipif(shutil.which("gcc") is None, reason="host gcc missing")
def test_launcher_version(tmp_path):
    exe = tmp_path / "test_launcher_version"
    subprocess.run(["gcc", "-std=c99", "-Wall", "-Wextra", "-Werror",
                    f"-I{ROOT / 'firmware/common'}", "-o", str(exe),
                    str(ROOT / "tests/c/test_launcher_version.c")], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout
