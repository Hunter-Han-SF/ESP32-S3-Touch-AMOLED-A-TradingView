#include "network.h"
#include "lookup.h"
#include "mock_sdk.h"
#include "cJSON.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

/* This is the existing NVS station_v1 layout, including room for terminating NULs. */
typedef struct { char ssid[33], password[65]; } stored_station_t;
static const stored_station_t old_station = {"Home", "original-pass"};
static const uint32_t old_ip = 0xc0a80113, new_ip = 0x0a000017;
static char token[33];

/* The radio suite exercises the HTTP contract. Provider fixtures exercise the actual lookup. */
dash_search_status_t dash_lookup_search(const char *query, bool online, dash_search_result_t *out)
{
    out->count = 0;
    if (!query || !*query) return DASH_SEARCH_INVALID;
    if (!strcmp(query, "宁德")) {
        out->items[out->count++] = (security_t){"sz300750", "宁德时代", ASSET_STOCK};
        return online ? DASH_SEARCH_OK : DASH_SEARCH_LOCAL;
    }
    return online ? DASH_SEARCH_OK : DASH_SEARCH_UNAVAILABLE;
}

static network_status_t device(void)
{
    network_status_t out;
    dash_network_status(&out);
    return out;
}
static portal_network_t link_status(void)
{
    portal_network_t out;
    network_public_status(&out);
    return out;
}
static void expect_status(bool configured, bool ap, bool online, const char *address, const char *result)
{
    network_status_t screen = device();
    portal_network_t link = link_status();
    assert(screen.wifi_configured == configured && link.wifi_configured == configured);
    assert(screen.setup_ap == ap && mock_ap.up == ap && screen.online == online);
    assert(!strcmp(screen.address, address) && !strcmp(link.result, result));
}
static void expect_disk(const char *ssid, const char *password)
{
    nvs_handle_t nvs;
    stored_station_t stored;
    size_t len = sizeof(stored);
    assert(nvs_open("dash_wifi", NVS_READONLY, &nvs) == ESP_OK);
    assert(nvs_get_blob(nvs, "station_v1", &stored, &len) == ESP_OK && len == sizeof(stored));
    nvs_close(nvs);
    assert(!strcmp(stored.ssid, ssid) && !strcmp(stored.password, password));
}
static void request(esp_netif_t *net, const char *path, const char *body, const char *credential, int expected)
{
    char host[16];
    esp_ip4_addr_t ip = {.addr = net->addr};
    snprintf(host, sizeof(host), IPSTR, IP2STR(&ip));
    int result = mock_request(net, host, (net->addr & 0xffffff00) | 50, credential, path, body);
    if (result != expected) fprintf(stderr, "%s expected %d, got %d (%s)\n", path, expected, result, mock_response);
    assert(result == expected);
}
static void pair_phone(esp_netif_t *net, const char *code)
{
    char body[32];
    snprintf(body, sizeof(body), "{\"code\":\"%s\"}", code);
    request(net, "/api/pair", body, NULL, 200);
    cJSON *json = cJSON_Parse(mock_response);
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "token"));
    assert(value && strlen(value) == sizeof(token) - 1);
    strcpy(token, value);
    cJSON_Delete(json);
}
static void expect_http_link(esp_netif_t *net, const char *result, bool configured)
{
    request(net, "/api/link", NULL, token, 200);
    cJSON *json = cJSON_Parse(mock_response);
    assert(json && cJSON_IsBool(cJSON_GetObjectItemCaseSensitive(json, "wifi_configured")));
    assert(!!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "wifi_configured")) == configured);
    assert(!!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json, "on_ap")) == (net == &mock_ap));
    assert(!strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "result")), result));
    assert(!strstr(mock_response, "password") && !strstr(mock_response, token));
    assert(!strstr(mock_response, device().pairing_code));
    cJSON_Delete(json);
}
static void submit(const char *ssid, const char *password, int expected)
{
    char body[160];
    snprintf(body, sizeof(body), "{\"ssid\":\"%s\",\"password\":\"%s\"}", ssid, password);
    request(&mock_ap, "/api/wifi", body, token, expected);
    if (expected == 202 && mock_send_result == ESP_OK) {
        assert(!strcmp(mock_response, "{\"result\":\"testing\"}"));
        assert(!strcmp(link_status().result, "testing"));
    }
}

static void tick_before_ack(void)
{
    unsigned resets = mock_sta_resets;
    mock_tick();
    assert(mock_sta_resets == resets && !mock_connects && !mock_writes);
    assert(!strcmp(link_status().result, "idle"));
}

static void first_setup(void)
{
    assert(dash_network_start() == ESP_OK);
    /* No worker tick has run. This is what the very first UI frame observes. */
    expect_status(false, true, false, "192.168.4.1", "idle");
    assert(!strcmp(device().pairing_code, "0007") && mock_ap_starts == 1);
    assert(!strncmp(device().ap_ssid, "A-Board-", 8));
    request(&mock_ap, "/api/config", NULL, NULL, 401);
    request(&mock_ap, "/api/wifi", "{}", "wrong-token", 401);
    assert(mock_request(&mock_ap, "host.local", 0xc0a80432, NULL, "/api/pair", "{}") == 403);
    assert(mock_request(&mock_ap, "192.168.4.1", 0x0a000032, NULL, "/api/pair", "{}") == 403);
    const char *bad[] = {"{\"code\":7}", "{\"code\":\"007\"}", "{\"code\":\"00007\"}",
                         "{\"code\":\"A007\"}", "{\"code\":\"1234\"}"};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) request(&mock_ap, "/api/pair", bad[i], NULL, 403);
    mock_advance_ms(29999);
    request(&mock_ap, "/api/pair", "{\"code\":\"0007\"}", NULL, 429);
    mock_advance_ms(1);
    pair_phone(&mock_ap, "0007");
    expect_http_link(&mock_ap, "idle", false);
    expect_status(false, true, false, "192.168.4.1", "idle");

    submit("Home", "short", 400);
    mock_during_send = tick_before_ack;
    mock_fail_send = true;
    submit("Home", "wrong-pass", 202);
    assert(mock_send_result == ESP_FAIL);
    mock_tick();
    expect_status(false, true, false, "192.168.4.1", "idle");
    submit("Home", "wrong-pass", 202);
    mock_during_send = NULL;
    submit("Another", "other-pass", 409);
    expect_http_link(&mock_ap, "testing", false);
    mock_tick();
    assert(mock_connects == 1 && mock_sta_resets == 1);
    mock_got_ip(&mock_ap, "Home", old_ip); /* IP on another interface. */
    mock_tick();
    mock_got_ip(&mock_sta, "Previous", old_ip); /* Stale association. */
    mock_tick();
    mock_got_ip(&mock_sta, "Home", 0); /* Associated, still waiting for DHCP. */
    mock_tick();
    expect_status(false, true, false, "192.168.4.1", "testing");
    assert(!mock_writes && !mock_stored_size);
    mock_advance_ms(26000);
    mock_tick();
    expect_http_link(&mock_ap, "failed", false);

    submit("Cafe", "", 202); /* An open router is separate from the device's own AP. */
    mock_tick();
    mock_fail_commit = true;
    mock_got_ip(&mock_sta, "Cafe", old_ip);
    mock_tick();
    expect_status(false, true, false, "192.168.4.1", "storage");
    assert(mock_writes == 1 && !mock_commits && !mock_stored_size);
    submit("Home", "original-pass", 202);
    mock_tick();
    assert(!mock_commits);
    mock_got_ip(&mock_sta, "Home", old_ip);
    mock_tick(); /* The same iteration must commit, close AP and expose the new address. */
    expect_status(true, false, true, "192.168.1.19", "saved");
    assert(mock_mode == WIFI_MODE_STA && mock_ap_starts == 1 && mock_commits == 1);
    expect_disk("Home", "original-pass");
    expect_http_link(&mock_sta, "saved", true);
    request(&mock_ap, "/api/link", NULL, token, 403);
    pair_phone(&mock_sta, "0007");
    request(&mock_sta, "/api/config", NULL, token, 200);
    request(&mock_sta, "/api/wifi", "{\"ssid\":\"Other\",\"password\":\"\"}", token, 403);
}

