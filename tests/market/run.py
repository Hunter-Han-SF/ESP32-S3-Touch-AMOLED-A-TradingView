"""Run the market parser and polling worker with offline feeds and a synthetic clock."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--idf-path', default=os.environ.get('IDF_PATH'),
                        help='ESP-IDF 5.x checkout (defaults to IDF_PATH)')
    args = parser.parse_args()
    if not args.idf_path:
        parser.error('Set IDF_PATH or pass --idf-path')
    cjson = Path(args.idf_path).resolve() / 'components/json/cJSON'
    root = Path(__file__).resolve().parents[2]
    mock = root / 'tests/store'
    here = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(prefix='dash-market-') as work:
        suffix = '.exe' if os.name == 'nt' else ''
        binary = Path(work) / ('market' + suffix)
        common = ['-std=gnu17', '-D_POSIX_C_SOURCE=200809L', '-Wall', '-Wextra', '-Werror',
                  '-I', cjson, '-I', mock / 'include', '-I', root / 'main',
                  root / 'main/market_parse.c', root / 'main/calendar.c', cjson / 'cJSON.c',
                  mock / 'mock_platform.c']
        cc = os.environ.get('CC', 'gcc')
        subprocess.run([cc, *common, here / 'test_market.c', '-lm', '-o', binary], cwd=work, check=True)
        subprocess.run([binary], cwd=work, check=True)

        for name in ('esp_crt_bundle.h', 'esp_heap_caps.h', 'esp_http_client.h', 'esp_log.h',
                     'esp_timer.h', 'freertos/task.h'):
            header = Path(work) / name
            header.parent.mkdir(parents=True, exist_ok=True)
            header.write_text('#include "worker_host.h"\n', encoding='ascii')
        worker = Path(work) / ('worker' + suffix)
        subprocess.run([cc, '-I', work, '-I', here, *common, root / 'main/market.c', here / 'test_schedule.c',
                        '-lm', '-o', worker], cwd=work, check=True)
        cases = ('1', '3', '5', '10', '30', 'slow-quote', 'slow-chart', 'manual', 'view', 'switch-interval',
                 'minute', 'day', 'backoff', 'failover', 'lunch', 'auction', 'after-hours', 'close-recheck',
                 'holiday', 'idle', 'sector-switch', 'sector-slow', 'sector-exit', 'sector-lunch',
                 'sector-close', 'sector-holiday', 'sector-backoff', 'sector-idle', 'sector-http')
        for case in cases:
            subprocess.run([worker, case], cwd=work, timeout=10, check=True)
        print(f'{len(cases)} offline market scheduling scenarios passed')


if __name__ == '__main__':
    main()
