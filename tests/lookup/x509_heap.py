"""Host diagnosis with IDF 5.5.x mbedTLS source, a built firmware CA bundle, and two public TLS handshakes. Requires Python 3.13+, CMake, Ninja and GCC."""
import argparse
import os
from pathlib import Path
import socket
import ssl
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent


def build(idf, bundle, work):
    component = idf / 'components/mbedtls'
    mbed = component / 'mbedtls'
    build_dir = work / 'objects'
    cc = os.environ.get('CC', 'gcc')
    subprocess.run(['cmake', '-S', mbed, '-B', build_dir, '-G', 'Ninja', f'-DCMAKE_C_COMPILER={cc}',
                    '-DENABLE_TESTING=OFF', '-DENABLE_PROGRAMS=OFF', '-DGEN_FILES=OFF',
                    '-DMBEDTLS_FATAL_WARNINGS=OFF', '-DCMAKE_BUILD_TYPE=Release',
                    '-DCMAKE_C_FLAGS=-DMBEDTLS_PLATFORM_MEMORY'], cwd=work, check=True)
    subprocess.run(['cmake', '--build', build_dir, '--target', 'mbedtls', '-j', '8'], cwd=work, check=True)
    # Only ESP logging/status definitions are substituted. The bundle search,
    # signature checks, callback attachment and flag processing are the IDF code.
    (work / 'esp_check.h').write_text('#include <inttypes.h>\n#include <stdbool.h>\n'
                                      '#define likely(x) (x)\n#define unlikely(x) (x)\n'
                                      '#ifndef MIN\n#define MIN(a,b) ((a)<(b)?(a):(b))\n#endif\n', encoding='ascii')
    (work / 'esp_log.h').write_text('void bundle_log(const char *, const char *, ...);\n'
                                    '#define ESP_LOGI bundle_log\n#define ESP_LOGE bundle_log\n'
                                    '#define ESP_LOGD(...) ((void)0)\n', encoding='ascii')
    # Mirror the linker-provided symbols from the actual firmware bundle.
    asm = work / 'bundle.S'
    asm.write_text('.section .rodata\n.balign 4\n.globl _binary_x509_crt_bundle_start\n'
                   '_binary_x509_crt_bundle_start:\n.incbin "' + bundle.as_posix() + '"\n'
                   '.globl _binary_x509_crt_bundle_end\n_binary_x509_crt_bundle_end:\n', encoding='utf-8')
    base = component / 'esp_crt_bundle'
    exe = work / ('verify.exe' if os.name == 'nt' else 'verify')
    libs = [build_dir / name for name in ('library/libmbedtls.a', 'library/libmbedx509.a', 'library/libmbedcrypto.a',
                                           '3rdparty/everest/libeverest.a', '3rdparty/p256-m/libp256m.a')]
    subprocess.run([cc, '-std=gnu17', '-DMBEDTLS_PLATFORM_MEMORY', '-DCONFIG_MBEDTLS_CERTIFICATE_BUNDLE_MAX_CERTS=200',
                    '-I', work, '-I', mbed / 'include', '-I', base / 'include', '-I', HERE.parent / 'store/include',
                    HERE / 'test_x509_heap.c', base / 'esp_crt_bundle.c', asm, *libs,
                    *(['-lws2_32', '-lbcrypt'] if os.name == 'nt' else ['-lpthread']), '-o', exe], cwd=work, check=True)
    return exe


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--idf-path', default=os.environ.get('IDF_PATH'), help='ESP-IDF 5.5.x checkout')
    parser.add_argument('--bundle', type=Path, required=True, help='device build/esp-idf/mbedtls/x509_crt_bundle')
    args = parser.parse_args()
    if not args.idf_path:
        parser.error('Set IDF_PATH or pass --idf-path')
    idf = Path(args.idf_path).resolve()
    with tempfile.TemporaryDirectory(prefix='dash-x509-') as tmp:
        work = Path(tmp)
        binary = build(idf, args.bundle.resolve(strict=True), work)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.minimum_version = ctx.maximum_version = ssl.TLSVersion.TLSv1_2
        ctx.load_verify_locations(cafile=str(idf / 'components/mbedtls/esp_crt_bundle/cacrt_all.pem'))
        for host in ('searchapi.eastmoney.com', 'smartbox.gtimg.cn'):
            with socket.create_connection((host, 443), timeout=5) as raw, ctx.wrap_socket(raw, server_hostname=host) as tls:
                # Capture the wire chain, excluding any additional local trust anchors.
                chain = tls.get_unverified_chain()
                if not 2 <= len(chain) <= 8 or sum(map(len, chain)) > 20000:
                    raise ValueError(f'{host} unexpected certificate chain size')
                pem = ''.join(ssl.DER_cert_to_PEM_cert(cert) for cert in chain).encode('ascii')
            subprocess.run([binary, host], input=pem, cwd=work, timeout=10, check=True)


if __name__ == '__main__':
    main()
