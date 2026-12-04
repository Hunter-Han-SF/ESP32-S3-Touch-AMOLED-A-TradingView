"""Exercise the 480x480 firmware UI with real LVGL, CMake and Ninja.

The default uses the project's managed LVGL component. To use an existing checkout:
    python -I tests/ui/run.py --lvgl-dir path/to/lvgl --frames build/ui-frames
On Windows use an x64 Visual Studio developer prompt (CC=cl, CXX=cl) or MinGW GCC.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--frames', type=Path, help='Directory for 480x480 RGB framebuffer captures')
    parser.add_argument('--lvgl-dir', type=Path, help='Extracted LVGL source directory containing lvgl.h')
    args = parser.parse_args()
    source = Path(__file__).resolve().parent
    capture = []
    if args.frames:
        args.frames.mkdir(parents=True, exist_ok=True)
        capture = [args.frames.resolve()]
    with tempfile.TemporaryDirectory(prefix='dashboard-ui-') as tmp:
        work = Path(tmp)
        build = work / 'build'
        configure = ['cmake', '-G', 'Ninja', '-S', source, '-B', build, '-DCMAKE_BUILD_TYPE=Debug']
        if args.lvgl_dir:
            configure.append(f'-DLVGL_DIR:PATH={args.lvgl_dir.resolve()}')
        subprocess.run(configure, cwd=work, check=True)
        # Keep the hundreds of routine LVGL compilation lines out of normal output.
        log = work / 'build.log'
        with log.open('w') as output:
            result = subprocess.run(['cmake', '--build', build, '--target', 'ui_check', '--parallel', '6'],
                                    cwd=work, stdout=output, stderr=subprocess.STDOUT)
        if result.returncode:
            print(log.read_text(errors='replace')[-8000:])
            result.check_returncode()
        exe = build / 'bin' / ('ui_check.exe' if os.name == 'nt' else 'ui_check')
        for scenario in ('placement', 'reload', 'direct', 'delayed', 'configured', 'power', 'market',
                         'portfolio', 'portfolio-reload', 'portfolio-dates', 'portfolio-detail', 'portfolio-scroll',
                         'portfolio-depth-replay'):
            # Each reload boots a fresh UI process against its preceding scenario's NVS.
            state = work / {'reload': 'placement', 'portfolio-reload': 'portfolio'}.get(scenario, scenario)
            state.mkdir(exist_ok=True)
            subprocess.run([exe, scenario, *capture], cwd=state, check=True)


if __name__ == '__main__':
    main()
