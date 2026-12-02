#include "lookup.h"
#include "market_parse.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_timer.h"

/* Only the paired phone's explicit lookup action uses this small independent request. */
bool dash_lookup(const char *symbol, char name_hex[129], double *price, time_t *asof)
{
    if (!symbol || strnlen(symbol, 9) != 8 || !market_symbol_valid(symbol)) return false;
    name_hex[0] = 0;
    *price = NAN;
    *asof = 0;
    char url[64];
    snprintf(url, sizeof(url), "https://qt.gtimg.cn/q=%s", symbol);
    esp_http_client_config_t cfg = {
        .url = url, .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true, .timeout_ms = 3000, .buffer_size = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;
    enum { LIMIT = 2048 };
    char *body = malloc(LIMIT + 1);
    bool ok = false;
    int64_t deadline = esp_timer_get_time() + 4000000;
    size_t used = 0;
    if (!body || esp_http_client_open(client, 0) != ESP_OK) goto done;
    int64_t declared = esp_http_client_fetch_headers(client);
    if (declared < 0 || declared >= LIMIT || esp_http_client_get_status_code(client) != 200) goto done;
    while (used < LIMIT) {
        int64_t left_ms = (deadline - esp_timer_get_time()) / 1000;
        if (left_ms <= 0) goto done;
        esp_http_client_set_timeout_ms(client, (int)left_ms);
        int n = esp_http_client_read(client, body + used, (int)(LIMIT - used));
        if (n < 0) goto done;
        if (n == 0) break;
        used += n;
    }
    if (!used || used == LIMIT || !esp_http_client_is_complete_data_received(client) || memchr(body, 0, used)) goto done;
    while (used && (body[used - 1] == '\n' || body[used - 1] == '\r')) --used;
    body[used] = 0;
    char *first = strchr(body, '~');
    char *last = first ? strchr(first + 1, '~') : NULL;
    if (!last || last == first + 1 || last - first > 65) goto done;
    char encoded[129];
    size_t i = 0;
    static const char hex[] = "0123456789abcdef";
    for (const char *p = first + 1; p < last; ++p) {
        unsigned char byte = (unsigned char)*p;
        encoded[i++] = hex[byte >> 4];
        encoded[i++] = hex[byte & 15];
    }
    encoded[i] = 0;
    security_t security = {.kind = ASSET_STOCK}; /* Only the price/time fields are used. */
    strcpy(security.symbol, symbol);
    quote_t quote;
    if (market_quote_parse(body, false, &security, time(NULL), &quote)) {
        memcpy(name_hex, encoded, i + 1);
        *price = quote.price;
        *asof = quote.asof;
        ok = true;
    }
done:
    free(body);
    esp_http_client_cleanup(client);
    return ok;
}
