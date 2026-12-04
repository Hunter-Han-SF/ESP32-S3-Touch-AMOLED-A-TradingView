/* Real IDF NVS Storage, PageManager, Page, hash lists and CRC run over 16 NOR sectors. */
#include "nvs_storage.hpp"
extern "C" {
#include "dashboard.h"
#include "calendar.h"
#include "freertos/semphr.h"
}
#include <array>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <vector>

#define CHECK(ok) do { if (!(ok)) { std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #ok); std::exit(1); } } while (0)
using Image = std::array<uint8_t, 65536>;
static constexpr size_t page_size = 4096;

class NorFlash : public nvs::Partition {
public:
    Image bytes;
    size_t programmed = 0, erases = 0;
    std::array<size_t, 16> wear{};
    std::vector<Image> *cuts = nullptr; // restart after each program/erase and inside multiword operations
    NorFlash() { bytes.fill(0xff); }
    const char *get_partition_name() override { return "nvs"; }
    uint32_t get_address() override { return 0x9000; }
    uint32_t get_size() override { return bytes.size(); }
    bool get_readonly() override { return false; }
    esp_err_t read_raw(size_t offset, void *dst, size_t len) override {
        CHECK(offset + len <= bytes.size());
        std::memcpy(dst, bytes.data() + offset, len);
        return ESP_OK;
    }
    esp_err_t read(size_t offset, void *dst, size_t len) override { return read_raw(offset, dst, len); }
    esp_err_t write_raw(size_t offset, const void *src, size_t len) override {
        CHECK(offset + len <= bytes.size());
        auto data = static_cast<const uint8_t *>(src);
        for (size_t i = 0; i < len; ++i) {
            CHECK((bytes[offset + i] & data[i]) == data[i]);
            bytes[offset + i] = data[i];
            if (cuts && i + 1 == (len / 2 & ~size_t(3)) && i + 1 < len) cuts->push_back(bytes);
        }
        if (cuts) cuts->push_back(bytes);
        programmed += len;
        return ESP_OK;
    }
    esp_err_t write(size_t offset, const void *src, size_t len) override { return write_raw(offset, src, len); }
    esp_err_t erase_range(size_t offset, size_t len) override {
        CHECK(offset % page_size == 0 && len == page_size && offset + len <= bytes.size());
        std::fill_n(bytes.begin() + offset, len / 2, 0xff);
        if (cuts) cuts->push_back(bytes);
        std::fill_n(bytes.begin() + offset + len / 2, len / 2, 0xff);
        if (cuts) cuts->push_back(bytes);
        ++erases;
        ++wear[offset / page_size];
        return ESP_OK;
    }
};
static NorFlash flash;
static nvs::Storage storage(&flash);
static size_t logical_bytes;
static esp_err_t last_blob_error;
extern "C" esp_err_t nvs_flash_init() { return storage.init(0, 16); }
extern "C" esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle) {
    uint8_t id;
    esp_err_t err = storage.createOrOpenNamespace(name, mode == NVS_READWRITE, id);
    if (err == ESP_OK) *handle = id;
    return err;
}
extern "C" esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *data, size_t n) {
    auto err = storage.writeItem(h, nvs::ItemType::BLOB, key, data, n);
    if (err == ESP_OK) logical_bytes += n;
    else last_blob_error = err;
    return err;
}
extern "C" esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *data, size_t *len) {
    size_t n = 0;
    esp_err_t err = storage.getItemDataSize(h, nvs::ItemType::BLOB, key, n);
    if (err != ESP_OK) return err;
    if (data && *len < n) return ESP_ERR_NVS_INVALID_LENGTH;
    *len = n;
    return data ? storage.readItem(h, nvs::ItemType::BLOB, key, data, n) : ESP_OK;
}
extern "C" esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *v) { return storage.readItem(h, key, *v); }
extern "C" esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v) { return storage.writeItem(h, key, v); }
extern "C" esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) { return storage.eraseItem(h, key); }
extern "C" esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; } // IDF 5.5.3 NVSHandleSimple writes through.
extern "C" void nvs_close(nvs_handle_t) { }
extern "C" SemaphoreHandle_t xSemaphoreCreateMutex() { return new bool(false); }
extern "C" int xSemaphoreTake(SemaphoreHandle_t m, uint32_t) { CHECK(!*m); *m = true; return 1; }
extern "C" int xSemaphoreGive(SemaphoreHandle_t m) { CHECK(*m); *m = false; return 1; }
extern "C" const char *esp_err_to_name(esp_err_t) { return "NVS host error"; }