static void reconnect_old(const char *result)
{
    mock_advance_ms(33000);
    mock_tick();
    assert(!strcmp(mock_selected_ssid, old_station.ssid));
    mock_got_ip(&mock_sta, old_station.ssid, old_ip);
    mock_tick();
    expect_status(true, true, true, "192.168.4.1", result);
    expect_http_link(&mock_ap, result, true);
    expect_disk(old_station.ssid, old_station.password);
}

static void manual_reconfigure(void)
{
    mock_seed(&old_station, sizeof(old_station));
    assert(dash_network_start() == ESP_OK);
    expect_status(true, false, false, "", "idle");
    assert(!mock_ap_starts);
    mock_tick();
    mock_got_ip(&mock_sta, "Home", old_ip);
    mock_tick();
    pair_phone(&mock_sta, "0007");
    request(&mock_sta, "/api/setup", "{}", NULL, 401);
    request(&mock_sta, "/api/setup", "{}", token, 200);
    mock_tick();
    expect_status(true, true, true, "192.168.4.1", "idle");
    expect_http_link(&mock_ap, "idle", true); /* Old station already has an IP. */
    for (int i = 0; i < 4; ++i) request(&mock_sta, "/api/pair", "{\"code\":\"1234\"}", NULL, 403);
    request(&mock_ap, "/api/pair", "{\"code\":\"1234\"}", NULL, 403);
    request(&mock_sta, "/api/pair", "{\"code\":\"0007\"}", NULL, 429);
    expect_http_link(&mock_sta, "idle", true); /* Existing token survives new pairing failures. */
    submit("Home", "wrong-password", 202);
    expect_http_link(&mock_ap, "testing", true);
    mock_tick();
    assert(mock_sta_resets == 1 && !mock_writes);
    mock_drop_station();
    mock_tick();
    expect_status(true, true, false, "192.168.4.1", "failed");
    reconnect_old("failed");
    submit("New", "new-password", 202);
    mock_tick();
    mock_fail_commit = true;
    mock_got_ip(&mock_sta, "New", new_ip);
    mock_tick();
    expect_status(true, true, false, "192.168.4.1", "storage");
    reconnect_old("storage");
    submit("New", "new-password", 202);
    mock_tick();
    mock_got_ip(&mock_sta, "New", new_ip);
    mock_fail_close = true;
    mock_tick();
    expect_status(true, true, true, "192.168.4.1", "testing");
    assert(mock_commits == 1);
    mock_tick(); /* Retry a radio-mode failure even without another IP event. */
    expect_status(true, false, true, "10.0.0.23", "saved");
    assert(mock_ap_starts == 1 && mock_mode == WIFI_MODE_STA);
    expect_disk("New", "new-password");
    expect_http_link(&mock_sta, "saved", true);
    dash_network_setup();
    mock_tick();
    expect_status(true, true, true, "192.168.4.1", "idle");
    assert(mock_ap_starts == 2);
}

static void saved_offline(void)
{
    mock_seed(&old_station, sizeof(old_station));
    assert(dash_network_start() == ESP_OK);
    expect_status(true, false, false, "", "idle");
    mock_tick();
    for (unsigned i = 0; i < 7; ++i) {
        mock_drop_station();
        mock_tick();
        expect_status(true, false, false, "", "idle");
        mock_advance_ms(33000);
        mock_tick();
        assert(mock_connects == i + 2 && !mock_ap_starts);
    }
    mock_got_ip(&mock_sta, "Home", old_ip);
    mock_tick();
    expect_status(true, false, true, "192.168.1.19", "idle");
    mock_drop_station();
    mock_tick();
    expect_status(true, false, false, "", "idle");
    assert(!mock_ap_starts && !mock_writes);
}

