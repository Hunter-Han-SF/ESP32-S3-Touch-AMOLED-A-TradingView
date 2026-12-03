"""Exercise the firmware's 480x480 market, settings, clock and setup pages with CMake and Ninja.

Run idf.py reconfigure at the firmware root once to prepare the locked LVGL component.
python tests/ui/run.py
python tests/ui/run.py --frames path/to/frames   # market-index, market-heat, settings-overview, clock-charging (PPM)
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--frames', type=Path, help='Directory for 480x480 RGB framebuffer captures')
    args = parser.parse_args()
    source = Path(__file__).resolve().parent
    capture = []
    if args.frames:
        args.frames.mkdir(parents=True, exist_ok=True)
        capture = [args.frames.resolve()]
    with tempfile.TemporaryDirectory(prefix='dashboard-ui-') as tmp:
        work = Path(tmp)
        build = work / 'build'
        subprocess.run(['cmake', '-G', 'Ninja', '-S', source, '-B', build,
                        '-DCMAKE_BUILD_TYPE=Debug'], cwd=work, check=True)
        # Keep the hundreds of routine LVGL compilation lines out of normal output.
        log = work / 'build.log'
        with log.open('w') as output:
            result = subprocess.run(['cmake', '--build', build, '--target', 'ui_check', '--parallel', '6'],
                                    cwd=work, stdout=output, stderr=subprocess.STDOUT)
        if result.returncode:
            print(log.read_text(errors='replace')[-8000:])
            result.check_returncode()
        exe = build / 'bin' / ('ui_check.exe' if os.name == 'nt' else 'ui_check')
        for scenario in ('placement', 'reload', 'direct', 'delayed', 'configured', 'market'):
            # The reload process reads the preceding placement process's NVS blob.
            state = work / ('placement' if scenario == 'reload' else scenario)
            state.mkdir(exist_ok=True)
            subprocess.run([exe, scenario, *capture], cwd=state, check=True)


if __name__ == '__main__':
    main()
