import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent


@pytest.mark.skipif(shutil.which("gcc") is None, reason="host gcc missing")
def test_flash_policy(tmp_path):
    exe = tmp_path / "test_flash_policy"
    subprocess.run(["gcc", "-std=c99", "-Wall", "-Wextra", "-Werror",
                    f"-I{ROOT / 'firmware/common'}", "-o", str(exe),
                    str(ROOT / "tests/c/test_flash_policy.c")], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    assert r.returncode == 0, r.stdout
