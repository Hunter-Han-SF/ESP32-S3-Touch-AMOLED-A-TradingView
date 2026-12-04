"""Run the production Wi-Fi worker and HTTP handlers with a deterministic host radio."""
import argparse
import gzip
import sys
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import subprocess
import tempfile
from threading import Thread

HERE = Path(__file__).resolve().parent
MAIN = HERE.parents[1] / 'main'
SDK_HEADERS = (
    'esp_err.h', 'esp_event.h', 'esp_heap_caps.h', 'esp_http_server.h', 'esp_log.h', 'esp_netif.h', 'esp_netif_sntp.h', 'mdns.h',
    'esp_random.h', 'esp_timer.h', 'esp_wifi.h', 'freertos/FreeRTOS.h',
    'freertos/event_groups.h', 'freertos/task.h', 'lwip/sockets.h', 'nvs.h',
)
CASES = ('first-setup', 'manual-reconfigure', 'saved-offline', 'radio-start-failure',
         'short-blob', 'oversized-blob', 'unterminated-ssid', 'unterminated-password',
         'invalid-password', 'open-router', 'pin-zero', 'pin-maximum', 'late-ap-address',
         'phone-handoff', 'lost-handoff-ack', 'expired-handoff', 'numeric-handoff', 'scan-list', 'search-api', 'refresh-api', 'portal-memory',
         'candidate-retry', 'candidate-retry-limits', 'candidate-retry-deadline',
         'portfolio-form', 'portfolio-backup', 'portfolio-validation', 'portfolio-cas', 'portfolio-storage', 'portfolio-preview',
         'portfolio-summary', 'portal-page')


