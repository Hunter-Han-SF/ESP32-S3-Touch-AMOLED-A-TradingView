#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

#define DASH_WATCH_MAX 30
#define DASH_POS_MAX 30
#define DASH_QUOTES_MAX (DASH_WATCH_MAX + DASH_POS_MAX + 3)
#define DASH_TOP_PAGES 5
#define DASH_POINTS_MAX 300
#define DASH_NAME_LEN 64
#define DASH_SECTOR_MAX 9

#define DASH_COST_SCALE 10000LL
#define DASH_COST_MIN (-999999990LL)
#define DASH_COST_MAX 9999999990LL
#define DASH_SHARES_MAX 100000000LL
#define DASH_CASH_MAX 99999999900LL

typedef enum { ASSET_STOCK, ASSET_INDEX, ASSET_ETF, ASSET_BOND } asset_kind_t;
typedef enum { EDGE_TOP, EDGE_LEFT, EDGE_RIGHT, EDGE_BOTTOM } key_edge_t;
typedef enum { MODE_FIXED, MODE_ROTATE, MODE_EDGE_PAGES } orientation_mode_t;
typedef enum { POWER_SAVE_AUTO = 0, POWER_SAVE_ON = 1, POWER_SAVE_OFF = 2 } power_save_mode_t;
typedef enum { PAGE_CLOCK, PAGE_MARKET, PAGE_WATCH, PAGE_PORTFOLIO, PAGE_SETTINGS, PAGE_DETAIL } page_t;
typedef enum { PERIOD_MINUTE, PERIOD_DAY, PERIOD_WEEK, PERIOD_MONTH } chart_period_t;
typedef struct {
    char symbol[10];  /* exchange prefix plus six digits, e.g. sh000001 */
    char name[DASH_NAME_LEN];
    asset_kind_t kind;
} security_t;
typedef struct {
    security_t security;
    int64_t shares;      /* > 0, shares / ETF units / bond sheets */
    int64_t cost_milli;  /* unit cost * DASH_COST_SCALE (10000), allows <= 0 */
    time_t updated_at;   /* UTC time of the last position change, or 0 if unknown */
} position_t;
typedef struct {
    uint32_t revision;   /* increased by the store on a successful change */
    position_t items[DASH_POS_MAX];
    uint8_t count;
    int64_t cash_cent;   /* >= 0, available cash in CNY cents */
    bool privacy_mask;   /* mask monetary amounts & share counts on screen */
    uint8_t sort_mode;   /* market value, return, daily P&L, manual order */
    uint8_t col_mode;    /* floating P&L, daily P&L, market value/weight */
} dash_portfolio_t;
typedef struct {
    uint32_t revision; /* increased by the store on a successful change */
    security_t watch[DASH_WATCH_MAX];
    uint8_t count;
    key_edge_t edge;
    orientation_mode_t mode;
    page_t edge_page[4]; /* indexed by key_edge_t */
    uint16_t refresh_sec, sleep_sec;
    uint8_t brightness;
    bool green_up, sort_by_change, dim_clock;
    enum { SOURCE_AUTO, SOURCE_TENCENT, SOURCE_SINA } source_mode;
    power_save_mode_t power_save;
} dash_config_t;
typedef struct {
    char symbol[10], source[12];
    time_t asof, fetched;
    double price, previous, open, high, low, amount, volume;
    double bid[5], ask[5], bid_size[5], ask_size[5]; /* quantities in source-normalized units where supported */
} quote_t;
typedef struct {
    char code[12], name[DASH_NAME_LEN];
    double change_pct, turnover; /* signed percentage points and CNY */
    time_t asof;
} sector_row_t;
typedef struct {
    sector_row_t rows[DASH_SECTOR_MAX];
    size_t count;
    time_t asof, fetched;
} sector_snapshot_t;
typedef enum { SECTOR_WAITING, SECTOR_READY, SECTOR_CACHED, SECTOR_UNAVAILABLE } sector_state_t;
typedef struct {
    char stamp[12];  /* HHMM or YYYY-MM-DD */
    double open, close, high, low, volume, amount; /* cumulative intraday amount in CNY when known */
} chart_point_t;
typedef struct {
    char symbol[10], date[12];
    chart_period_t period;
    bool adjusted;
    size_t count;
    time_t fetched;
    chart_point_t points[DASH_POINTS_MAX];
} chart_t;
typedef struct {
    bool online, setup_ap;
    bool wifi_configured; /* Valid saved station credentials, including while offline. */
    char address[24], ap_ssid[32], pairing_code[5];
} network_status_t;
extern const security_t dash_indices[3];