static void phone_handoff(bool lost_ack, bool expire)
{
    assert(dash_network_start() == ESP_OK);
    const char *lan_host = mock_fail_mdns ? "10.0.0.23" : network_lan_host();
    assert(!strcmp(mock_dhcp_hostname, "a-board-021122abcdef"));
    assert(!strcmp(network_lan_host(), mock_fail_mdns ? "" : "a-board-021122abcdef.local"));
    pair_phone(&mock_ap, "0007");
    request(&mock_ap, "/", NULL, NULL, 200);
    assert(strstr(mock_policy, "/api/handoff-ready"));
    request(&mock_ap, "/api/wifi", "{\"ssid\":\"Home\",\"password\":\"original-pass\",\"handoff\":true}", token, 202);
    cJSON *json = cJSON_Parse(mock_response);
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "attempt"));
    const char *ticket = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "ticket"));
    const char *read_key = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "receipt"));
    const char *host = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "lan_host"));
    assert(id && strlen(id) == 16 && ticket && strlen(ticket) == 32);
    assert(read_key && strlen(read_key) == 16 && strcmp(read_key, id));
    assert(host && !strcmp(host, network_lan_host()));
    char ack[64], exchange[64], attempt[17], receipt[17];
    assert(strcmp(ticket, token));
    strcpy(attempt, id);
    strcpy(receipt, read_key);
    snprintf(ack, sizeof(ack), "{\"receipt\":\"%s\"}", receipt);
    snprintf(exchange, sizeof(exchange), "{\"ticket\":\"%s\"}", ticket);
    cJSON_Delete(json);
    request(&mock_ap, "/api/handoff-status", NULL, NULL, 403);
    mock_receipt = receipt;
    request(&mock_ap, "/api/handoff-status", NULL, NULL, 200);
    assert(strstr(mock_response, attempt) && strstr(mock_response, "\"result\":\"testing\"") && !strstr(mock_response, receipt));
    request(&mock_ap, "/api/handoff-ack", ack, NULL, 409);
    request(&mock_ap, "/api/handoff-ready", NULL, NULL, 403);
    mock_tick();
    mock_got_ip(&mock_sta, "Home", new_ip);
    mock_tick();
    expect_http_link(&mock_ap, "saved", true);
    request(&mock_ap, "/api/handoff-status", NULL, NULL, 200);
    assert(strstr(mock_response, "10.0.0.23") && strstr(mock_response, attempt) && !strstr(mock_response, token));
    mock_receipt = NULL;
    request(&mock_sta, "/api/handoff-ready", NULL, NULL, 200);
    assert(!strcmp(mock_response, "{\"ready\":false}"));
    request(&mock_sta, "/api/handoff", exchange, NULL, 403);
    if (!lost_ack) {
        request(&mock_ap, "/api/handoff-ack", "{\"receipt\":\"wrong\"}", NULL, 403);
        request(&mock_ap, "/api/handoff-ack", ack, NULL, 200);
    } else mock_advance_ms(1201);
    mock_tick();
    expect_status(true, false, true, "10.0.0.23", "saved");
    expect_disk("Home", "original-pass");
    mock_origin = "http://192.168.4.1";
    assert(mock_preflight(&mock_sta, lan_host, 0x0a000032, "/api/handoff-ready") == 204);
    assert(!strcmp(mock_allow_origin, mock_origin));
    assert(mock_request(&mock_sta, lan_host, 0x0a000032, NULL, "/api/handoff-ready", NULL) == 200);
    assert(strstr(mock_response, attempt) && strstr(mock_response, "\"ready\":true") && !strstr(mock_response, "ticket"));
    assert(!strcmp(mock_allow_origin, mock_origin));
    mock_origin = "http://other.local";
    request(&mock_sta, "/api/handoff-ready", NULL, NULL, 403);
    assert(!mock_allow_origin[0]);
    mock_origin = NULL;
    if (expire) {
        mock_advance_ms(300001);
        request(&mock_sta, "/api/handoff", exchange, NULL, 409);
    } else {
        request(&mock_sta, "/api/handoff", "{\"ticket\":\"wrong\"}", NULL, 403);
        assert(mock_request(&mock_sta, lan_host, 0x0a000032, NULL, "/api/handoff", exchange) == 200);
        assert(strstr(mock_response, token) && !mock_allow_origin[0]);
        request(&mock_sta, "/api/handoff", exchange, NULL, 409);
        request(&mock_sta, "/api/config", NULL, token, 200);
    }
    assert(mock_request(&mock_sta, "other.local", 0x0a000032, token, "/api/config", NULL) == 403);
}

static void search_api(void)
{
    assert(dash_network_start() == ESP_OK);
    request(&mock_ap, "/api/search", "{\"q\":\"宁德\"}", NULL, 401);
    pair_phone(&mock_ap, "0007");
    request(&mock_ap, "/api/search", "{}", token, 400);
    request(&mock_ap, "/api/search", "{\"q\":\"无匹配\"}", token, 503);
    request(&mock_ap, "/api/search", "{\"q\":\"宁德\"}", token, 200);
    assert(strstr(mock_response, "sz300750") && strstr(mock_response, "宁德时代") && strstr(mock_response, "\"source\":\"local\""));
    submit("Home", "original-pass", 202);
    mock_tick();
    mock_got_ip(&mock_sta, "Home", old_ip);
    mock_tick();
    request(&mock_sta, "/api/search", "{\"q\":\"宁德\"}", token, 200);
    assert(strstr(mock_response, "\"source\":\"online\""));
    request(&mock_sta, "/api/search", "{\"q\":\"无匹配\"}", token, 200);
    assert(strstr(mock_response, "\"items\":[]"));
}

static void connect_lan(void)
{
    mock_seed(&old_station, sizeof(old_station));
    assert(dash_network_start() == ESP_OK);
    mock_tick();
    mock_got_ip(&mock_sta, old_station.ssid, old_ip);
    mock_tick();
}

/* The loopback HTTP server forwards header fields and length-delimited bytes here.
 * Keep the same authenticated C handlers and persistent device state across requests. */
static void http_loopback(void)
{
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    connect_lan();
    char line[256], path[64], host[64], credential[48], type[48], encoding[48];
    int length;
    while (fgets(line, sizeof(line), stdin)) {
        assert(sscanf(line, "%63s %63s %47s %47s %47s %d", path, host, credential, type, encoding, &length) == 6);
        assert(length >= -1 && length <= 65536);
        char *body = NULL;
        if (length >= 0) {
            body = malloc((size_t)length + 1);
            assert(body && fread(body, 1, length, stdin) == (size_t)length);
            body[length] = '\0';
        }
        mock_content_type = strcmp(type, "-") ? type : NULL;
        mock_accept_encoding = strcmp(encoding, "-") ? encoding : NULL;
        int status = mock_request(&mock_sta, host, (old_ip & 0xffffff00) | 50,
                                  strcmp(credential, "-") ? credential : NULL, path, body);
        free(body);
        size_t size = mock_response_len;
        printf("%d %zu %s %s\n", status, size, mock_content_encoding[0] ? mock_content_encoding : "-", mock_response_type);
        assert(fwrite(mock_response, 1, size, stdout) == size);
        fflush(stdout);
    }
}

static void refresh_api(void)
{
    connect_lan();
    pair_phone(&mock_sta, device().pairing_code);

    const struct { int base; const char *set_json; int status, stored; } changes[] = {
        {5, "1", 200, 1}, {1, "10", 200, 10}, {10, "3", 200, 3}, {3, "30", 200, 30}, {30, "5", 200, 5},
        {5, "2", 400, 5}, {2, "1", 400, 5}, {5, "1.5", 400, 5}, {5, "\"3\"", 400, 5},
        {5, "65537", 400, 5}, {3, "1", 409, 5},
    };
    for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); ++i) {
        char body[80];
        snprintf(body, sizeof(body), "{\"base\":{\"refresh\":%d},\"set\":{\"refresh\":%s}}",
                 changes[i].base, changes[i].set_json);
        request(&mock_sta, "/api/config", body, token, changes[i].status);
        request(&mock_sta, "/api/config", NULL, token, 200);
        cJSON *cfg = cJSON_Parse(mock_response);
        assert(cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(cfg, "refresh")) == changes[i].stored);
        cJSON_Delete(cfg);
    }
}