static nvs_handle_t open_ns(const char *name) {
    nvs_handle_t h;
    CHECK(nvs_open(name, NVS_READWRITE, &h) == ESP_OK);
    return h;
}
static void aux_data() {
    auto phy = open_ns("phy");
    uint8_t calibration[1904] = {}, mac[6] = {}, wifi[98] = {};
    CHECK(nvs_set_blob(phy, "cal_data", calibration, sizeof(calibration)) == ESP_OK);
    CHECK(nvs_set_blob(phy, "cal_mac", mac, sizeof(mac)) == ESP_OK);
    CHECK(storage.writeItem(phy, "cal_version", uint32_t(1)) == ESP_OK);
    CHECK(nvs_set_blob(open_ns("dash_wifi"), "station_v1", wifi, sizeof(wifi)) == ESP_OK);
    CHECK(calendar_init() == ESP_OK);
    for (int year = 2027; year <= 2099; ++year) {
        char date[16];
        std::snprintf(date, sizeof(date), "%d-01-01", year);
        CHECK(calendar_import(year, date) == ESP_OK);
    }
}
static void baseline() {
    CHECK(nvs_flash_init() == ESP_OK);
    aux_data();
    auto h = open_ns("dashboard");
    uint8_t cfg[3244] = {}, pf[4187] = {};
    Image blob{};
    CHECK(nvs_set_blob(h, "cfg_v1", cfg, sizeof(cfg)) == ESP_OK);
    CHECK(nvs_set_blob(h, "pos_v1", pf, sizeof(pf)) == ESP_OK);
    CHECK(nvs_set_blob(h, "quotes_v1", blob.data(), 83 * 256) == ESP_OK);
    nvs_stats_t stats{};
    CHECK(storage.fillStats(stats) == ESP_OK);
    blob[0] = 1;
    auto err = nvs_set_blob(h, "quotes_v1", blob.data(), 83 * 256);
    std::printf("Raw 83-slot baseline: %zu used, %zu available before overwrite, second write 0x%x\n",
                stats.used_entries, stats.available_entries, err);
    CHECK(err == ESP_ERR_NVS_NOT_ENOUGH_SPACE);
}
using Blob = std::vector<uint8_t>;
static const char *logical_keys[] = {"cfg_v1", "pos_v1", "quotes_v1"};
static const char *second_keys[] = {"cfg_b", "pos_b", "quotes_b"};
static uint8_t selector(nvs::Storage &db, uint8_t id) {
    uint8_t v = 0;
    auto rc = db.readItem(id, "banks", v);
    CHECK(rc == ESP_OK || rc == ESP_ERR_NVS_NOT_FOUND);
    return v;
}
static const char *physical(uint8_t mask, const char *key) {
    for (int i = 0; i < 3; ++i) if (!std::strcmp(logical_keys[i], key) && (mask & (1 << i))) return second_keys[i];
    return key;
}
static Blob raw_blob(nvs::Storage &db, uint8_t id, const char *key) {
    size_t len;
    auto err = db.getItemDataSize(id, nvs::ItemType::BLOB, key, len);
    if (err != ESP_OK) std::fprintf(stderr, "Missing NVS key %s: 0x%x\n", key, err);
    CHECK(err == ESP_OK);
    Blob b(len);
    CHECK(db.readItem(id, nvs::ItemType::BLOB, key, b.data(), len) == ESP_OK);
    return b;
}
static int key_index(const char *key) {
    for (int i = 0; i < 3; ++i) if (!std::strcmp(key, logical_keys[i])) return i;
    CHECK(false); return 0;
}
static std::string part_name(int key, uint8_t mask, size_t index) {
    char part[8];
    std::snprintf(part, sizeof(part), "%c%c%02u", "cpq"[key], mask & (1 << key) ? 'b' : 'a', unsigned(index));
    return part;
}
static Blob read_blob(nvs::Storage &db, const char *ns, const char *key) {
    uint8_t id;
    CHECK(db.createOrOpenNamespace(ns, false, id) == ESP_OK);
    if (std::strcmp(ns, "dashboard")) return raw_blob(db, id, key);
    uint8_t mask = selector(db, id);
    Blob b = raw_blob(db, id, physical(mask, key));
    if (b.size() != 4) return b;
    CHECK(b[0] == 'D' && b[1] == '2');
    size_t size = b[2] + 256u * b[3];
    b.clear();
    int index = key_index(key);
    for (size_t off = 0; off < size; off += 384) {
        auto part = raw_blob(db, id, part_name(index, mask, off / 384).c_str());
        CHECK(part.size() == std::min(size - off, size_t(384)));
        b.insert(b.end(), part.begin(), part.end());
    }
    return b;
}
static constexpr int rounds = 128;
static security_t security(int i, int tick) {
    if (i < 3) return dash_indices[i];
    security_t s{};
    const bool watch = i < 3 + DASH_WATCH_MAX;
    std::snprintf(s.symbol, sizeof(s.symbol), "%s%06d", watch ? "sz" : "sh", (watch ? 1000 : 600000) + i);
    for (unsigned j = 0; j < sizeof(s.name) - 1; ++j) s.name[j] = '!' + (i * 17 + tick + j * 23) % 92;
    s.kind = static_cast<asset_kind_t>(i % 3 == 0 ? ASSET_ETF : i % 3 == 1 ? ASSET_STOCK : ASSET_BOND);
    return s;
}
static dash_config_t config_at(int tick) {
    dash_config_t cfg{};
    cfg.count = DASH_WATCH_MAX;
    cfg.edge = EDGE_RIGHT;
    cfg.mode = MODE_EDGE_PAGES;
    cfg.edge_page[0] = PAGE_PORTFOLIO;
    cfg.edge_page[1] = PAGE_WATCH;
    cfg.edge_page[2] = PAGE_CLOCK;
    cfg.edge_page[3] = PAGE_MARKET;
    cfg.refresh_sec = 3;
    cfg.sleep_sec = 120;
    cfg.brightness = 1 + tick % 100;
    cfg.power_save = static_cast<power_save_mode_t>(tick % 3);
    cfg.green_up = cfg.dim_clock = cfg.sort_by_change = true;
    for (int i = 0; i < DASH_WATCH_MAX; ++i) cfg.watch[i] = security(i + 3, tick);
    return cfg;
}
static dash_portfolio_t portfolio_at(int tick) {
    dash_portfolio_t pf{};
    pf.count = DASH_POS_MAX;
    pf.cash_cent = DASH_CASH_MAX - tick;
    pf.privacy_mask = true;
    pf.sort_mode = 3;
    pf.col_mode = 2;
    for (int i = 0; i < DASH_WATCH_MAX; ++i) {
        auto &p = pf.items[i];
        p.security = security(i + 3 + DASH_WATCH_MAX, tick);
        p.shares = DASH_SHARES_MAX - 17 * i - tick;
        p.cost_milli = i % 2 ? DASH_COST_MAX - tick : DASH_COST_MIN + tick;
        p.updated_at = 4102444800LL - tick;
    }
    return pf;
}
static quote_t quote_at(int i, int tick) {
    quote_t q{};
    auto s = security(i, tick);
    std::strcpy(q.symbol, s.symbol);
    std::snprintf(q.source, sizeof(q.source), "S%05d%05d", i, tick);
    q.asof = 1750000000 + tick;
    q.fetched = tick % 8 == 1 || tick % 8 == 2 ? q.asof + 1 : (INT64_C(1) << 45) + tick;
    uint64_t random = 1 + 83 * tick + i;
    for (size_t off = offsetof(quote_t, price); off < sizeof(q); off += sizeof(double)) {
        random = random * UINT64_C(6364136223846793005) + 1;
        uint64_t bits = UINT64_C(0x4020000000000000) | (random >> 12);
        std::memcpy(reinterpret_cast<uint8_t *>(&q) + off, &bits, sizeof(bits));
    }
    return q;
}
static void checkpoint(int tick) {
    for (int i = 0; i < DASH_QUOTES_MAX; ++i) {
        auto q = quote_at(i, tick);
        dash_quote_put(&q);
    }
    size_t prior = logical_bytes;
    dash_quotes_checkpoint();
    CHECK(logical_bytes > prior); // public checkpoint logs failures and retries on a later call
}
static void verify_reboot(int tick) {
    dash_config_t cfg{};
    dash_portfolio_t pf{};
    dash_config_get(&cfg);
    dash_portfolio_get(&pf);
    auto a = config_at(tick);
    auto b = portfolio_at(tick);
    CHECK(cfg.brightness == a.brightness && cfg.count == DASH_WATCH_MAX && pf.count == DASH_POS_MAX && pf.cash_cent == b.cash_cent);
    CHECK(cfg.mode == a.mode && !std::memcmp(cfg.edge_page, a.edge_page, sizeof(cfg.edge_page)));
    CHECK(cfg.power_save == a.power_save && dash_power_save_mode() == a.power_save);
    CHECK(pf.privacy_mask && pf.sort_mode == 3 && pf.col_mode == 2);
    for (int i = 0; i < DASH_WATCH_MAX; ++i) {
        CHECK(!std::memcmp(&cfg.watch[i], &a.watch[i], sizeof(security_t)));
        CHECK(!std::memcmp(&pf.items[i], &b.items[i], sizeof(position_t)));
    }
    for (int i = 0; i < DASH_QUOTES_MAX; ++i) {
        quote_t q;
        auto expected = quote_at(i, tick);
        CHECK(dash_quote_get(expected.symbol, &q) && !std::memcmp(&q, &expected, sizeof(q)));
    }
}
static void write_image(const char *name, const Image &bytes) {
    auto f = std::fopen(name, "wb");
    CHECK(f && std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size());
    CHECK(!std::fclose(f));
}
static void load_image(const char *name) {
    auto f = std::fopen(name, "rb");
    CHECK(f && std::fread(flash.bytes.data(), 1, flash.bytes.size(), f) == flash.bytes.size());
    CHECK(!std::fclose(f));
}
static Blob fixture(const char *key) {
    std::string name = std::string("dashboard.") + key;
    auto f = std::fopen(name.c_str(), "rb");
    CHECK(f && !std::fseek(f, 0, SEEK_END));
    auto len = std::ftell(f);
    CHECK(len > 0);
    std::rewind(f);
    Blob result(static_cast<size_t>(len));
    CHECK(std::fread(result.data(), 1, result.size(), f) == result.size());
    CHECK(!std::fclose(f));
    return result;
}
static size_t peak_entries, cuts_checked, transactions_checked;
static bool save_boundary_images = true;
static void verify_cuts(const std::vector<Image> &cuts, const char *key, const Blob &old, const Blob &next) {
    size_t old_count = 0, new_count = 0;
    const Image *last_old = nullptr, *first_new = nullptr;
    for (const auto &image : cuts) {
        size_t entries = 0;
        for (size_t page = 0; page < image.size(); page += page_size) {
            for (unsigned i = 0; i < 126; ++i) {
                if (((image[page + 32 + i / 4] >> (2 * (i % 4))) & 3u) == 2) ++entries;
            }
        }
        peak_entries = std::max(peak_entries, entries);
        NorFlash reboot;
        reboot.bytes = image;
        nvs::Storage db(&reboot);
        CHECK(db.init(0, 16) == ESP_OK);
        Blob value = read_blob(db, "dashboard", key);
        if (value == old) { ++old_count; last_old = &image; }
        else {
            CHECK(value == next);
            ++new_count;
            if (!first_new) first_new = &image;
        }
        uint8_t id;
        CHECK(db.createOrOpenNamespace("dashboard", false, id) == ESP_OK);
        int slot = key_index(key);
        uint8_t next_mask = selector(db, id) ^ (1u << slot);
        const char *inactive = physical(next_mask, key);
        for (size_t i = 0; i < 43; ++i) {
            auto rc = db.eraseItem(id, part_name(slot, next_mask, i).c_str());
            CHECK(rc == ESP_OK || rc == ESP_ERR_NVS_NOT_FOUND);
        }
        auto rc = db.eraseItem(id, inactive);
        CHECK(rc == ESP_OK || rc == ESP_ERR_NVS_NOT_FOUND);
        for (size_t off = 0; off < next.size(); off += 384) {
            CHECK(db.writeItem(id, nvs::ItemType::BLOB, part_name(slot, next_mask, off / 384).c_str(),
                                next.data() + off, std::min(size_t(384), next.size() - off)) == ESP_OK);
        }
        uint8_t header[] = {'D', '2', (uint8_t)next.size(), (uint8_t)(next.size() >> 8)};
        CHECK(db.writeItem(id, nvs::ItemType::BLOB, inactive, header, sizeof(header)) == ESP_OK);
        CHECK(db.writeItem(id, "banks", next_mask) == ESP_OK);
        CHECK(read_blob(db, "dashboard", key) == next);
        for (auto other : {"cfg_v1", "pos_v1", "quotes_v1"}) {
            if (std::strcmp(other, key)) CHECK(read_blob(db, "dashboard", other) == read_blob(storage, "dashboard", other));
        }
        CHECK(read_blob(db, "dash_wifi", "station_v1") == read_blob(storage, "dash_wifi", "station_v1"));
        CHECK(read_blob(db, "trade_calendar", "v1_2099") == read_blob(storage, "trade_calendar", "v1_2099"));
    }
    CHECK(old_count && new_count);
    cuts_checked += cuts.size();
    ++transactions_checked;
    if (save_boundary_images) {
        std::string prefix = std::string("cut-") + key + "-" + std::to_string(cuts.size());
        write_image((prefix + "-old.bin").c_str(), *last_old);
        write_image((prefix + "-new.bin").c_str(), *first_new);
    }
    std::printf("%s: %zu cuts (%zu old / %zu new); every remount and retry succeeded\n",
                key, cuts.size(), old_count, new_count);
}
template<typename F> static void trace_update(const char *key, F update) {
    auto before = read_blob(storage, "dashboard", key);
    std::vector<Image> cuts{flash.bytes};
    flash.cuts = &cuts;
    update();
    flash.cuts = nullptr;
    auto after = read_blob(storage, "dashboard", key);
    CHECK(before != after);
    verify_cuts(cuts, key, before, after);
}
static void seed_legacy() {
    CHECK(nvs_flash_init() == ESP_OK);
    aux_data();
    auto h = open_ns("dashboard");
    for (auto key : logical_keys) {
        auto bytes = fixture(key);
        CHECK(nvs_set_blob(h, key, bytes.data(), bytes.size()) == ESP_OK);
    }
    write_image("flash.bin", flash.bytes);
}
static void upgrade() {
    load_image("flash.bin");
    auto old = fixture("quotes_v1");
    std::vector<Image> cuts{flash.bytes};
    flash.cuts = &cuts;
    CHECK(dash_store_init() == ESP_OK);
    flash.cuts = nullptr;
    dash_config_t cfg;
    dash_portfolio_t pf;
    dash_config_get(&cfg);
    dash_portfolio_get(&pf);
    CHECK(cfg.count == 20 && cfg.revision == 375 && pf.count == 20 && pf.revision == 492);
    for (int i = 0; i < 43; ++i) {
        const uint8_t *row = old.data() + 256 * i;
        quote_t q;
        CHECK(dash_quote_get(reinterpret_cast<const char *>(row), &q));
        CHECK(!std::memcmp(&q, row, 256));
    }
    verify_cuts(cuts, "quotes_v1", old, read_blob(storage, "dashboard", "quotes_v1"));
    write_image("flash.bin", flash.bytes);
}
static void update_aux(int t) {
    uint8_t wifi[98] = {};
    std::snprintf(reinterpret_cast<char *>(wifi), 33, "stress-%d", t);
    CHECK(nvs_set_blob(open_ns("dash_wifi"), "station_v1", wifi, sizeof(wifi)) == ESP_OK);
    int year = 2027 + (t - 1) % 73;
    char date[16];
    std::snprintf(date, sizeof(date), "%d-01-%02d", year, 2 + (t / 73) % 28);
    CHECK(calendar_import(year, date) == ESP_OK);
}
static void verify_aux_after_reboot() {
    Blob wanted_wifi(98);
    std::snprintf(reinterpret_cast<char *>(wanted_wifi.data()), 33, "stress-%d", rounds);
    CHECK(read_blob(storage, "dash_wifi", "station_v1") == wanted_wifi);
    CHECK(read_blob(storage, "phy", "cal_data") == Blob(1904));
    CHECK(read_blob(storage, "phy", "cal_mac") == Blob(6));
    uint32_t version = 0;
    CHECK(storage.readItem(open_ns("phy"), "cal_version", version) == ESP_OK && version == 1);
    for (int year = 2027; year <= 2099; ++year) {
        int last = year - 2027 + 1;
        if (last + 73 <= rounds) last += 73;
        int day = 2 + (last / 73) % 28;
        Blob bitmap(46);
        bitmap[(day - 1) / 8] = (uint8_t)(1u << ((day - 1) % 8));
        char key[16];
        std::snprintf(key, sizeof(key), "v1_%d", year);
        CHECK(read_blob(storage, "trade_calendar", key) == bitmap);
    }
}
static void stress(bool all_cuts) {
    load_image("flash.bin");
    CHECK(dash_store_init() == ESP_OK);
    CHECK(calendar_init() == ESP_OK);
    size_t min_available = SIZE_MAX, max_used = 0;
    size_t start_erases = flash.erases, start_write = flash.programmed, start_logical = logical_bytes;
    size_t quote_erases = 0, quote_written = 0, quote_logical = 0;
    for (int t = 1; t <= rounds; ++t) {
        auto cfg = config_at(t);
        auto pf = portfolio_at(t);
        auto save_cfg = [&] { CHECK(dash_config_save(&cfg) == ESP_OK); };
        auto save_pf = [&] { CHECK(dash_portfolio_save(&pf) == ESP_OK); };
        save_boundary_images = t >= rounds - 1;
        if (all_cuts || t == rounds) { trace_update("cfg_v1", save_cfg); trace_update("pos_v1", save_pf); }
        else { save_cfg(); save_pf(); }
        update_aux(t);
        size_t e = flash.erases, p = flash.programmed, l = logical_bytes;
        if (all_cuts || t >= rounds - 1) trace_update("quotes_v1", [&] { checkpoint(t); });
        else checkpoint(t);
        quote_erases += flash.erases - e;
        quote_written += flash.programmed - p;
        quote_logical += logical_bytes - l;
        nvs_stats_t stats{};
        CHECK(storage.fillStats(stats) == ESP_OK && stats.total_entries == 2016);
        min_available = std::min(min_available, stats.available_entries);
        max_used = std::max(max_used, stats.used_entries);
    }
    std::printf("%d rounds, 16 x 4096, 126 entries/page: max used %zu, min available %zu, peak written during traced COW/GC %zu\n",
                rounds, max_used, min_available, peak_entries);
    std::printf("All updates: logical %zu, program %zu, sector erases %zu; checkpoints: logical %zu, program %zu, erases %zu\n",
                logical_bytes - start_logical, flash.programmed - start_write, flash.erases - start_erases,
                quote_logical, quote_written, quote_erases);
    std::printf("Full-load mount/retry checks: %zu cuts across %zu transactions (legacy migration checked separately)\n",
                cuts_checked, transactions_checked);
    std::printf("Sector erase counts (GC included):");
    for (size_t n : flash.wear) std::printf(" %zu", n);
    std::putchar('\n');
    write_image("flash.bin", flash.bytes);
}
/* The runner recompiles the SAME production store with only the two capacities
 * set to 40. Start it from the identical deployed image and require an actual
 * NVS space error when its complete replacement no longer fits. */