/* Shared configuration is copied under lock. save is all-or-nothing. */
esp_err_t dash_store_init(void);
void dash_config_get(dash_config_t *out);
orientation_mode_t dash_orientation_mode(void);
power_save_mode_t dash_power_save_mode(void);
/* Read both revisions under the store lock without copying either list. */
void dash_store_revisions(uint32_t *config_revision, uint32_t *portfolio_revision);
esp_err_t dash_config_save(const dash_config_t *cfg);
/* Reject stale read/modify/write with ESP_ERR_INVALID_STATE. */
esp_err_t dash_config_replace(const dash_config_t *expected, const dash_config_t *cfg);
/* Portfolio and watch/settings are versioned independently; legacy NVS records are readable. */
void dash_portfolio_get(dash_portfolio_t *out);
esp_err_t dash_portfolio_save(const dash_portfolio_t *pf);
esp_err_t dash_portfolio_replace(const dash_portfolio_t *expected, const dash_portfolio_t *pf);
/* Read-only snapshots. Missing prices are signaled by false, missing numeric fields by NAN. */
uint64_t dash_quotes_generation(void);
/* Price changes invalidate position valuations; book-only updates don't. */
void dash_quote_generations(uint64_t *all_quotes, uint64_t *prices);
bool dash_quote_get(const char *symbol, quote_t *out);
void dash_quote_put(const quote_t *quote);
void dash_quotes_checkpoint(void);
/* Scheduling and translated market stage (all timestamps in China local time). */
void dash_data_start(void);
void dash_data_view(page_t page, const security_t *selected, chart_period_t period, bool awake, bool sectors);
void dash_data_refresh(void);
/* Wake the worker to recheck saved positions and its current subscriptions. */
void dash_data_portfolio_changed(void);
/* Always copies the display snapshot, zero-initialized when no rows are available. */
sector_state_t dash_sector_get(sector_snapshot_t *out);
bool dash_chart_get(const char *symbol, chart_period_t period, chart_t *out);
/* Real intraday observations for the visible watchlist rows; timestamps are UTC. */
#define DASH_SPARK_POINTS 20
#define DASH_SPARK_VISIBLE 8
typedef struct { time_t asof; double price; } dash_spark_point_t;
typedef struct { uint8_t count; dash_spark_point_t points[DASH_SPARK_POINTS]; } dash_watch_spark_t;
void dash_watch_spark_view(const char symbols[][10], size_t count);
uint32_t dash_watch_spark_generation(void);
bool dash_watch_spark_get(const char *symbol, dash_watch_spark_t *out);
const char *dash_market_stage(time_t now);
const char *dash_data_status(void);
/* Local networking + management. */
esp_err_t dash_network_start(void);
void dash_network_status(network_status_t *out);
void dash_network_setup(void);
/* Display and board inputs. */
esp_err_t dash_ui_start(void);
esp_err_t dash_board_start(void);
void dash_board_orientation(key_edge_t edge);
void dash_board_screen(bool on, uint8_t brightness);
typedef enum { INPUT_NEXT, INPUT_HOME, INPUT_BACK, INPUT_REFRESH, INPUT_POWER, INPUT_EDGE } board_action_t;
void dash_ui_input(board_action_t action, key_edge_t edge);