static const char portfolio_path[] = "/api/portfolio";
static const char empty_portfolio[] = "{\"items\":[],\"cash_cent\":0,\"privacy\":0}";

static cJSON *parse_json(const char *text)
{
    cJSON *value = cJSON_ParseWithOpts(text, NULL, true);
    assert(value);
    return value;
}
static cJSON *field(const cJSON *obj, const char *key) { return cJSON_GetObjectItemCaseSensitive(obj, key); }

static void expect_json(const cJSON *expected)
{
    cJSON *actual = parse_json(mock_response);
    bool same = cJSON_Compare(actual, expected, true);
    if (!same) {
        char *want = cJSON_PrintUnformatted(expected);
        fprintf(stderr, "Expected %s\nReceived %s\n", want, mock_response);
        cJSON_free(want);
    }
    assert(same);
    cJSON_Delete(actual);
}

/* A successful POST supplies the same full snapshot as a fresh GET. */
static void portfolio_request(const char *body, int status, const cJSON *expected)
{
    request(&mock_sta, portfolio_path, body, token, status);
    if (status == 200) expect_json(expected);
    request(&mock_sta, portfolio_path, NULL, token, 200);
    expect_json(expected);
}
static void post_patch(cJSON *base, cJSON *set, int status, const cJSON *expected)
{
    cJSON *patch = cJSON_CreateObject();
    assert(cJSON_AddItemReferenceToObject(patch, "base", base));
    assert(cJSON_AddItemReferenceToObject(patch, "set", set));
    char *body = cJSON_PrintUnformatted(patch);
    assert(body);
    portfolio_request(body, status, expected);
    cJSON_free(body);
    cJSON_Delete(patch);
}
static void save_items(cJSON *rows, int status, const cJSON *expected)
{
    request(&mock_sta, portfolio_path, NULL, token, 200);
    cJSON *current = parse_json(mock_response), *base = cJSON_CreateObject(), *set = cJSON_CreateObject();
    assert(cJSON_AddItemReferenceToObject(base, "items", field(current, "items")));
    assert(cJSON_AddItemReferenceToObject(set, "items", rows));
    post_patch(base, set, status, expected);
    cJSON_Delete(set);
    cJSON_Delete(base);
    cJSON_Delete(current);
}
static cJSON *holding(const char *symbol, const char *name, asset_kind_t kind, int shares, int64_t cost)
{
    cJSON *row = cJSON_CreateObject();
    assert(cJSON_AddStringToObject(row, "symbol", symbol) && cJSON_AddStringToObject(row, "name", name));
    assert(cJSON_AddNumberToObject(row, "kind", kind) && cJSON_AddNumberToObject(row, "shares", shares));
    assert(cJSON_AddNumberToObject(row, "cost_milli", (double)cost));
    return row;
}

static void save_form(cJSON *draft, const time_t *stamps)
{
    cJSON *expected = parse_json(empty_portfolio), *row;
    int i = 0;
    cJSON_ArrayForEach(row, draft) {
        cJSON *saved = cJSON_Duplicate(row, true);
        cJSON_DeleteItemFromObjectCaseSensitive(saved, "updated_at");
        assert(cJSON_AddNumberToObject(saved, "updated_at", (double)stamps[i++]));
        assert(cJSON_AddItemToArray(field(expected, "items"), saved));
    }
    save_items(draft, 200, expected);
    cJSON_Delete(expected);
}
static void portfolio_form(void)
{
    cJSON *draft = cJSON_CreateArray();
    cJSON *stock = holding("sz000001", "平安银行", ASSET_STOCK, 100, 123456);
    cJSON *etf = holding("sh510300", "沪深三百ETF", ASSET_ETF, 200, -12345);
    const time_t start = 1796176800;
    mock_utc = start;
    assert(cJSON_AddItemToArray(draft, stock));
    save_form(draft, (time_t[]){start});
    ++mock_utc;
    assert(cJSON_AddItemToArray(draft, etf));
    save_form(draft, (time_t[]){start, start + 1});
    ++mock_utc;
    cJSON_SetNumberValue(field(stock, "shares"), 101);
    save_form(draft, (time_t[]){start + 2, start + 1});
    ++mock_utc;
    cJSON_SetNumberValue(field(etf, "cost_milli"), 0);
    save_form(draft, (time_t[]){start + 2, start + 3});
    ++mock_utc;
    assert(cJSON_SetValuestring(field(stock, "name"), "银行别名"));
    save_form(draft, (time_t[]){start + 2, start + 3});
    ++mock_utc;
    assert(cJSON_AddItemToArray(draft, cJSON_DetachItemFromArray(draft, 0)));
    save_form(draft, (time_t[]){start + 3, start + 2});
    ++mock_utc;
    cJSON_SetNumberValue(field(etf, "shares"), 300);
    assert(cJSON_AddNumberToObject(etf, "updated_at", 0)); /* Explicit backup time on an economic edit. */
    assert(cJSON_AddNumberToObject(stock, "updated_at", 1710000000));
    save_form(draft, (time_t[]){0, 1710000000});
    cJSON_Delete(draft);
}

