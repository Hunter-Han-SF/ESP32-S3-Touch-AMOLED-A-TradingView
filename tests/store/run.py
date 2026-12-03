"""Run with python tests/store/run.py. Requires Python 3 and GCC on PATH."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
MAIN = HERE.parents[1] / "main"

# Each step runs in a new process. Only committed mock NVS files survive.
CASES = {
    "settings CAS and reboot": ("cas", "verify-cas"),
    "refresh intervals survive reboot": (
        "refresh 30 1", "refresh 1 10", "refresh 10 3", "refresh 3 5", "refresh 5 30"),
    "duplicate symbol and invalid setting": ("invalid-config", "verify-config"),
    "settings rollback on set failure": ("set-fails", "verify-rollback"),
    "settings rollback on commit failure": ("commit-fails", "verify-rollback"),
    "settings rollback across unrelated checkpoint": (
        "commit-fails-then-checkpoint", "verify-checkpoint-rollback"),
    "Tencent asset fields and restored snapshot": ("save-tencent", "restore-tencent"),
    "Sina asset fields and restored snapshot": ("save-sina", "restore-sina"),
    "provider timestamp at +120 and +121 seconds": ("timestamp-boundary",),
    "cross-provider stale, equal and newer quotes": ("quote-order",),
    "zero timestamp and nonpositive or nonfinite price": ("invalid-quote",),
    "pruning in RAM and on boot from old snapshot": ("prune", "verify-pruned"),
    "checkpoint after live pruning, then re-add": ("prune-checkpoint-readd", "verify-readded"),
    "checkpoint after boot-time pruning, then re-add": (
        "prune", "checkpoint-and-readd", "verify-readded"),
}


def main():
    with tempfile.TemporaryDirectory(prefix="dash-store-") as temp:
        root = Path(temp)
        binary = root / ("store-tests.exe" if os.name == "nt" else "store-tests")
        build = subprocess.run([
            os.environ.get("CC", "gcc"), "-std=c11", "-D_POSIX_C_SOURCE=200809L",
            "-Wall", "-Wextra", "-Werror", "-I", HERE / "include", "-I", MAIN,
            MAIN / "store.c", MAIN / "market_parse.c", MAIN / "calendar.c",
            HERE / "mock_platform.c", HERE / "test_store.c", "-lm", "-o", binary,
        ], cwd=root)
        if build.returncode:
            return build.returncode
        failures = 0
        for index, (case, steps) in enumerate(CASES.items()):
            disk = root / str(index)
            disk.mkdir()
            for step in ("seed", *steps):
                result = subprocess.run([binary, *step.split()], cwd=disk, capture_output=True)
                if result.returncode:
                    print(f"FAIL  {case} [{step}, exit {result.returncode}]", flush=True)
                    sys.stdout.buffer.write(result.stdout + result.stderr)
                    sys.stdout.flush()
                    failures += 1
                    break
            else:
                print(f"PASS  {case}", flush=True)
        print(f"{len(CASES) - failures} passed, {failures} failed")
        return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
