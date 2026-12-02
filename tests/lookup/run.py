"""Compile and run the production lookup code. --live additionally checks fixed public queries over HTTPS."""
import argparse
import os
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import urllib.request

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
HEADERS = ('esp_crt_bundle.h', 'esp_heap_caps.h', 'esp_http_client.h', 'esp_log.h', 'esp_timer.h', 'freertos/FreeRTOS.h',
           'freertos/semphr.h', 'freertos/task.h')
LIVE_CASES = (
    ('eastmoney', '宁德', {'sz300750': (0, '宁德时代')}),
    ('eastmoney', '茅台', {'sh600519': (0, '贵州茅台')}),
    ('eastmoney', '平安', {'sz000001': (0, '平安银行'), 'sh601318': (0, '中国平安')}),
    ('eastmoney', '沪深300', {'sh000300': (1, '沪深300'), 'sz399300': (1, '沪深300'), 'sh510300': (2, None)}),
    ('eastmoney', '000001', {'sh000001': (1, '上证指数'), 'sz000001': (0, '平安银行')}),
    ('tencent', 'ningdeshidai', {'sz300750': (0, '宁德时代')}),
    ('eastmoney', '兴业转债', {'sh113052': (3, '兴业转债')}),
    ('eastmoney', 'zzzzqz900', {}),
)


class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def probe(binary, idf):
    # Use the firmware's full IDF CA list, TLS 1.2 and hostname verification.
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.minimum_version = ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_verify_locations(cafile=str(idf / 'components/mbedtls/esp_crt_bundle/cacrt_all.pem'))
    opener = urllib.request.build_opener(NoRedirect, urllib.request.HTTPSHandler(context=ctx))
    for source, query, expected in LIVE_CASES:
        term = (query + '\n').encode('utf-8')
        url = subprocess.check_output([binary, 'url', source], input=term).decode('ascii').strip()
        limit = 8192 if source == 'eastmoney' else 2048
        with opener.open(url, timeout=4.5) as resp:
            body = resp.read(limit + 1)
            if resp.status != 200 or len(body) > limit:
                raise ValueError(f'{source} {query}: HTTP {resp.status}, {len(body)} bytes')
        parsed = subprocess.check_output([binary, 'parse', source], input=term + body).decode('utf-8')
        actual = {}
        for row in parsed.splitlines():
            symbol, kind, name = row.split('\t')
            assert symbol not in actual and symbol[:2] in ('sh', 'sz') and len(symbol) == 8
            actual[symbol] = (int(kind), name)
        assert len(actual) <= 8 and (expected or not actual), (query, actual)
        for symbol, (kind, name) in expected.items():
            assert symbol in actual and actual[symbol][0] == kind and (not name or actual[symbol][1] == name), (query, actual)
        if query == '000001':
            assert set(actual) == set(expected), actual
        print(f'PASS  {source} {query} ({len(body)} bytes)  ' + ', '.join(f'{s} {n}' for s, (_, n) in actual.items()), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--idf-path', default=os.environ.get('IDF_PATH'), help='ESP-IDF 5.x checkout')
    parser.add_argument('--live', action='store_true', help='also make eight unauthenticated public HTTPS requests')
    args = parser.parse_args()
    if not args.idf_path:
        parser.error('Set IDF_PATH or pass --idf-path')
    if sys.stdout.encoding.lower() != 'utf-8':
        sys.stdout.reconfigure(encoding='utf-8')
    idf = Path(args.idf_path).resolve()
    cjson = idf / 'components/json/cJSON'
    main_dir = ROOT / 'main'
    with tempfile.TemporaryDirectory(prefix='dash-lookup-') as work:
        root = Path(work)
        for name in HEADERS:
            header = root / name
            header.parent.mkdir(parents=True, exist_ok=True)
            header.write_text('#include "mock_sdk.h"\n', encoding='ascii')
        binary = root / ('lookup.exe' if os.name == 'nt' else 'lookup')
        subprocess.run([os.environ.get('CC', 'gcc'), '-std=gnu17', '-D_POSIX_C_SOURCE=200809L',
                        '-Wall', '-Wextra', '-Werror', '-finput-charset=UTF-8', '-fexec-charset=UTF-8',
                        '-I', root, '-I', HERE, '-I', cjson, '-I', ROOT / 'tests/store/include', '-I', main_dir,
                        main_dir / 'lookup.c', main_dir / 'lookup_parse.c', main_dir / 'market_parse.c',
                        cjson / 'cJSON.c', HERE / 'mock_sdk.c', HERE / 'test_lookup.c', '-lm', '-o', binary],
                       cwd=root, check=True)
        subprocess.run([binary], cwd=root, check=True, timeout=10)
        if args.live:
            probe(binary, idf)


if __name__ == '__main__':
    main()