static void portfolio_backup(void)
{
    static const struct { const char *prefix; asset_kind_t kind; int64_t cost; } types[] = {
        {"sh600", ASSET_STOCK, 9999999990LL}, {"sz159", ASSET_ETF, 0}, {"sh113", ASSET_BOND, -999999990LL},
    };
    cJSON *empty = parse_json(empty_portfolio), *expected = parse_json(empty_portfolio);
    cJSON *rows = field(expected, "items");
    cJSON_SetNumberValue(field(expected, "cash_cent"), 99999999900LL);
    cJSON_SetNumberValue(field(expected, "privacy"), 1);
    for (int i = 0; i < DASH_POS_MAX; ++i) {
        int type = i % 3;
        char symbol[10], name[DASH_NAME_LEN];
        snprintf(symbol, sizeof(symbol), "%s%03d", types[type].prefix, i);
        assert(snprintf(name, sizeof(name), "用于验证持仓中文证券别名在备份后完整保留%03d", i) == DASH_NAME_LEN - 1);
        cJSON *row = holding(symbol, name, types[type].kind, DASH_SHARES_MAX - i, types[type].cost);
        assert(cJSON_AddNumberToObject(row, "updated_at", i == DASH_POS_MAX - 1 ? 0 : 4102444800LL - i));
        assert(cJSON_AddItemToArray(rows, row));
    }
    post_patch(empty, expected, 200, expected);
    cJSON *backup = parse_json(mock_response), *edited = cJSON_Duplicate(backup, true);
    cJSON *edited_rows = field(edited, "items");
    assert(cJSON_SetValuestring(field(cJSON_GetArrayItem(edited_rows, DASH_POS_MAX - 1), "name"), "临时别名"));
    post_patch(backup, edited, 200, edited);
    post_patch(edited, backup, 200, expected); /* Both the backup and its CAS base are full. */
    assert(cJSON_AddItemToArray(edited_rows, holding("sz300750", "宁德时代", ASSET_STOCK, 1, 0)));
    post_patch(backup, edited, 400, expected);
    cJSON_Delete(edited);
    cJSON_Delete(backup);
    cJSON_Delete(expected);
    cJSON_Delete(empty);
}

static void portfolio_validation(void)
{
    cJSON *expected = parse_json(empty_portfolio), *rows = field(expected, "items");
    cJSON *bond = holding("sh113050", "南银转债", ASSET_BOND, 1, -1);
    assert(cJSON_AddNumberToObject(bond, "updated_at", 1705000000) && cJSON_AddItemToArray(rows, bond));
    save_items(rows, 200, expected);

    const struct { const char *key, *bad; } invalid[] = {
        {"shares", "-1"}, {"shares", "0"}, {"shares", "100000001"}, {"shares", "1.5"},
        {"cost_milli", "-999999991"}, {"cost_milli", "9999999991"}, {"cost_milli", "0.5"}, {"cost_milli", "\"100\""},
        {"updated_at", "-1"}, {"updated_at", "4102444801"}, {"updated_at", "1.5"}, {"updated_at", "null"},
        {"symbol", "\"sh12345\""}, {"kind", "4"}, {"name", "\"   \""},
        {"name", "\"用于验证持仓中文证券别名在备份后完整保留0001\""}, /* 64 UTF-8 bytes */
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        cJSON *bad = cJSON_Duplicate(rows, true);
        assert(cJSON_ReplaceItemInObjectCaseSensitive(cJSON_GetArrayItem(bad, 0), invalid[i].key, parse_json(invalid[i].bad)));
        save_items(bad, 400, expected);
        cJSON_Delete(bad);
    }
    cJSON *bad = cJSON_Duplicate(rows, true);
    assert(cJSON_AddItemToArray(bad, holding("sh113050", "重复代码", ASSET_BOND, 20, 1234)));
    save_items(bad, 400, expected);
    cJSON_DeleteItemFromArray(bad, 1);
    assert(cJSON_AddItemToArray(bad, holding("sh000001", "上证指数", ASSET_INDEX, 10, 0)));
    save_items(bad, 400, expected);
    cJSON_Delete(bad);

    const char *bad_cash[] = {"-1", "99999999901", "1.5"};
    for (size_t i = 0; i < sizeof(bad_cash) / sizeof(bad_cash[0]); ++i) {
        char body[96];
        snprintf(body, sizeof(body), "{\"base\":{\"cash_cent\":0},\"set\":{\"cash_cent\":%s}}", bad_cash[i]);
        portfolio_request(body, 400, expected);
    }
    assert(mock_portfolio_changes == 1 && !mock_refreshes);
    cJSON_Delete(expected);
}

static void portfolio_cas(void)
{
    cJSON *expected = parse_json(empty_portfolio);
    /* Two clients start at zero and save different fields from that original read. */
    cJSON_SetNumberValue(field(expected, "cash_cent"), 12345);
    portfolio_request("{\"base\":{\"cash_cent\":0},\"set\":{\"cash_cent\":12345}}", 200, expected);
    cJSON_SetNumberValue(field(expected, "privacy"), 1);
    portfolio_request("{\"base\":{\"privacy\":0},\"set\":{\"privacy\":1}}", 200, expected);
    assert(!mock_portfolio_changes && !mock_refreshes);

    cJSON *row = holding("sz300750", "宁德时代", ASSET_STOCK, 100, 123456);
    assert(cJSON_AddNumberToObject(row, "updated_at", 0) && cJSON_AddItemToArray(field(expected, "items"), row));
    save_items(field(expected, "items"), 200, expected);
    cJSON *base = parse_json(mock_response), *clear = parse_json(empty_portfolio);
    /* Stage an items removal first. A later stale cash value or invalid privacy rolls it back. */
    cJSON_SetNumberValue(field(base, "cash_cent"), 0);
    post_patch(base, clear, 409, expected);
    cJSON_SetNumberValue(field(base, "cash_cent"), 12345);
    cJSON_SetNumberValue(field(clear, "privacy"), 2);
    post_patch(base, clear, 400, expected);
    portfolio_request("{\"base\":{\"cash_cent\":12345},\"set\":{\"privacy\":0}}", 400, expected);
    assert(mock_portfolio_changes == 1 && !mock_refreshes);

    cJSON_SetNumberValue(field(row, "shares"), 101);
    save_items(field(expected, "items"), 200, expected);
    cJSON_SetNumberValue(field(clear, "privacy"), 0);
    post_patch(base, clear, 409, expected); /* Same symbol, but base still has 100 shares. */
    assert(mock_portfolio_changes == 2 && !mock_refreshes);
    cJSON_Delete(clear);
    cJSON_Delete(base);
    cJSON_Delete(expected);
}