def check_http(port):
    token = ''
    get_bytes = {}

    def request(path, body=None, status=200, *, paired=True, content_type='application/json', extra=None):
        headers = {'Host': '192.168.1.19', **(extra or {})}  # The simulated board's LAN address
        if paired and token:
            headers['X-Dashboard-Token'] = token
        if body is not None:
            headers['Content-Type'] = content_type
            if not isinstance(body, bytes):
                body = json.dumps(body, ensure_ascii=False, separators=(',', ':')).encode()
        conn = HTTPConnection('127.0.0.1', port, timeout=5)
        try:
            conn.request('GET' if body is None else 'POST', path, body=body, headers=headers)
            response = conn.getresponse()
            data = response.read()
            assert len(data) == int(response.getheader('Content-Length'))
            assert response.status == status, (path, status, response.status, data[:120])
            if status != 200:
                assert response.getheader('Content-Type').startswith('text/plain') and data
                return
            if path == '/':
                assert response.getheader('Content-Type') == 'text/html; charset=utf-8'
                return data if extra is None else (data, response.getheader('Content-Encoding'))
            assert response.getheader('Content-Type') == 'application/json'
            if body is None:
                get_bytes[path] = len(data)
            return json.loads(data)
        finally:
            conn.close()

    config, portfolio = '/api/config', '/api/portfolio'
    page = (MAIN / 'portal.html').read_bytes()
    assert request('/') == page
    packed, encoding = request('/', extra={'Accept-Encoding': 'gzip'})
    assert encoding == 'gzip' and gzip.decompress(packed) == page
    print(f'PASS  HTTP /  {len(page)} bytes raw, {len(packed)} bytes gzip', flush=True)
    for path in (config, portfolio):
        request(path, status=401)
        request(path, {'base': {}, 'set': {}}, 401)
    token = request('/api/pair', {'code': '0007'})['token']
    assert len(token) == 32

    # Include raw multibyte text, escaped delimiters and the 63-byte ASCII case.
    list_capacity, name_bytes = 30, 63
    names = ['股' + '"\\' * 30, '"\\' * 31 + '"']
    assert all(len(name.encode()) == name_bytes for name in names)
    watch = [{'symbol': f'sh{600000+i}', 'name': names[i % 2], 'kind': 0} for i in range(list_capacity)]
    items = [{'symbol': f'sz{300000+i}', 'name': names[i % 2], 'kind': 0,
              'shares': 100000000-i, 'cost_milli': 9999999990, 'updated_at': 4102444800-i} for i in range(list_capacity)]
    old_cfg, old_pf = request(config), request(portfolio)
    assert old_cfg['power_save'] == 0
    cfg = dict(old_cfg, watch=watch, power_save=1)
    pf = dict(old_pf, items=items, cash_cent=99999999900, privacy=1)
    assert request(config, {'base': old_cfg, 'set': cfg}) == {}
    assert request(portfolio, {'base': old_pf, 'set': pf}) == pf
    assert request(config) == cfg and request(portfolio) == pf

    for before, after in ((1, 2), (2, 0), (0, 1)):
        assert request(config, {'base': {'power_save': before}, 'set': {'power_save': after}}) == {}
        assert request(config) == dict(cfg, power_save=after)
    for before, after, status in ((0, 2, 409), (1, -1, 400), (3, 2, 400), (1, 3, 400),
                                  (1, 1.5, 400), (1, '2', 400), (1, True, 400), (None, 2, 400)):
        request(config, {'base': {'brightness': cfg['brightness'], 'power_save': before},
                         'set': {'brightness': 17, 'power_save': after}}, status)
        assert request(config) == cfg  # A later stale or invalid field rolls back the whole patch.
    print('PASS  HTTP power-save modes, validation and stale settings', flush=True)

    for path, key, before in ((config, 'watch', cfg), (portfolio, 'items', pf)):
        after = dict(before, **{key: list(reversed(before[key]))})
        patch = {'base': before, 'set': after}
        compact = json.dumps(patch, ensure_ascii=False, separators=(',', ':'))
        escaped = compact
        for name in names:
            # Both halves can independently use JSON Unicode escapes for every name byte.
            literal = '"' + ''.join(f'\\u{ord(c):04x}' for c in name) + '"'
            escaped = escaped.replace(json.dumps(name, ensure_ascii=False), literal)
        assert escaped.count('\\u') == 2 * sum(len(row['name']) for row in before[key])
        expected_reply = {} if path == config else after
        assert request(path, escaped.encode()) == expected_reply
        assert request(path) == after
        request(path, patch, 409)  # Full stale base, including order
        assert request(path) == after
        bad = dict(after[key][0], symbol='sh601999')
        request(path, {'base': after, 'set': dict(after, **{key: [*after[key], bad]})}, 400)
        bad_name = dict(after[key][0], name=names[0] + 'x')
        request(path, {'base': after, 'set': dict(after, **{key: [bad_name, *after[key][1:]]})}, 400)
        # Use the full compact representation for the return trip, restoring original order.
        assert request(path) == after
        assert request(path, {'base': after, 'set': before}) == ({} if path == config else before)
        assert request(path) == before
        row_fields = 48 if path == config else 128
        limit = 512 + 2 * list_capacity * (6 * name_bytes + row_fields)
        noop = json.dumps({'base': before, 'set': before}, ensure_ascii=False, separators=(',', ':')).encode().ljust(limit)
        assert request(path, noop) == ({} if path == config else before)
        request(path, noop + b' ', 413)
        request(path, noop + b' ', 401, paired=False)
        request(path, b'{}', 415, content_type='text/plain')
        assert request(path) == before
        print(f'PASS  HTTP {path}  {list_capacity}+{list_capacity} patch {len(compact.encode())}/{len(escaped)} bytes, '
              f'snapshot {get_bytes[path]} bytes, request limit {limit} bytes', flush=True)
    assert request('/api/preview', b'{"symbol":"sh600999"}'.ljust(512)) == {}
    request('/api/preview', b'{}'.ljust(513), 413)
    assert request('/api/calendar', b'{"year":2027,"dates":"2027-01-01"}'.ljust(6000)) == {}
    request('/api/calendar', b'{}'.ljust(6001), 413)
    assert request(config) == cfg and request(portfolio) == pf

    request('/api/portfolio/summary', status=401, paired=False)
    valuation = request('/api/portfolio/summary')
    assert set(valuation) == {'revision', 'summary', 'positions'} and valuation['revision'] > 0
    assert valuation['summary']['cash_cent'] == pf['cash_cent'] and valuation['summary']['count'] == list_capacity
    assert valuation['summary']['quoted'] == 0 and valuation['summary']['today_valid'] is False
    assert valuation['summary']['pnl_bp'] is None and valuation['summary']['weight_bp'] is None
    assert valuation['positions'] == [dict(symbol=r['symbol'], shares=r['shares'], cost_milli=r['cost_milli'],
                                          pnl_cent=None) for r in items]
    print('PASS  HTTP /api/portfolio/summary', flush=True)


