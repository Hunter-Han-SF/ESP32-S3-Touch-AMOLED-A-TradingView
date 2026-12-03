"""Run the market parser and polling worker with offline feeds and a synthetic clock."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MAIN = HERE.parents[1] / 'main'
MOCK = HERE.parent / 'store'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--idf-path', default=os.environ.get('IDF_PATH'),
                        help='ESP-IDF checkout containing components/json/cJSON (defaults to IDF_PATH)')
    parser.add_argument('--cc', default=os.environ.get('CC'),
                        help='C compiler (defaults to CC, then gcc or cl in a Visual Studio developer prompt)')
    args = parser.parse_args()
    if not args.idf_path:
        parser.error('Set IDF_PATH or pass --idf-path')
    cjson = Path(args.idf_path).resolve() / 'components/json/cJSON'
    if not all((cjson / name).is_file() for name in ('cJSON.c', 'cJSON.h')):
        parser.error(f'Expected cJSON.c and cJSON.h in {cjson}')
    cc = shutil.which(args.cc) if args.cc else shutil.which('gcc') or shutil.which('cl')
    if not cc:
        parser.error('Set CC or pass --cc with an installed C compiler (for cl, run vcvars64.bat first)')
    msvc = Path(cc).stem.lower() == 'cl'
    print(f'Compiler: {cc}\ncJSON: {cjson}', flush=True)
    with tempfile.TemporaryDirectory(prefix='dash-market-') as temp:
        work = Path(temp)
        for name in ('esp_crt_bundle.h', 'esp_heap_caps.h', 'esp_http_client.h', 'esp_log.h',
                     'esp_timer.h', 'freertos/task.h'):
            header = work / name
            header.parent.mkdir(parents=True, exist_ok=True)
            header.write_text('#include "worker_host.h"\n', encoding='ascii')

        def build(name, test, worker=False):
            binary = work / (name + ('.exe' if os.name == 'nt' else ''))
            includes = [cjson, MOCK / 'include', MAIN]  # Real cJSON precedes the store-only stub.
            if worker:
                includes = [work, HERE, *includes]
            sources = [MAIN / 'market_parse.c', MAIN / 'calendar.c', cjson / 'cJSON.c',
                       MOCK / 'mock_platform.c', HERE / test]
            if msvc:
                compat = HERE / 'msvc'
                flags = ['/nologo', '/std:c17', '/utf-8', '/W3', '/WX', '/D_CRT_SECURE_NO_WARNINGS', '/DCJSON_HIDE_SYMBOLS',
                         f'/FI{compat / "strings.h"}', f'/I{compat}', *(f'/I{d}' for d in includes)]
                output = [f'/Fe:{binary}']
            else:
                flags = ['-std=gnu17', '-D_POSIX_C_SOURCE=200809L', '-Wall', '-Wextra', '-Werror',
                         *(f'-I{d}' for d in includes)]
                output = ['-lm', '-o', binary]
            subprocess.run([cc, *flags, *sources, *output], cwd=work, check=True)
            return binary

        subprocess.run([build('market', 'test_market.c')], cwd=work, check=True)
        worker = build('worker', 'test_schedule.c', worker=True)
        cases = ('1', '3', '5', '10', '30', 'slow-quote', 'slow-chart', 'manual', 'view', 'switch-interval',
                 'minute', 'day', 'backoff', 'failover', 'lunch', 'auction', 'after-hours', 'close-recheck',
                 'holiday', 'idle', 'sector-switch', 'sector-slow', 'sector-exit', 'sector-lunch',
                 'sector-close', 'sector-holiday', 'sector-backoff', 'sector-idle', 'sector-http',
                 'batch-63-tencent', 'batch-63-sina', 'portfolio-capacity', 'portfolio-pages', 'portfolio-empty',
                 'portfolio-change', 'portfolio-unrelated', 'portfolio-inflight', 'portfolio-membership',
                 'portfolio-unchanged', 'portfolio-offline', 'portfolio-asleep', 'portfolio-holiday', 'portfolio-failover',
                 'spark-cold', 'spark-index', 'spark-weekend', 'spark-invalid', 'spark-final', 'spark-extended',
                 'spark-days', 'spark-visible', 'spark-cancel',
                 'spark-manual', 'spark-cadence', 'spark-revision', 'spark-offline')
        for case in cases:
            subprocess.run([worker, case], cwd=work, timeout=10, check=True)
        print(f'{len(cases)} offline market scenarios passed')


if __name__ == '__main__':
    main()