static void concurrent_deposit(void)
{
    dash_portfolio_t before;
    dash_portfolio_get(&before);
    dash_portfolio_t next = before;
    next.cash_cent += 100;
    assert(dash_portfolio_replace(&before, &next) == ESP_OK);
}
static void portfolio_storage(void)
{
    cJSON *empty = parse_json(empty_portfolio), *expected = parse_json(empty_portfolio);
    cJSON *row = holding("sz000001", "平安银行", ASSET_STOCK, 100, 123456);
    assert(cJSON_AddNumberToObject(row, "updated_at", 1705000000) && cJSON_AddItemToArray(field(expected, "items"), row));
    cJSON_SetNumberValue(field(expected, "cash_cent"), 50000);
    cJSON_SetNumberValue(field(expected, "privacy"), 1);
    mock_fail_portfolio_save = true;
    post_patch(empty, expected, 503, empty);
    assert(!mock_portfolio_changes && !mock_refreshes);
    post_patch(empty, expected, 200, expected); /* Retry the identical request after storage recovers. */
    assert(mock_portfolio_changes == 1 && !mock_refreshes);
    post_patch(expected, expected, 200, expected);
    assert(mock_portfolio_changes == 1 && !mock_refreshes);

    /* The other writer wins the store revision between the handler's read and replace. */
    mock_before_portfolio_save = concurrent_deposit;
    cJSON_SetNumberValue(field(row, "shares"), 200);
    cJSON_SetNumberValue(field(expected, "cash_cent"), 50100);
    save_items(field(expected, "items"), 200, expected);
    mock_before_portfolio_save = concurrent_deposit;
    cJSON_SetNumberValue(field(expected, "cash_cent"), 50200);
    portfolio_request("{\"base\":{\"privacy\":1,\"cash_cent\":50100},\"set\":{\"privacy\":0,\"cash_cent\":1}}", 409, expected);
    assert(mock_portfolio_changes == 2 && !mock_refreshes);
    cJSON_Delete(expected);
    cJSON_Delete(empty);
}

static void preview_reply(const char *symbol, const char *expected)
{
    char body[40];
    snprintf(body, sizeof(body), "{\"symbol\":\"%s\"}", symbol);
    request(&mock_sta, "/api/preview", body, token, 200);
    cJSON *want = parse_json(expected);
    expect_json(want);
    cJSON_Delete(want);
}
static void portfolio_preview(void)
{
    cJSON *rows = cJSON_CreateArray();
    assert(cJSON_AddItemToArray(rows, holding("sz300750", "我的宁德", ASSET_STOCK, 100, 123456)));
    assert(cJSON_AddItemToArray(rows, holding("sh113050", "我的转债", ASSET_BOND, 10, 0)));
    save_form(rows, (time_t[]){mock_utc, mock_utc});
    preview_reply("sh113050", "{\"name\":\"我的转债\"}");
    preview_reply("sz300750", "{\"name\":\"我的宁德\"}");
    request(&mock_sta, "/api/config", "{\"base\":{\"watch\":[]},\"set\":{\"watch\":["
            "{\"symbol\":\"sz300750\",\"name\":\"自选别名\",\"kind\":0}]}}", token, 200);
    preview_reply("sz300750", "{\"name\":\"自选别名\"}");
    cJSON_DeleteItemFromArray(rows, 1);
    save_form(rows, (time_t[]){mock_utc});
    preview_reply("sh113050", "{}");
    cJSON_Delete(rows);
}

static double number(const cJSON *obj, const char *key)
{
    const cJSON *value = field(obj, key);
    assert(cJSON_IsNumber(value));
    return cJSON_GetNumberValue(value);
}

static void portfolio_summary(void)
{
    static const char path[] = "/api/portfolio/summary";
    request(&mock_sta, path, NULL, NULL, 401);
    assert(mock_valuation_copies == 0);
    request(&mock_sta, path, NULL, token, 200);
    cJSON *json = parse_json(mock_response), *sum = field(json, "summary");
    assert(number(sum, "count") == 0 && number(sum, "quoted") == 0 && cJSON_IsNull(field(sum, "pnl_bp")));
    assert(mock_valuation_copies == 1 && cJSON_GetArraySize(field(json, "positions")) == 0);
    cJSON_Delete(json);
    mock_utc = 1796176800;
    mock_market_stage = "连续竞价";
    mock_have_quote = true;
    mock_quote_price = 12.16; mock_quote_previous = 12.22; mock_quote_asof = mock_utc;
    ++mock_valuation_generation;
    cJSON *rows = cJSON_CreateArray();
    assert(cJSON_AddItemToArray(rows, holding("sz000001", "平安银行", ASSET_STOCK, 100, 123456)));
    assert(cJSON_AddItemToArray(rows, holding("sh510300", "沪深三百ETF", ASSET_ETF, 200, -12345)));
    save_form(rows, (time_t[]){mock_utc, mock_utc});
    cJSON_Delete(rows);
    request(&mock_sta, path, NULL, token, 200);
    json = parse_json(mock_response); sum = field(json, "summary");
    assert(number(sum, "count") == 2 && number(sum, "quoted") == 2 && number(sum, "asof") == mock_utc);
    assert(number(sum, "cash_cent") == 0 && number(sum, "market_value_cent") == 364800);
    assert(number(sum, "pnl_cent") == 266034 && number(sum, "pnl_bp") == 21549);
    assert(cJSON_IsTrue(field(sum, "estimated")) && cJSON_IsTrue(field(sum, "today_valid")));
    assert(number(sum, "today_pnl_cent") == -1800 && number(sum, "today_bp") == -49 && cJSON_IsNull(field(sum, "weight_bp")));
    const cJSON *pos = field(json, "positions"), *r = cJSON_GetArrayItem(pos, 0);
    assert(!strcmp(cJSON_GetStringValue(field(r, "symbol")), "sz000001") && number(r, "shares") == 100);
    assert(number(r, "cost_milli") == 123456 && number(r, "pnl_cent") == -1856);
    assert(number(cJSON_GetArrayItem(pos, 1), "pnl_cent") == 267890);
    double revision = number(json, "revision");
    request(&mock_sta, path, NULL, token, 200);
    expect_json(json);
    assert(mock_valuation_copies == 2);
    cJSON_Delete(json);
    /* A local session transition revalues even when price, book, and generations are stable. */
    mock_market_stage = "开市前";
    request(&mock_sta, path, NULL, token, 200);
    json = parse_json(mock_response); sum = field(json, "summary");
    assert(number(sum, "today_pnl_cent") == 0 && !cJSON_IsTrue(field(sum, "estimated")));
    assert(number(json, "revision") == revision && mock_valuation_copies == 2);
    cJSON_Delete(json);
    mock_have_quote = false;
    ++mock_valuation_generation;
    request(&mock_sta, path, NULL, token, 200);
    json = parse_json(mock_response); sum = field(json, "summary");
    assert(number(sum, "quoted") == 0 && !cJSON_IsTrue(field(sum, "today_valid")) && mock_valuation_copies == 3);
    assert(cJSON_IsNull(field(cJSON_GetArrayItem(field(json, "positions"), 0), "pnl_cent")));
    cJSON_Delete(json);
    request(&mock_sta, portfolio_path, "{\"base\":{\"cash_cent\":0},\"set\":{\"cash_cent\":1000}}", token, 200);
    request(&mock_sta, path, NULL, token, 200);
    json = parse_json(mock_response);
    assert(number(json, "revision") != revision && number(field(json, "summary"), "cash_cent") == 1000);
    assert(mock_valuation_copies == 4);
    cJSON_Delete(json);
}