def run_loopback(binary, root):
    with subprocess.Popen([binary, 'http-loopback'], stdin=subprocess.PIPE, stdout=subprocess.PIPE, cwd=root) as device:
        class Handler(BaseHTTPRequestHandler):
            def dispatch(self):
                length = int(self.headers['Content-Length']) if self.command == 'POST' else -1
                fields = [self.path, self.headers['Host'], self.headers.get('X-Dashboard-Token', '-'),
                          self.headers.get('Content-Type', '-'), self.headers.get('Accept-Encoding', '-'), str(length)]
                device.stdin.write((' '.join(fields) + '\n').encode('ascii'))
                if length >= 0:
                    device.stdin.write(self.rfile.read(length))
                device.stdin.flush()
                status, size, encoding, media_type = device.stdout.readline().decode('ascii').rstrip().split(' ', 3)
                self.send_response(int(status))
                self.send_header('Content-Type', media_type)
                if encoding != '-':
                    self.send_header('Content-Encoding', encoding)
                self.send_header('Content-Length', size)
                self.end_headers()
                self.wfile.write(device.stdout.read(int(size)))

            do_GET = do_POST = dispatch

            def log_message(self, *args):
                pass

        with HTTPServer(('127.0.0.1', 0), Handler) as server:
            thread = Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                check_http(server.server_port)
            except BaseException:
                device.kill()  # Release any blocked pipe read before stopping the server.
                raise
            finally:
                server.shutdown()
                thread.join()
                device.stdin.close()
        assert device.wait(timeout=5) == 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--idf-path', default=os.environ.get('IDF_PATH'), help='ESP-IDF 5.x checkout')
    args = parser.parse_args()
    if not args.idf_path:
        parser.error('Set IDF_PATH or pass --idf-path')
    cjson = Path(args.idf_path).resolve() / 'components/json/cJSON'
    with tempfile.TemporaryDirectory(prefix='dash-network-') as work:
        root = Path(work)
        # Forward SDK-specific includes to the single shared host fixture.
        for name in SDK_HEADERS:
            header = root / name
            header.parent.mkdir(exist_ok=True, parents=True)
            header.write_text('#include "mock_sdk.h"\n', encoding='ascii')
        html = (MAIN / 'portal.html').read_bytes().decode('utf-8')
        (root / 'portal_page.inc').write_text('\n'.join(json.dumps(line, ensure_ascii=False)
                                                      for line in html.splitlines(keepends=True)), encoding='utf-8')
        subprocess.run([sys.executable, MAIN / 'portal_gzip.py', MAIN / 'portal.html', root / 'portal.html.gz'], check=True)
        # Match ESP-IDF's linker labels with the actual compressed bytes, including embedded NULs.
        asm = root / 'page.S'
        asm.write_text('\n'.join(['.section .rdata' if os.name == 'nt' else '.section .rodata',
                                 '.global _binary_portal_html_gz_start', '.global _binary_portal_html_gz_end',
                                 '_binary_portal_html_gz_start:', '.incbin "portal.html.gz"', '_binary_portal_html_gz_end:',
                                 '' if os.name == 'nt' else '.section .note.GNU-stack,"",@progbits', '']), encoding='ascii')
        binary = root / ('network.exe' if os.name == 'nt' else 'network')
        subprocess.run([
            os.environ.get('CC', 'gcc'), '-std=gnu17', '-D_POSIX_C_SOURCE=200809L',
            '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-sign-compare', '-pthread',
            '-I', root, '-I', HERE, '-I', MAIN, '-I', cjson,
            MAIN / 'network.c', MAIN / 'network_portal.c', cjson / 'cJSON.c',
            HERE / 'mock_sdk.c', HERE / 'test_network.c', asm, '-lm', '-o', binary,
        ], cwd=root, check=True)
        for case in CASES:
            subprocess.run([binary, case], cwd=root, timeout=10, check=True)
            print(f'PASS  {case}', flush=True)
        run_loopback(binary, root)
        print(f'{len(CASES)} network scenarios and loopback HTTP acceptance passed')


if __name__ == '__main__':
    main()
