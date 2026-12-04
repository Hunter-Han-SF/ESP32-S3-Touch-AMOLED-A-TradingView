"""Build the installed ESP-IDF NVS page/storage/GC sources with native GCC/Clang.

Run: python tests/store/nvs_stress.py --idf /path/to/esp-idf
Only the partition I/O, RTOS and default partition glue are supplied by the host.
"""

import argparse
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MAIN = HERE.parents[1] / "main"
legacy20_files = runpy.run_path(str(HERE / "run.py"))["legacy20_files"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--idf", type=Path, default=os.environ.get("IDF_PATH"))
    parser.add_argument("--all-cuts", action="store_true", help="remount and retry every program/erase boundary in all 128 rounds")
    parser.add_argument("--cc", default="gcc")
    parser.add_argument("--cxx", default="g++")
    args = parser.parse_args()
    if not args.idf:
        parser.error("set IDF_PATH or pass --idf")
    components = args.idf.resolve() / "components"
    nvs = components / "nvs_flash"
    with tempfile.TemporaryDirectory(prefix="dashboard-real-nvs-") as temp:
        build = Path(temp)
        # Headers unused by the host variants, or small platform-only definitions.
        for header, text in {
            "sdkconfig.h": "", "esp_heap_caps.h": "", "esp_partition.h": "",
            "spi_flash_mmap.h": "#define SPI_FLASH_SEC_SIZE 4096\n"
                                "#define ESP_ERR_FLASH_OP_FAIL (ESP_ERR_FLASH_BASE + 1)\n",
            "esp_log.h": '#include <stdio.h>\n#define ESP_LOGD(...) ((void)0)\n'
                         '#define ESP_LOGW(tag, ...) do { fprintf(stderr, __VA_ARGS__); fputc(10, stderr); } while (0)\n',
            "nvs_flash.h": '#include "esp_err.h"\nesp_err_t nvs_flash_init(void);\n',
        }.items():
            (build / header).write_text(text, encoding="utf-8")
        includes = [build, nvs / "include", nvs / "src", nvs / "private_include",
                    components / "esp_common/include", components / "esp_rom/include",
                    HERE / "include", MAIN]
        flags = [f"-I{path}" for path in includes] + ["-O2", "-DNO_DEBUG_STORAGE"]
        src = nvs / "src"
        sources = [src / (stem + ".cpp") for stem in (
            "nvs_types", "nvs_item_hash_list", "nvs_page", "nvs_pagemanager", "nvs_storage")]
        sources += [components / "esp_rom/linux/esp_rom_crc.c", MAIN / "calendar.c"]

        def compile_object(path, directory):
            obj = directory / (path.stem + ".o")
            if path.suffix == ".cpp":
                compiler = [args.cxx, "-std=gnu++17", "-include", HERE / "nvs_host_compat.h"]
            else:
                compiler = [args.cc, "-std=gnu11"]
            subprocess.run([*compiler, f"-I{directory}", *flags, "-c", path, "-o", obj], cwd=build, check=True)
            return obj

        common = [compile_object(path, build) for path in sources]

        def link_store(directory, source):
            binary = directory / ("nvs-stress.exe" if os.name == "nt" else "nvs-stress")
            objects = [compile_object(source, directory), compile_object(HERE / "nvs_stress.cpp", directory)]
            subprocess.run([args.cxx, *common, *objects, "-o", binary], cwd=build, check=True)
            return binary

        binary = link_store(build, MAIN / "store.c")
        comparison = build / "capacity40"
        comparison.mkdir()
        header = (MAIN / "dashboard.h").read_text(encoding="utf-8")
        for macro in ("DASH_WATCH_MAX", "DASH_POS_MAX"):
            original = f"#define {macro} 30\n"
            assert original in header, f"revisit 30 vs 40 comparison for {macro}"
            header = header.replace(original, f"#define {macro} 40\n")
        (comparison / "dashboard.h").write_text(header, encoding="utf-8")
        # Keep quoted includes of dashboard.h on the same capacity as the copied store.
        for name in ("store.c", "portfolio_summary.h"):
            (comparison / name).write_bytes((MAIN / name).read_bytes())
        binary40 = link_store(comparison, comparison / "store.c")

        legacy20_files(build)
        for program, step in ((binary, "baseline"), (binary, "seed-legacy"), (binary40, "capacity40"),
                              (binary, "upgrade"), (binary, "all-cuts" if args.all_cuts else "stress"),
                              (binary, "reboot")):
            subprocess.run([program, step], cwd=build, check=True)
        cuts = sorted(build.glob("cut-*.bin"))
        for cut in cuts:
            subprocess.run([binary, "resume", cut], cwd=build, check=True)
        print(f"Store API cold restart and full retry from {len(cuts)} publication-boundary images", flush=True)


if __name__ == "__main__":
    main()