/* The page is served raw, or from the gzip copy when the browser accepts it. */
static void portal_page(void)
{
    extern const char mock_page[] __asm__("_binary_portal_html_start"); /* the mock defines it under its linker name */
    connect_lan();
    request(&mock_sta, "/", NULL, NULL, 200);
    assert(!strcmp(mock_response_type, "text/html; charset=utf-8") && !strcmp(mock_response, mock_page));
    assert(strstr(mock_policy, "connect-src 'self'") && !strstr(mock_policy, "handoff-ready") && !mock_content_encoding[0]);
    const char *headers[] = {"br, gzip", "gzip;q=0, br", "xgzip", "GZip;q=0.5", "identity"};
    const bool packed[] = {true, false, false, true, false};
    for (size_t i = 0; i < sizeof(packed) / sizeof(packed[0]); ++i) {
        mock_accept_encoding = headers[i];
        request(&mock_sta, "/", NULL, NULL, 200);
        if (packed[i]) {
            assert(!strcmp(mock_content_encoding, "gzip"));
            assert(mock_response_len > 10 && !memcmp(mock_response, (unsigned char[]){0x1f, 0x8b, 0x08}, 3));
        } else {
            assert(!mock_content_encoding[0] && !strcmp(mock_response, mock_page));
        }
    }
    mock_accept_encoding = NULL;
}

static void portfolio_api(const char *name)
{
    connect_lan();
    request(&mock_sta, portfolio_path, NULL, NULL, 401);
    request(&mock_sta, portfolio_path, "{\"base\":{\"cash_cent\":0},\"set\":{\"cash_cent\":99}}", NULL, 401);
    request(&mock_sta, "/api/preview", "{\"symbol\":\"sh113050\"}", NULL, 401);
    pair_phone(&mock_sta, device().pairing_code);
    request(&mock_sta, portfolio_path, NULL, token, 200);
    cJSON *empty = parse_json(empty_portfolio);
    expect_json(empty);
    cJSON_Delete(empty);

    if (!strcmp(name, "portfolio-form")) portfolio_form();
    else if (!strcmp(name, "portfolio-backup")) portfolio_backup();
    else if (!strcmp(name, "portfolio-validation")) portfolio_validation();
    else if (!strcmp(name, "portfolio-cas")) portfolio_cas();
    else if (!strcmp(name, "portfolio-storage")) portfolio_storage();
    else if (!strcmp(name, "portfolio-preview")) portfolio_preview();
    else if (!strcmp(name, "portfolio-summary")) portfolio_summary();
    else assert(false);
}

static void portal_memory(void)
{
    connect_lan();
    const char *deposit = "{\"base\":{\"cash_cent\":0},\"set\":{\"cash_cent\":100}}";
    request(&mock_sta, portfolio_path, deposit, NULL, 401);
    pair_phone(&mock_sta, device().pairing_code);
    expect_http_link(&mock_sta, "idle", true);
    assert(!mock_list_allocations);
    mock_fail_list_alloc = true;
    request(&mock_sta, portfolio_path, deposit, token, 503);
    assert(!mock_list_allocations);
    cJSON *expected = parse_json(empty_portfolio);
    request(&mock_sta, portfolio_path, NULL, token, 200);
    expect_json(expected);
    cJSON_SetNumberValue(field(expected, "cash_cent"), 100);
    portfolio_request(deposit, 200, expected);
    request(&mock_sta, "/api/config", NULL, token, 200);
    request(&mock_sta, "/api/config", "{\"base\":{\"refresh\":5},\"set\":{\"refresh\":1}}", token, 200);
    preview_reply("sh600100", "{}");
    assert(mock_list_allocations == 1 && mock_list_bytes <= 36 * 1024);
    printf("portal list workspace %zu bytes\n", mock_list_bytes);
    cJSON_Delete(expected);
}

static void scan_list(void)
{
    const char *names[] = {"Desk 2.4G", "邻居", "Desk 2.4G"};
    assert(dash_network_start() == ESP_OK);
    pair_phone(&mock_ap, "0007");
    mock_scan_results(names, 3);
    request(&mock_ap, "/api/scan", "{}", token, 200);
    portal_network_t link = link_status();
    assert(!strcmp(link.scan_state, "scanning") && !link.count);
    request(&mock_ap, "/api/scan", "{}", token, 409);
    mock_tick();
    link = link_status();
    assert(!strcmp(link.scan_state, "ready") && link.count == 2 && !strcmp(link.networks[0], names[0]));
    expect_http_link(&mock_ap, "idle", false);
    assert(strstr(mock_response, "邻居") && strstr(mock_response, "\"scan_state\":\"ready\""));
    mock_scan_results(NULL, 0);
    request(&mock_ap, "/api/scan", "{}", token, 200);
    assert(link_status().count == 0);
    mock_tick();
    link = link_status();
    assert(!strcmp(link.scan_state, "ready") && !link.count);
    mock_scan_start_result = ESP_ERR_WIFI_TIMEOUT;
    request(&mock_ap, "/api/scan", "{}", token, 200);
    mock_tick();
    link = link_status();
    assert(!strcmp(link.scan_state, "error") && !link.count);
}

static void boot_record(const char *name)
{
    stored_station_t record = old_station;
    size_t size = sizeof(record);
    if (!strcmp(name, "short-blob")) --size;
    else if (!strcmp(name, "unterminated-ssid")) memset(record.ssid, 'x', sizeof(record.ssid));
    else if (!strcmp(name, "unterminated-password")) memset(record.password, 'x', sizeof(record.password));
    else if (!strcmp(name, "invalid-password")) strcpy(record.password, "123");
    else if (!strcmp(name, "open-router")) record.password[0] = '\0';
    else if (!strcmp(name, "oversized-blob")) ++size;
    else assert(false);
    unsigned char blob[sizeof(record) + 1] = {0};
    memcpy(blob, &record, sizeof(record));
    mock_seed(blob, size);
    assert(dash_network_start() == ESP_OK);
    bool valid = !strcmp(name, "open-router");
    expect_status(valid, !valid, false, valid ? "" : "192.168.4.1", "idle");
    mock_tick();
    assert(mock_connects == (unsigned)valid && !mock_writes);
}