static void capacity40() {
    CHECK(DASH_WATCH_MAX == 40 && DASH_POS_MAX == 40);
    load_image("flash.bin");
    CHECK(dash_store_init() == ESP_OK && calendar_init() == ESP_OK);
    for (int t = 1; t <= rounds; ++t) {
        auto cfg = config_at(t);
        auto pf = portfolio_at(t);
        CHECK(dash_config_save(&cfg) == ESP_OK && dash_portfolio_save(&pf) == ESP_OK);
        update_aux(t);
        nvs_stats_t stats{};
        CHECK(storage.fillStats(stats) == ESP_OK);
        last_blob_error = ESP_OK;
        for (int i = 0; i < DASH_QUOTES_MAX; ++i) {
            auto q = quote_at(i, t);
            dash_quote_put(&q);
        }
        dash_quotes_checkpoint();
        if (last_blob_error != ESP_OK) {
            CHECK(last_blob_error == ESP_ERR_NVS_NOT_ENOUGH_SPACE);
            std::printf("Same 384-byte banks at 40/40: round %d failed 0x%x, %zu used / %zu available before checkpoint\n",
                        t, last_blob_error, stats.used_entries, stats.available_entries);
            return;
        }
    }
    CHECK(false);
}
int main(int argc, char **argv) {
    CHECK(argc == 2 || argc == 3);
    if (!std::strcmp(argv[1], "baseline")) baseline();
    else if (!std::strcmp(argv[1], "capacity40")) capacity40();
    else if (!std::strcmp(argv[1], "seed-legacy")) seed_legacy();
    else if (!std::strcmp(argv[1], "upgrade")) upgrade();
    else if (!std::strcmp(argv[1], "stress") || !std::strcmp(argv[1], "all-cuts")) stress(!std::strcmp(argv[1], "all-cuts"));
    else if (!std::strcmp(argv[1], "resume")) {
        CHECK(argc == 3);
        load_image(argv[2]);
        CHECK(dash_store_init() == ESP_OK);
        auto cfg = config_at(1000);
        auto pf = portfolio_at(1000);
        CHECK(dash_config_save(&cfg) == ESP_OK && dash_portfolio_save(&pf) == ESP_OK);
        checkpoint(1000);
        verify_reboot(1000);
    } else {
        CHECK(!std::strcmp(argv[1], "reboot"));
        load_image("flash.bin");
        CHECK(dash_store_init() == ESP_OK);
        verify_reboot(rounds);
        verify_aux_after_reboot();
        std::puts("Cold restart: 30 + 30 full records, 63 quotes, all 73 calendars, WiFi and PHY recovered");
    }
    return 0;
}
