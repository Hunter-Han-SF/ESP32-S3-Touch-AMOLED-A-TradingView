"""Run the production Wi-Fi worker and HTTP handlers with a deterministic host radio."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MAIN = HERE.parents[1] / 'main'
SDK_HEADERS = (
    'esp_err.h', 'esp_event.h', 'esp_http_server.h', 'esp_log.h', 'esp_netif.h', 'esp_netif_sntp.h', 'mdns.h',
    'esp_random.h', 'esp_timer.h', 'esp_wifi.h', 'freertos/FreeRTOS.h',
    'freertos/event_groups.h', 'freertos/task.h', 'lwip/sockets.h', 'nvs.h',
)
CASES = ('first-setup', 'manual-reconfigure', 'saved-offline', 'radio-start-failure',
         'short-blob', 'oversized-blob', 'unterminated-ssid', 'unterminated-password',
         'invalid-password', 'open-router', 'pin-zero', 'pin-maximum', 'late-ap-address',
         'phone-handoff', 'lost-handoff-ack', 'expired-handoff', 'numeric-handoff', 'scan-list', 'search-api', 'refresh-api',
         'candidate-retry', 'candidate-retry-limits', 'candidate-retry-deadline')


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
        binary = root / ('network.exe' if os.name == 'nt' else 'network')
        subprocess.run([
            os.environ.get('CC', 'gcc'), '-std=gnu17', '-D_POSIX_C_SOURCE=200809L',
            '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-sign-compare', '-pthread',
            '-I', root, '-I', HERE, '-I', MAIN, '-I', cjson,
            MAIN / 'network.c', MAIN / 'network_portal.c', cjson / 'cJSON.c',
            HERE / 'mock_sdk.c', HERE / 'test_network.c', '-lm', '-o', binary,
        ], cwd=root, check=True)
        for case in CASES:
            subprocess.run([binary, case], cwd=root, timeout=10, check=True)
            print(f'PASS  {case}', flush=True)
        print(f'{len(CASES)} network scenarios passed')


if __name__ == '__main__':
    main()
