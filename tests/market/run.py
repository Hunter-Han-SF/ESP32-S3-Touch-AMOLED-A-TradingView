"""Run the production market parser against offline fixtures using IDF 5.x cJSON."""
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
    with tempfile.TemporaryDirectory() as work:
        binary = Path(work) / ('market.exe' if os.name == 'nt' else 'market')
        subprocess.run([os.environ.get('CC', 'gcc'), '-std=gnu17', '-D_POSIX_C_SOURCE=200809L',
                        '-Wall', '-Wextra', '-Werror',
                        '-I', cjson, '-I', mock / 'include', '-I', root / 'main',
                        root / 'main/market_parse.c', root / 'main/calendar.c', cjson / 'cJSON.c',
                        mock / 'mock_platform.c', root / 'tests/market/test_market.c', '-lm', '-o', binary],
                       cwd=work, check=True)
        subprocess.run([binary], cwd=work, check=True)


if __name__ == '__main__':
    main()
