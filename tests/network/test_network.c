#include "network.h"
#include "lookup.h"
#include "mock_sdk.h"
#include "cJSON.h"
#include <assert.h>
#include <stdio.h>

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

static void refresh_api(void)
{
    mock_seed(&old_station, sizeof(old_station));
    assert(dash_network_start() == ESP_OK);
    mock_tick();
    mock_got_ip(&mock_sta, old_station.ssid, old_ip);
    mock_tick();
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
