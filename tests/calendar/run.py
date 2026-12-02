"""Run calendar tests using Python 3, a host C compiler and the store NVS double."""

import os
from pathlib import Path
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MAIN = HERE.parents[1] / "main"
STORE = HERE.parent / "store"


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="dash-calendar-") as temp:
        binary = Path(temp) / ("calendar-tests.exe" if os.name == "nt" else "calendar-tests")
        subprocess.run([
            os.environ.get("CC", "gcc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-I", STORE / "include", "-I", MAIN, MAIN / "calendar.c",
            STORE / "mock_platform.c", HERE / "test_calendar.c", "-o", binary,
        ], cwd=temp, check=True)
        for phase in ("import", "reboot"):
            subprocess.run([binary, phase], cwd=temp, check=True)
