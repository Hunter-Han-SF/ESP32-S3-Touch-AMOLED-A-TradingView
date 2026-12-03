/* Host-only control for the IDF bundle callback. The Python driver supplies a
 * normally verified public TLS chain. The device and remote service see no faults. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_crt_bundle.h"
#include "mbedtls/platform.h"

static struct {
    size_t calls, deny_at, denied_bytes;
    bool verifying, in_callback;
    int depth, valid_depth, missing_depth;
} trace;

static void *controlled_calloc(size_t count, size_t size)
{
    if (trace.verifying && !trace.in_callback && ++trace.calls == trace.deny_at) {
        trace.denied_bytes = count * size;
        return NULL;
    }
    return calloc(count, size);
}

void bundle_log(const char *tag, const char *format, ...)
{
    (void)tag;
    if (!strcmp(format, "Certificate validated")) trace.valid_depth = trace.depth;
    if (!strcmp(format, "No matching trusted root certificate found")) trace.missing_depth = trace.depth;
}

static int observe(void *context, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
    mbedtls_ssl_config *cfg = context;
    trace.in_callback = true;
    trace.depth = depth;
    return cfg->MBEDTLS_PRIVATE(f_vrfy)(cfg->MBEDTLS_PRIVATE(p_vrfy), crt, depth, flags);
}

static int verify(mbedtls_ssl_config *cfg, const unsigned char *pem, size_t n, const char *name,
                  size_t deny_at, uint32_t *flags)
{
    mbedtls_x509_crt chain;
    mbedtls_x509_crt_init(&chain);
    assert(mbedtls_x509_crt_parse(&chain, pem, n) == 0);
    memset(&trace, 0, sizeof(trace));
    trace.valid_depth = trace.missing_depth = -1;
    trace.deny_at = deny_at;
    trace.verifying = true;
    int rc = mbedtls_x509_crt_verify(&chain, cfg->MBEDTLS_PRIVATE(ca_chain), NULL, name, flags, observe, cfg);
    trace.verifying = false;
    mbedtls_x509_crt_free(&chain);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 1;
    unsigned char pem[32768];
    size_t n = fread(pem, 1, sizeof(pem) - 1, stdin);
    assert(n && n < sizeof(pem) - 1);
    pem[n++] = 0;
    mbedtls_ssl_config cfg;
    mbedtls_ssl_config_init(&cfg);
    assert(esp_crt_bundle_attach(&cfg) == ESP_OK && cfg.MBEDTLS_PRIVATE(f_vrfy));
    assert(mbedtls_platform_set_calloc_free(controlled_calloc, free) == 0);
    uint32_t flags = 0;
    assert(verify(&cfg, pem, n, argv[1], 0, &flags) == 0 && flags == 0 && trace.valid_depth > 0);
    size_t count = trace.calls;
    printf("%s baseline verified, trusted depth=%d\n", argv[1], trace.valid_depth);

    /* Only an allocation preceding the bundle callbacks can be denied. Both
     * certificates, date, hostname and trust bundle are identical to baseline. */
    bool reproduced = false;
    for (size_t i = 1; i <= count; ++i) {
        int rc = verify(&cfg, pem, n, argv[1], i, &flags);
        if (trace.denied_bytes && rc == MBEDTLS_ERR_X509_FATAL_ERROR &&
            trace.valid_depth > trace.missing_depth && trace.missing_depth >= 0) {
            printf("%s one denied allocation (%lu B), validated depth=%d, missing root depth=%d, rc=-0x%x, flags=0x%08x\n",
                   argv[1], (unsigned long)trace.denied_bytes, trace.valid_depth, trace.missing_depth,
                   (unsigned)-rc, (unsigned)flags);
            reproduced = true;
            break;
        }
    }
    assert(reproduced);
    assert(verify(&cfg, pem, n, argv[1], 0, &flags) == 0 && flags == 0);
    assert(verify(&cfg, pem, n, "wrong-host.invalid", 0, &flags) != 0 && (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH));
    puts("allocation restored: chain verified, wrong hostname rejected");
    mbedtls_ssl_config_free(&cfg);
    return 0;
}