/* Reconfigure the connected router through the AP, as in the on-board phone test. */
static void candidate_retry(void)
{
    mock_seed(&old_station, sizeof(old_station));
    assert(dash_network_start() == ESP_OK);
    mock_tick();
    mock_got_ip(&mock_sta, old_station.ssid, old_ip);
    mock_tick();
    dash_network_setup();
    mock_tick();
    pair_phone(&mock_ap, device().pairing_code);
    request(&mock_ap, "/api/wifi", "{\"ssid\":\"Home\",\"password\":\"original-pass\",\"handoff\":true}", token, 202);
    mock_drop_station_reason(WIFI_REASON_AUTH_FAIL); /* Old association, before the STA stop/start barrier. */
    mock_tick();
    assert(mock_sta_resets == 1 && mock_connects == 2);
    mock_advance_ms(2473);
    mock_drop_station_reason(WIFI_REASON_AUTH_EXPIRE);
    mock_tick();
    expect_status(true, true, false, "192.168.4.1", "testing");
    assert(!link_status().sta_ip[0] && !mock_writes && mock_connects == 2);
    request(&mock_ap, "/api/scan", "{}", token, 409);
    mock_advance_ms(1200);
    mock_tick();
    assert(mock_sta_resets == 1 && mock_connects == 3 && !strcmp(mock_selected_ssid, old_station.ssid));
    mock_got_ip(&mock_sta, "Previous", old_ip);
    mock_tick();
    assert(!strcmp(link_status().result, "testing") && !mock_writes);
    mock_got_ip(&mock_sta, old_station.ssid, new_ip);
    mock_tick();
    expect_status(true, true, true, "192.168.4.1", "saved");
    assert(!strcmp(link_status().sta_ip, "10.0.0.23"));
    network_handoff_ack();
    mock_tick();
    expect_status(true, false, true, "10.0.0.23", "saved");
    expect_disk(old_station.ssid, old_station.password);
    assert(!mock_writes && !mock_commits);
}

static void candidate_retry_limits(void)
{
    assert(dash_network_start() == ESP_OK);
    pair_phone(&mock_ap, device().pairing_code);
    const uint8_t hard[] = {WIFI_REASON_AUTH_FAIL, WIFI_REASON_HANDSHAKE_TIMEOUT, WIFI_REASON_UNSPECIFIED};
    for (size_t i = 0; i < sizeof(hard) / sizeof(hard[0]); ++i) {
        submit("Home", "wrong-pass", 202);
        mock_tick();
        unsigned connections = mock_connects;
        mock_drop_station_reason(hard[i]);
        mock_tick();
        expect_status(false, true, false, "192.168.4.1", "failed");
        assert(mock_connects == connections && !mock_writes);
    }
    submit("Home", "original-pass", 202);
    mock_tick();
    unsigned first = mock_connects;
    mock_drop_station_reason(WIFI_REASON_ASSOC_COMEBACK_TIME_TOO_LONG);
    mock_tick();
    assert(!strcmp(link_status().result, "testing"));
    mock_advance_ms(1200);
    mock_tick();
    assert(mock_connects == first + 1);
    mock_drop_station_reason(WIFI_REASON_AUTH_EXPIRE);
    mock_tick();
    expect_status(false, true, false, "192.168.4.1", "failed");
    mock_advance_ms(30000);
    mock_tick();
    assert(mock_connects == first + 1 && !mock_writes);
}

static void candidate_retry_deadline(void)
{
    assert(dash_network_start() == ESP_OK);
    pair_phone(&mock_ap, device().pairing_code);
    submit("Home", "original-pass", 202);
    int64_t start_ms = esp_timer_get_time() / 1000;
    mock_tick();
    mock_advance_ms(22000);
    mock_drop_station_reason(WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY);
    mock_tick();
    assert(!strcmp(link_status().result, "testing"));
    mock_advance_ms(1200);
    mock_tick();
    assert(mock_connects == 2);
    int64_t left_ms = start_ms + 25000 - esp_timer_get_time() / 1000;
    assert(left_ms > 0);
    mock_advance_ms((unsigned)left_ms);
    mock_tick();
    expect_status(false, true, false, "192.168.4.1", "failed");
    assert(mock_connects == 2 && !mock_writes);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *name = argv[1];
    if (!strcmp(name, "first-setup")) first_setup();
    else if (!strcmp(name, "phone-handoff")) phone_handoff(false, false);
    else if (!strcmp(name, "lost-handoff-ack")) phone_handoff(true, false);
    else if (!strcmp(name, "expired-handoff")) phone_handoff(true, true);
    else if (!strcmp(name, "numeric-handoff")) { mock_fail_mdns = true; phone_handoff(false, false); }
    else if (!strcmp(name, "scan-list")) scan_list();
    else if (!strcmp(name, "search-api")) search_api();
    else if (!strcmp(name, "refresh-api")) refresh_api();
    else if (!strcmp(name, "portal-memory")) portal_memory();
    else if (!strcmp(name, "http-loopback")) http_loopback();
    else if (!strcmp(name, "portal-page")) portal_page();
    else if (!strncmp(name, "portfolio-", 10)) portfolio_api(name);
    else if (!strcmp(name, "candidate-retry")) candidate_retry();
    else if (!strcmp(name, "candidate-retry-limits")) candidate_retry_limits();
    else if (!strcmp(name, "candidate-retry-deadline")) candidate_retry_deadline();
    else if (!strcmp(name, "manual-reconfigure")) manual_reconfigure();
    else if (!strcmp(name, "saved-offline")) saved_offline();
    else if (!strcmp(name, "radio-start-failure")) {
        mock_seed(&old_station, sizeof(old_station));
        mock_fail_start = true;
        assert(dash_network_start() != ESP_OK);
        expect_status(true, false, false, "", "idle");
        mock_fail_start = false;
        assert(dash_network_start() == ESP_OK);
        expect_status(true, false, false, "", "idle");
    } else if (!strcmp(name, "pin-zero") || !strcmp(name, "pin-maximum")) {
        mock_pin_sample = !strcmp(name, "pin-zero") ? 0 : 59999;
        assert(dash_network_start() == ESP_OK);
        assert(!strcmp(device().pairing_code, mock_pin_sample ? "9999" : "0000"));
        pair_phone(&mock_ap, device().pairing_code);
        expect_http_link(&mock_ap, "idle", false);
    } else if (!strcmp(name, "late-ap-address")) {
        mock_ap.addr = 0;
        assert(dash_network_start() == ESP_OK);
        expect_status(false, true, false, "", "idle");
        mock_ap.addr = 0xc0a80401;
        mock_tick();
        expect_status(false, true, false, "192.168.4.1", "idle");
        assert(mock_ap_starts == 1);
    } else boot_record(name);
    mock_stop_worker();
    return 0;
}
