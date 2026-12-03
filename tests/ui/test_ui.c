#include "host.h"
#include "board.h"
#include "bsp/esp-bsp.h"

static network_status_t net = {.address = "192.168.4.1", .ap_ssid = "A-Board-ABC234", .pairing_code = "0042"};
static dash_config_t cfg;
static page_t page;
static key_edge_t edge;
static unsigned saves;
static void (*before_replace)(void);

/* The firmware UI calls this wrapper. Phone writes and revision checks use the
 * production store backed by the same file-based NVS mock as the store tests. */
esp_err_t ui_test_replace(const dash_config_t *expected, const dash_config_t *candidate) {
    if (before_replace) { before_replace(); before_replace = NULL; }
    esp_err_t err = dash_config_replace(expected, candidate);
    if (err == ESP_OK) ++saves;
    dash_config_get(&cfg);
    return err;
}
static void phone_mode(orientation_mode_t mode) {
    dash_config_get(&cfg);
    cfg.mode = mode;
    CHECK(dash_config_save(&cfg) == ESP_OK);
    dash_config_get(&cfg);
}
void dash_board_orientation(key_edge_t e) { edge = e; }
void dash_board_screen(bool on, uint8_t brightness) { (void)on; (void)brightness; }
bool dash_board_power(bool *usb, bool *battery, bool *charging) {
    *usb = *battery = true;
    *charging = false;
    return true;
}
esp_err_t esp_lv_adapter_lock(int32_t timeout_ms) { (void)timeout_ms; return ESP_OK; }
void esp_lv_adapter_unlock(void) {}
void dash_network_status(network_status_t *out) { *out = net; }
void dash_network_setup(void) {}
void dash_data_view(page_t p, const security_t *security, chart_period_t period, bool awake) {
    (void)security; (void)period; (void)awake;
    page = p;
}
void dash_data_refresh(void) {}
const char *dash_market_stage(time_t now) { (void)now; return "连续竞价"; }
const char *dash_data_status(void) { return "腾讯"; }
bool dash_chart_get(const char *symbol, chart_period_t period, chart_t *out) {
    (void)symbol; (void)period; (void)out;
    return false;
}

#include "placement_cases.inc"

static void first_connection(bool delayed, const char *frames) {
    net.setup_ap = true;
    CHECK(dash_ui_start() == ESP_OK && any("0042"));
    net.online = true;  /* provisional router IP before credentials are saved */
    pump(800);
    CHECK(any("0042") && !any("Wi-Fi 已连接"));
    net.wifi_configured = true;
    if (delayed) {
        net.online = false;
        pump(800);
        CHECK(page == PAGE_MARKET && !any("0042") && !any("Wi-Fi 已连接"));
        net.online = true;
        pump(800);
        CHECK(!any("Wi-Fi 已连接"));  /* AP still finishing the phone response */
    }
    net.setup_ap = false;
    strcpy(net.address, "10.0.0.7");
    pump(800);
    CHECK(page == PAGE_MARKET && any("Wi-Fi 已连接") && !any("配对码") && !find_class(screen, &lv_qrcode_class));
    if (frames) snapshot(frames, "wifi-connected");
    pump(3000);
    CHECK(!any("Wi-Fi 已连接"));
    net.online = false; pump(800);
    net.online = true; pump(800);
    CHECK(!any("Wi-Fi 已连接"));
    puts("PASS first Wi-Fi connection, removal of setup details and one-time status");
}

int main(int argc, char **argv) {
    CHECK(argc >= 2 && dash_store_init() == ESP_OK);
    dash_config_get(&cfg);
    const char *frames = argc > 2 ? argv[2] : NULL;
    if (!strcmp(argv[1], "reload")) {
        const page_t expected[] = {PAGE_CLOCK, PAGE_CLOCK, PAGE_WATCH, PAGE_MARKET};
        CHECK(cfg.mode == MODE_ROTATE && cfg.edge == EDGE_TOP && !memcmp(cfg.edge_page, expected, sizeof(expected)));
        puts("PASS saved mappings survive a process restart");
        return 0;
    }
    host_init();
    if (!strcmp(argv[1], "placement")) placement_cases(frames);
    else if (!strcmp(argv[1], "direct")) first_connection(false, frames);
    else if (!strcmp(argv[1], "delayed")) first_connection(true, NULL);
    else {
        CHECK(!strcmp(argv[1], "configured"));
        net.wifi_configured = true;  /* already configured but offline at cold boot */
        CHECK(dash_ui_start() == ESP_OK && page == PAGE_MARKET && !any("配对码"));
        net.online = true; pump(800);
        CHECK(!any("Wi-Fi 已连接"));
        puts("PASS configured cold boot retains normal offline and reconnection behavior");
    }
    return 0;
}
