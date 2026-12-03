"""Run the store regression with GCC or MSVC (use a VS developer prompt for cl)."""

import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
MAIN = HERE.parents[1] / "main"

def legacy20_files(directory, padded=False, misclassified_indices=False):
    """Frozen Xtensa offsets from the 20/20 firmware. No current C types or encoders."""
    cfg = bytearray(1644)
    pf = bytearray(2112 if padded else 2107)
    quotes = bytearray(43 * 256)
    symbols = ["sh000001", "sz399001", "sz399006"]
    for i in range(20):
        symbols.append(f"sz{1003 + i:06d}")
    for i in range(20):
        symbols.append(f"sh{600043 + i:06d}")
    if misclassified_indices:
        symbols[27], symbols[36] = "sh000852", "sz399300"
    struct.pack_into("<I", cfg, 0, 375)
    struct.pack_into("<B3x6IHH4BI", cfg, 1604, 20, 2, 2, 3, 2, 0, 1, 3, 600, 77, 1, 1, 1, 2)
    struct.pack_into("<I", pf, 0, 492)
    struct.pack_into("<B7xqBBB", pf, 2088, 20, 98765432123, 1, 3, 2)
    if padded:
        pf[2105:] = b"\xa5" * 7
    for i, symbol in enumerate(symbols):
        if i >= 3:
            pos = i >= 23
            buf = pf if pos else cfg
            off = 8 + (i - 23) * 104 if pos else 4 + (i - 3) * 80
            name = (f"旧名{i:02d}" + "A" * 55).encode()
            assert len(name) == 63
            struct.pack_into("<10s64s2xI", buf, off, symbol.encode(), name, (0, 2, 3)[i % 3])
            if pos:
                struct.pack_into("<qqq", buf, off + 80, 100000000 - i, -999999990 + i, 4102444800 - i)
        t = 1740000000 + i
        struct.pack_into("<10s12s2xqq27d", quotes, 256 * i, symbol.encode(), b"legacy-feed", t, t + 7,
                         *(100 + i + field / 8 for field in range(27)))
    for key, value in (("cfg_v1", cfg), ("pos_v1", pf), ("quotes_v1", quotes)):
        (directory / ("dashboard." + key)).write_bytes(value)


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
    "positions, precise zero/negative costs and view preferences survive reboot": (
        "positions", "verify-positions"),
    "independent revisions, portfolio CAS and new edge page": (
        "positions", "portfolio-cas", "verify-portfolio-cas"),
    "portfolio bounds, duplicates, labels and disguised indices": (
        "positions", "invalid-positions", "verify-positions"),
    "manual entries can use unfamiliar security code ranges": ("manual-positions",),
    "portfolio rollback on NVS open failure": ("positions", "pf-open-fails", "verify-positions"),
    "portfolio rollback on NVS set failure": ("positions", "pf-set-fails", "verify-positions"),
    "portfolio rollback on commit failure and unrelated checkpoint": (
        "positions", "pf-commit-fails", "verify-positions"),
    "selector failure leaves the older active bank": ("positions", "selector-fails", "verify-selector-rollback"),
    "documented NVS REMOVE_FAILED protects the published bank until remount": (
        "positions", "selector-remove-fails", "verify-empty-after-cut"),
    "power cut before durable portfolio commit": ("positions", "cut-before-commit", "verify-positions"),
    "power cut after portfolio commit, before RAM update": (
        "positions", "cut-after-commit", "verify-empty-after-cut"),
    "watch and position references, late quotes and boot-time pruning": (
        "positions", "joint-tracking", "verify-joint"),
    "remove and immediately re-add via watchlist before power loss": (
        "positions", "readd", "verify-readd-no-quote"),
    "failed prune checkpoint before re-add can be retried": (
        "positions", "readd-fails-retry", "verify-readd-no-quote"),
    "add via positions after a failed boot-time prune": (
        "prune", "add-after-boot-prune-fails", "verify-added-after-prune"),
    "30 watch + 30 positions + 3 indices survive reboot; 31 and 41 rejected": ("full-union", "verify-full-union"),
    "price-only generation excludes fetched time, order book and repeats": ("generations",),
    "old cfg_v1 layout and 23-slot quote migration": ("legacy-fixtures", "verify-legacy", "verify-legacy"),
    "deployed 20/20 settings, 2107-byte positions, 43-slot depth": ("legacy20-modes", "legacy20-modes"),
    "deployed 20/20 settings, 2112-byte padded positions, 43-slot depth": ("legacy20-padding", "legacy20-padding"),
    "2107-byte positions skip misclassified indices and keep the account": ("legacy20-indices-modes",) * 2,
    "2112-byte positions skip misclassified indices and keep the account": ("legacy20-indices-padding",) * 2,
    "failed migration preserves old flash and retries on next boot": (
        "legacy-fixtures", "migration-fails", "verify-legacy"),
    "WIP position padding cannot invalidate holdings": (
        "wip-padding", "verify-wip", "verify-upgraded-positions"),
    "WIP padding resembling valid preferences resets to defaults": (
        "wip-plausible-padding", "verify-wip", "verify-upgraded-positions"),
    "truncated snapshot with 22 whole slots is rejected": ("short-quotes", "verify-short-quotes"),
    "malformed stored privacy flag discards the invalid portfolio": (
        "positions", "bad-pos-flag", "verify-bad-pos"),
    "disguised index in stored portfolio cannot retain a quote": ("positions", "bad-pos-index", "verify-bad-pos"),
    "truncated portfolio preserves the independent config": ("positions", "short-pos", "verify-bad-pos"),
    "transient portfolio read error preserves the last quote on flash": (
        "positions", "boot-read-error", "verify-positions"),
    "failed checkpoint leaves the old durable quote": ("positions", "checkpoint-set-fails", "verify-positions"),
    "dirty generation retries checkpoint without another put": (
        "positions", "checkpoint-retry", "verify-retried-quote"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=os.environ.get("CC"), help="C compiler (defaults to CC, gcc, then cl)")
    args = parser.parse_args()
    cc = shutil.which(args.cc) if args.cc else shutil.which("gcc") or shutil.which("cl")
    if not cc:
        parser.error(f"C compiler unavailable: {args.cc or 'gcc/cl'}")
    with tempfile.TemporaryDirectory(prefix="dash-store-") as temp:
        root = Path(temp)
        binary = root / ("store-tests.exe" if os.name == "nt" else "store-tests")
        sources = [MAIN / "store.c", MAIN / "market_parse.c", MAIN / "calendar.c",
                   HERE / "mock_platform.c", HERE / "test_store.c"]
        if Path(cc).stem.lower() == "cl":
            cmd = [cc, "/nologo", "/std:c11", "/utf-8", "/W4", "/WX", "/D_CRT_SECURE_NO_WARNINGS",
                   f"/FI{HERE / 'msvc_time.h'}", f"/I{HERE / 'include'}", f"/I{MAIN}", *sources, f"/Fe:{binary}"]
        else:
            cmd = [cc, "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-Wall", "-Wextra", "-Werror",
                   "-I", HERE / "include", "-I", MAIN, *sources, "-lm", "-o", binary]
        build = subprocess.run(cmd, cwd=root)
        if build.returncode:
            return build.returncode
        failures = 0
        for index, (case, steps) in enumerate(CASES.items()):
            disk = root / str(index)
            disk.mkdir()
            if steps[0].startswith("legacy20-"):
                legacy20_files(disk, padded=steps[0].endswith("-padding"),
                               misclassified_indices="-indices-" in steps[0])
            elif steps[0] != "legacy-fixtures":
                steps = ("seed", *steps)
            for step in steps:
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
