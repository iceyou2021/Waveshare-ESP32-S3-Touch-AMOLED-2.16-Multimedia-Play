#include "tools_ui.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "assistant_ui.h"
#include "assistant_wifi.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "media_settings.h"
#include "weather_places.h"
LV_FONT_DECLARE(ui_font_places);
#include "nvs.h"
#include "ui_fonts.h"
#include "ui_input.h"
#include "ui_transition.h"

static const uint32_t BG = 0x0b111a, CARD = 0x182332, LINE = 0x28384d;
static const uint32_t TEXT = 0xedf3fa, MUTED = 0x8d9db3, ACCENT = 0x68cfb1;
static const char *TAG = "tools";

static esp_codec_dev_handle_t mic;
static lv_obj_t *page;
static int tool;
static bool meter_open;
static bool closing_quietly;

// --- sound meter ------------------------------------------------------------
static lv_obj_t *meter_value, *meter_bar, *meter_peak_text, *meter_hint;
static int meter_peak;
static int64_t meter_next;
static int64_t meter_warm_until;
static int64_t meter_log_at;
static int meter_logs;

// --- weather ----------------------------------------------------------------
enum { FORECAST_DAYS = 5 };

static lv_obj_t *weather_temp, *weather_desc, *weather_detail;
static lv_obj_t *weather_status, *weather_refresh;
// One small card per day: 今天 / 明天 / 周X, high, low and the condition.
static lv_obj_t *forecast_day[FORECAST_DAYS], *forecast_date[FORECAST_DAYS];
static lv_obj_t *forecast_high[FORECAST_DAYS], *forecast_low[FORECAST_DAYS];
static lv_obj_t *forecast_desc[FORECAST_DAYS];
static atomic_int weather_state;         // 0 idle, 1 running, 2 done, 3 failed
static const weather_city_t *weather_request_city;
static weather_city_t weather_snapshot;
static char weather_snapshot_code[10];
static unsigned weather_request_city_index;
static char weather_error[64];
static int weather_temp_c, weather_high_c, weather_low_c, weather_humidity_pct, weather_code;
static int forecast_high_c[FORECAST_DAYS], forecast_low_c[FORECAST_DAYS];
static int forecast_code[FORECAST_DAYS], forecast_count;
// Conditions as words, straight from the feed. weather_text() is only the
// fallback for the code-based provider and for snapshots stored by old builds.
static char weather_desc_text[16];
static char forecast_desc_text[FORECAST_DAYS][16];
static char forecast_day_text[FORECAST_DAYS][8], forecast_date_text[FORECAST_DAYS][8];
static char forecast_iso[FORECAST_DAYS][12];   // raw YYYY-MM-DD from the provider
static bool weather_ready;
static bool weather_cached_view;               // page is showing the stored snapshot

// A fetch costs a Wi-Fi bring-up plus a TLS handshake, so the report is kept in
// NVS and reused for the rest of the calendar day. The refresh button still
// forces a new request.
#define WEATHER_CACHE_MAGIC 0x57544852u  // 'WTHR'
// 2: conditions are stored as words, so the mirror's "雷阵雨" survives the cache
// instead of being flattened into a number the old code table cannot describe.
#define WEATHER_CACHE_VERSION 4

typedef struct {
    uint32_t magic;
    uint16_t version;
    int16_t city;
    int32_t latitude_e5, longitude_e5;
    int32_t count;
    int32_t temp, code, humidity, high, low;
    int32_t high_c[FORECAST_DAYS], low_c[FORECAST_DAYS], code_d[FORECAST_DAYS];
    char day[12];                       // calendar day this snapshot belongs to
    char date[FORECAST_DAYS][12];
    char desc[16];
    char desc_d[FORECAST_DAYS][16];
} weather_cache_t;

static weather_cache_t latest_weather;
static bool weather_cache_loaded;
static bool weather_cache_boot;         // this boot already stored a report
// NVS touches the flash, and erasing/writing it disables the instruction cache.
// A task whose stack lives in PSRAM cannot survive that, so the fetcher (which
// runs on a PSRAM stack to save internal RAM) only raises these flags and the
// main loop does the actual read and write.
static volatile bool weather_cache_read_wanted;
static volatile bool weather_cache_write_wanted;

static lv_obj_t *label_at(lv_obj_t *parent, const char *text, int x, int y, const lv_font_t *font,
                          uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

static void close_page(void)
{
    if (!page) return;
    lv_obj_t *leaving = page;
    page = NULL;
    // Every widget pointer dies with the page; the weather task may still be
    // running, so the poll must not touch them afterwards.
    meter_value = meter_bar = meter_peak_text = meter_hint = NULL;
    weather_temp = weather_desc = weather_detail = NULL;
    weather_status = weather_refresh = NULL;
    for (int i = 0; i < FORECAST_DAYS; ++i) {
        forecast_day[i] = forecast_date[i] = NULL;
        forecast_high[i] = forecast_low[i] = forecast_desc[i] = NULL;
    }
    weather_ready = false;
    weather_cache_read_wanted = false;
    bool fetching = weather_state == 1;
    if (!fetching) weather_state = 0;
    if (meter_open && mic) esp_codec_dev_close(mic);
    meter_open = false;
    lv_obj_delete(leaving);
    tool = 0;
    if (!closing_quietly) ui_transition_in(lv_screen_active());
}

static void back_clicked(lv_event_t *event) { close_page(); }

static lv_obj_t *make_page(const char *title)
{
    if (page) {
        lv_obj_t *old = page;
        page = NULL;
        lv_obj_delete(old);
    }
    page = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, 480, 480);
    lv_obj_set_style_bg_color(page, lv_color_hex(BG), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(page, lv_color_hex(TEXT), 0);
    lv_obj_set_style_text_font(page, &ui_font_16, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    label_at(page, title, 88, 21, &ui_font_28, TEXT);
    lv_obj_t *back = lv_button_create(page);
    lv_obj_remove_style_all(back);
    lv_obj_set_pos(back, 24, 16);
    lv_obj_set_size(back, 46, 46);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(CARD), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    ui_input_back_attach(back);
    lv_obj_add_event_cb(back, back_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *icon = lv_label_create(back);
    lv_label_set_text(icon, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(icon, &ui_font_20, 0);
    lv_obj_center(icon);
    return page;
}

// --- sound meter ------------------------------------------------------------

static void meter_reset_peak(lv_event_t *event)
{
    meter_peak = 0;
    if (meter_peak_text) lv_label_set_text(meter_peak_text, "最大值 -- dB");
}

static void open_meter(void)
{
    make_page("分贝仪");
    lv_obj_t *card = lv_obj_create(page);
    lv_obj_remove_style_all(card);
    lv_obj_set_pos(card, 28, 92);
    lv_obj_set_size(card, 424, 300);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(LINE), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    meter_value = label_at(card, "--", 0, 34, &ui_font_28, ACCENT);
    lv_obj_set_width(meter_value, 424);
    lv_obj_set_style_text_align(meter_value, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *unit = label_at(card, "dB（近似声压级）", 0, 92, &ui_font_16, MUTED);
    lv_obj_set_width(unit, 424);
    lv_obj_set_style_text_align(unit, LV_TEXT_ALIGN_CENTER, 0);

    meter_bar = lv_bar_create(card);
    lv_obj_set_pos(meter_bar, 32, 148);
    lv_obj_set_size(meter_bar, 360, 16);
    lv_bar_set_range(meter_bar, 0, 100);
    lv_obj_set_style_radius(meter_bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(meter_bar, lv_color_hex(0x24344b), LV_PART_MAIN);
    lv_obj_set_style_bg_color(meter_bar, lv_color_hex(ACCENT), LV_PART_INDICATOR);

    meter_peak_text = label_at(card, "最大值 -- dB", 0, 186, &ui_font_16, MUTED);
    lv_obj_set_width(meter_peak_text, 424);
    lv_obj_set_style_text_align(meter_peak_text, LV_TEXT_ALIGN_CENTER, 0);

    meter_hint = label_at(card, "对着麦克风说话即可看到实时声压", 0, 224, &ui_font_12, MUTED);
    lv_obj_set_width(meter_hint, 424);
    lv_obj_set_style_text_align(meter_hint, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *reset = lv_button_create(card);
    lv_obj_set_pos(reset, 132, 252);
    lv_obj_set_size(reset, 160, 38);
    lv_obj_set_style_radius(reset, 12, 0);
    lv_obj_set_style_bg_color(reset, lv_color_hex(0x24344b), 0);
    ui_input_attach(reset);
    lv_obj_add_event_cb(reset, meter_reset_peak, LV_EVENT_CLICKED, NULL);
    lv_obj_t *reset_text = lv_label_create(reset);
    lv_label_set_text(reset_text, "清除最大值");
    lv_obj_set_style_text_font(reset_text, &ui_font_16, 0);
    lv_obj_center(reset_text);

    meter_peak = 0;
    meter_next = 0;
    meter_logs = 0;
    meter_log_at = 0;
    meter_warm_until = esp_timer_get_time() + 500000;
    meter_open = false;
    if (mic) {
        esp_codec_dev_sample_info_t info = {.sample_rate = 16000, .bits_per_sample = 16, .channel = 1};
        if (esp_codec_dev_open(mic, &info) == ESP_CODEC_DEV_OK) {
            esp_codec_dev_set_in_gain(mic, 24.0f);
            meter_open = true;
        }
    }
    if (!meter_open) lv_label_set_text(meter_hint, "麦克风不可用或正在被小智占用");
    ESP_LOGI(TAG, "meter open=%d", meter_open);
}

static void meter_update(void)
{
    if (!meter_open || !mic || !meter_value) return;
    if (esp_timer_get_time() < meter_next) return;
    meter_next = esp_timer_get_time() + 120000;
    int16_t samples[480];
    if (esp_codec_dev_read(mic, samples, sizeof(samples)) != ESP_CODEC_DEV_OK) return;
    // Opening the codec emits a full-scale pop on the first frames; drop half a
    // second so it never shows up as a 90 dB peak.
    if (esp_timer_get_time() < meter_warm_until) return;
    double sum = 0;
    int peak = 0;
    for (unsigned i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i) {
        int value = samples[i] < 0 ? -samples[i] : samples[i];
        if (value > peak) peak = value;
        sum += (double)samples[i] * samples[i];
    }
    double rms = sqrt(sum / (sizeof(samples) / sizeof(samples[0])));
    // Full scale is treated as roughly 94 dB SPL, which puts a quiet room near
    // 30 dB and normal speech in the 60s without any per-unit calibration.
    int db = rms > 1 ? (int)lround(20 * log10(rms / 32768.0) + 94) : 0;
    if (db < 0) db = 0;
    if (db > 120) db = 120;
    if (db > meter_peak) {
        meter_peak = db;
        lv_label_set_text_fmt(meter_peak_text, "最大值 %d dB", meter_peak);
    }
    lv_label_set_text_fmt(meter_value, "%d", db);
    int level = (db - 30) * 100 / 80;
    if (level < 0) level = 0;
    if (level > 100) level = 100;
    lv_bar_set_value(meter_bar, level, LV_ANIM_OFF);
    // A handful of readings after opening is enough to prove the microphone works
    // without turning the console into a level meter.
    if (meter_logs < 6 && esp_timer_get_time() >= meter_log_at) {
        meter_log_at = esp_timer_get_time() + 1000000;
        ++meter_logs;
        ESP_LOGI(TAG, "meter db=%d peak=%d peak_raw=%d rms=%.0f", db, meter_peak, peak, rms);
    }
}

// --- weather ----------------------------------------------------------------

// The wall clock only becomes trustworthy once the assistant service has synced
// SNTP; before that the cache is compared against the provider's own date.
static bool weather_today(char *out, size_t size)
{
    time_t now = time(NULL);
    if (now < 1735689600) return false;  // clock still at 1970
    now += 8 * 3600;                     // system clock is UTC, report in Asia/Shanghai
    struct tm parts;
    gmtime_r(&now, &parts);
    int year = parts.tm_year + 1900, month = parts.tm_mon + 1, day = parts.tm_mday;
    // Bound the values so the compiler can prove the %04d-%02d-%02d layout fits.
    if (year < 2025 || year > 2099 || month < 1 || month > 12 || day < 1 || day > 31) return false;
    snprintf(out, size, "%04d-%02d-%02d", year, month, day);
    return true;
}

// The provider reports its local time in the same document. Before SNTP has
// ever run, seed the system clock from it so "today" comparisons start working
// without waiting for the assistant service.
static void weather_seed_clock(const char *iso)
{
    static bool seeded;
    if (seeded || !iso || time(NULL) >= 1735689600) return;
    int year, month, day, hour, minute;
    // Accepts both "2026-11-13T17:46" (open-meteo) and "2026-11-13 17:46:31"
    // (the mirror), hence the separator is skipped rather than matched.
    if (sscanf(iso, "%d-%d-%d%*c%d:%d", &year, &month, &day, &hour, &minute) != 5) return;
    if (year < 2025 || year > 2099 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59) return;
    struct tm parts = {0};
    parts.tm_year = year - 1900;
    parts.tm_mon = month - 1;
    parts.tm_mday = day;
    parts.tm_hour = hour;
    parts.tm_min = minute;
    time_t local = timegm(&parts);
    if (local < 1735689600) return;
    struct timeval now = {.tv_sec = local - 8 * 3600, .tv_usec = 0};
    if (settimeofday(&now, NULL) == 0) {
        seeded = true;
        ESP_LOGI(TAG, "clock seeded from weather report %s", iso);
    }
}

static bool weather_cache_load(weather_cache_t *out)
{
    nvs_handle_t handle;
    if (nvs_open("weather", NVS_READONLY, &handle) != ESP_OK) return false;
    size_t size = sizeof(*out);
    esp_err_t err = nvs_get_blob(handle, "report", out, &size);
    nvs_close(handle);
    return err == ESP_OK && size == sizeof(*out) && out->magic == WEATHER_CACHE_MAGIC &&
           out->version == WEATHER_CACHE_VERSION;
}

static const weather_cache_t *weather_cache_current(void)
{
    if (!weather_cache_loaded) {
        if (!weather_cache_load(&latest_weather)) latest_weather.magic = 0;
        weather_cache_loaded = true;
    }
    if (latest_weather.magic != WEATHER_CACHE_MAGIC || latest_weather.city != weather_place_id())
        return NULL;
    if (weather_place_id() == WEATHER_PLACE_CUSTOM) {
        const weather_city_t *place = weather_place_current();
        if (latest_weather.latitude_e5 != lroundf(place->latitude * 100000) ||
            latest_weather.longitude_e5 != lroundf(place->longitude * 100000)) return NULL;
    }
    return &latest_weather;
}

static void weather_cache_save(void)
{
    weather_cache_t data = {0};
    data.magic = WEATHER_CACHE_MAGIC;
    data.version = WEATHER_CACHE_VERSION;
    data.city = (int16_t)weather_request_city_index;
    if (weather_request_city_index == WEATHER_PLACE_CUSTOM) {
        data.latitude_e5 = lroundf(weather_request_city->latitude * 100000);
        data.longitude_e5 = lroundf(weather_request_city->longitude * 100000);
    }
    data.count = forecast_count;
    data.temp = weather_temp_c;
    data.code = weather_code;
    data.humidity = weather_humidity_pct;
    data.high = weather_high_c;
    data.low = weather_low_c;
    memcpy(data.desc, weather_desc_text, sizeof(data.desc));
    for (int i = 0; i < FORECAST_DAYS; ++i) {
        data.high_c[i] = forecast_high_c[i];
        data.low_c[i] = forecast_low_c[i];
        data.code_d[i] = forecast_code[i];
        memcpy(data.date[i], forecast_iso[i], sizeof(data.date[i]));
        memcpy(data.desc_d[i], forecast_desc_text[i], sizeof(data.desc_d[i]));
    }
    // Without a synced clock, anchor the snapshot to the provider's first day.
    if (!weather_today(data.day, sizeof(data.day)))
        memcpy(data.day, forecast_iso[0], sizeof(data.day));
    latest_weather = data;
    weather_cache_loaded = true;
    nvs_handle_t handle;
    if (nvs_open("weather", NVS_READWRITE, &handle) != ESP_OK) return;
    nvs_set_blob(handle, "report", &data, sizeof(data));
    nvs_commit(handle);
    nvs_close(handle);
}

static const char *weather_text(int code)
{
    if (code == 0) return "晴";
    if (code == 1) return "大部晴朗";
    if (code == 2) return "多云";
    if (code == 3) return "阴";
    if (code == 45 || code == 48) return "有雾";
    if (code >= 51 && code <= 57) return "毛毛雨";
    if (code >= 61 && code <= 65) return "下雨";
    if (code == 66 || code == 67) return "冻雨";
    if (code >= 71 && code <= 77) return "下雪";
    if (code >= 80 && code <= 82) return "阵雨";
    if (code == 85 || code == 86) return "阵雪";
    if (code == 95) return "雷阵雨";
    if (code == 96 || code == 99) return "雷暴冰雹";
    return "未知";
}

bool tools_ui_weather_summary(weather_summary_t *out)
{
    const weather_cache_t *cached = weather_cache_current();
    if (!cached) return false;
    char today[12];
    *out = (weather_summary_t){
        .temp = cached->temp, .low = cached->low, .high = cached->high,
        .condition = cached->desc[0] ? cached->desc : weather_text(cached->code),
        .stale = !weather_today(today, sizeof(today)) || strcmp(cached->day, today) != 0,
    };
    return true;
}

// 0 = Sunday, matches the usual Sakamoto formula.
static int weekday_of(int year, int month, int day)
{
    static const int offset[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    // The date string comes straight from a plain-HTTP weather reply or from the
    // NVS cache, so it is not trusted: a month outside 1-12 indexed past the
    // table and a huge value walked megabytes off it.
    if (month < 1 || month > 12) return 0;
    if (month < 3) --year;
    return (year + year / 4 - year / 100 + year / 400 + offset[month - 1] + day) % 7;
}

static void format_day(const char *date, int index, char *day_text, char *date_text)
{
    static const char *week[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    int year = 0, month = 0, day = 0;
    if (sscanf(date, "%d-%d-%d", &year, &month, &day) != 3 ||
        year < 1970 || year > 2200 || month < 1 || month > 12 || day < 1 || day > 31) {
        snprintf(day_text, 8, "--");
        date_text[0] = '\0';
        return;
    }
    if (index == 0) snprintf(day_text, 8, "今天");
    else if (index == 1) snprintf(day_text, 8, "明天");
    else snprintf(day_text, 8, "%s", week[weekday_of(year, month, day)]);
    snprintf(date_text, 8, "%d/%d", month, day);
}

// Confirmed on a mainland China link: https://api.open-meteo.com times out in
// esp_http_client_open(), which is what "无法连接天气服务" reported. The primary
// provider is therefore the 中国天气网 data mirror, keyed by the city id in
// media_settings.c and served over plain HTTP (no TLS, no clock dependency).
// open-meteo stays as a second try so a user outside China is still covered.
static bool weather_request_openmeteo(char *body, size_t capacity, char *error, size_t error_size)
{
    const weather_city_t *city = weather_request_city;
    if (city->code[0] && city->latitude == 0 && city->longitude == 0) {
        snprintf(error, error_size, "区县天气服务暂不可用");
        return false;
    }
    char url[384];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?latitude=%.5f&longitude=%.5f"
             "&current=temperature_2m,relative_humidity_2m,weather_code"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min"
             "&forecast_days=%d&timezone=Asia%%2FShanghai",
             city->latitude, city->longitude, FORECAST_DAYS);
    esp_http_client_config_t config = {
        .url = url, .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = 8000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        snprintf(error, error_size, "客户端初始化失败");
        return false;
    }
    bool ok = false;
    esp_err_t err = esp_http_client_open(client, 0);
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        int total = 0;
        // The document is a few hundred bytes, but the socket may hand it over
        // in several reads, so keep pulling until it ends or the buffer is full.
        while (total < (int)capacity - 1) {
            int length = esp_http_client_read(client, body + total, (int)capacity - 1 - total);
            if (length <= 0) break;
            total += length;
        }
        if (status != 200) snprintf(error, error_size, "天气服务返回 %d", status);
        else if (total > 0) {
            body[total] = 0;
            ok = true;
        } else snprintf(error, error_size, "没有收到天气数据");
        esp_http_client_close(client);
    } else {
        snprintf(error, error_size, "无法连接天气服务(%s)", esp_err_to_name(err));
        ESP_LOGW(TAG, "open-meteo open failed: %s", esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
    return ok;
}

// Plain HTTP with the header pair a browser page would send. The CDN behind
// d1.weather.com.cn refuses requests with an unusual user agent or no referer.
static bool http_get(const char *url, const char *referer, char *body, size_t capacity,
                     char *error, size_t error_size)
{
    esp_http_client_config_t config = {
        .url = url, .timeout_ms = 7000, .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        snprintf(error, error_size, "客户端初始化失败");
        return false;
    }
    esp_http_client_set_header(client, "User-Agent",
                               "Mozilla/5.0 (Linux; Android 10) AmoledMedia/0.9.13");
    esp_http_client_set_header(client, "Accept", "*/*");
    if (referer) esp_http_client_set_header(client, "Referer", referer);

    bool ok = false;
    esp_err_t err = esp_http_client_open(client, 0);
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        int total = 0;
        while (total < (int)capacity - 1) {
            int length = esp_http_client_read(client, body + total, (int)capacity - 1 - total);
            if (length <= 0) break;
            total += length;
        }
        if (status == 403) snprintf(error, error_size, "天气服务拒绝访问");
        else if (status != 200) snprintf(error, error_size, "天气服务返回 %d", status);
        else if (total > 0) {
            body[total] = 0;
            ok = true;
        } else snprintf(error, error_size, "没有收到天气数据");
        esp_http_client_close(client);
    } else {
        snprintf(error, error_size, "无法连接天气服务(%s)", esp_err_to_name(err));
        ESP_LOGW(TAG, "weather get failed: %s (%s)", url, esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
    return ok;
}

static bool weather_request(char *body, size_t capacity, char *error, size_t error_size)
{
    const weather_city_t *city = weather_request_city;
    if (city->code && city->code[0]) {
        // One document carries the live reading (dataSK), today's split
        // (cityDZ) and the five day list (fc), so a single request is enough.
        char url[160], referer[160];
        snprintf(url, sizeof(url), "http://d1.weather.com.cn/weather_index/%s.html", city->code);
        snprintf(referer, sizeof(referer), "http://www.weather.com.cn/weather/%s.shtml",
                 city->code);
        if (http_get(url, referer, body, capacity, error, error_size)) return true;
    }
    // Second try: the worldwide provider, for links where the national service
    // is unreachable (the reason the old build said "无法连接天气服务").
    return weather_request_openmeteo(body, capacity, error, error_size);
}

// The mirror hands conditions over as text ("高温 24℃", "阴"), so keep at most
// four characters: the five day tiles are 80 px wide and must stay one line.
static void copy_condition(char *out, size_t size, const char *text)
{
    if (!text) text = "";
    size_t used = 0;
    int chars = 0;
    while (*text && chars < 4) {
        unsigned char lead = (unsigned char)*text;
        size_t step = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xe ? 3 : 4;
        if (used + step >= size) break;
        memcpy(out + used, text, step);
        used += step;
        text += step;
        ++chars;
    }
    out[used] = 0;
}

// The document from d1.weather.com.cn is about 5 KB, so the task's buffer has to
// be larger than the few hundred bytes open-meteo needs.
#define WEATHER_BODY_SIZE 8192

static bool weather_parse_openmeteo(const cJSON *root)
{
    bool ok = false;
    const cJSON *current = cJSON_GetObjectItemCaseSensitive(root, "current");
    const cJSON *daily = cJSON_GetObjectItemCaseSensitive(root, "daily");
    const cJSON *temperature = cJSON_GetObjectItemCaseSensitive(current, "temperature_2m");
    const cJSON *humidity = cJSON_GetObjectItemCaseSensitive(current, "relative_humidity_2m");
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(current, "weather_code");
    const cJSON *observed = cJSON_GetObjectItemCaseSensitive(current, "time");
    const cJSON *days = cJSON_GetObjectItemCaseSensitive(daily, "time");
    const cJSON *codes = cJSON_GetObjectItemCaseSensitive(daily, "weather_code");
    const cJSON *highs = cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_max");
    const cJSON *lows = cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_min");
    if (cJSON_IsNumber(temperature) && cJSON_IsNumber(humidity) && cJSON_IsNumber(code)) {
        weather_seed_clock(cJSON_IsString(observed) ? observed->valuestring : NULL);
        weather_temp_c = (int)lround(temperature->valuedouble);
        weather_humidity_pct = (int)lround(humidity->valuedouble);
        weather_code = code->valueint;
        copy_condition(weather_desc_text, sizeof(weather_desc_text), weather_text(weather_code));
        if (cJSON_IsArray(highs) && cJSON_IsNumber(cJSON_GetArrayItem(highs, 0)))
            weather_high_c = (int)lround(cJSON_GetArrayItem(highs, 0)->valuedouble);
        if (cJSON_IsArray(lows) && cJSON_IsNumber(cJSON_GetArrayItem(lows, 0)))
            weather_low_c = (int)lround(cJSON_GetArrayItem(lows, 0)->valuedouble);

        forecast_count = 0;
        for (int i = 0; i < FORECAST_DAYS; ++i) {
            const cJSON *day = cJSON_GetArrayItem(days, i);
            const cJSON *high = cJSON_GetArrayItem(highs, i);
            const cJSON *low = cJSON_GetArrayItem(lows, i);
            const cJSON *sky = cJSON_GetArrayItem(codes, i);
            if (!cJSON_IsString(day) || !cJSON_IsNumber(high) || !cJSON_IsNumber(low)) break;
            forecast_high_c[i] = (int)lround(high->valuedouble);
            forecast_low_c[i] = (int)lround(low->valuedouble);
            forecast_code[i] = cJSON_IsNumber(sky) ? sky->valueint : weather_code;
            copy_condition(forecast_desc_text[i], sizeof(forecast_desc_text[i]),
                           weather_text(forecast_code[i]));
            snprintf(forecast_iso[i], sizeof(forecast_iso[i]), "%s", day->valuestring);
            format_day(day->valuestring, i, forecast_day_text[i], forecast_date_text[i]);
            forecast_count = i + 1;
        }
        ok = true;
    }
    return ok;
}

// 中国天气网 icon codes (the `fa` / `fb` fields) as words. Anything longer than
// four characters would not fit a day tile, so the ranges collapse into the
// dominant condition.
static const char *weather_code_text(const char *code)
{
    if (!code) return "";
    static const char *table[][2] = {
        {"00", "晴"}, {"01", "多云"}, {"02", "阴"}, {"03", "阵雨"}, {"04", "雷阵雨"},
        {"05", "雷阵雨"}, {"06", "雨夹雪"}, {"07", "小雨"}, {"08", "中雨"}, {"09", "大雨"},
        {"10", "暴雨"}, {"11", "暴雨"}, {"12", "暴雨"}, {"13", "阵雪"}, {"14", "小雪"},
        {"15", "中雪"}, {"16", "大雪"}, {"17", "暴雪"}, {"18", "雾"}, {"19", "冻雨"},
        {"20", "沙尘"}, {"21", "中雨"}, {"22", "大雨"}, {"23", "暴雨"}, {"24", "暴雨"},
        {"25", "暴雨"}, {"26", "中雪"}, {"27", "大雪"}, {"28", "暴雪"}, {"29", "浮尘"},
        {"30", "扬沙"}, {"31", "沙尘暴"}, {"53", "霾"},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i)
        if (!strncmp(table[i][0], code, 2)) return table[i][1];
    return "";
}

// The document is JavaScript: `var cityDZ = {...};var dataSK = {...};var fc =
// {...}`. Cut the object that follows `var <name>` out by brace matching (string
// contents included, because wind text can hold braces) and parse the slice.
static cJSON *js_object(const char *body, const char *variable)
{
    char needle[16];
    snprintf(needle, sizeof(needle), "var %s", variable);
    const char *start = strstr(body, needle);
    if (!start) return NULL;
    start = strchr(start, '{');
    if (!start) return NULL;
    int depth = 0;
    bool in_string = false, escaped = false;
    for (const char *p = start; *p; ++p) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (*p == '\\') escaped = true;
            else if (*p == '"') in_string = false;
            continue;
        }
        if (*p == '"') in_string = true;
        else if (*p == '{') ++depth;
        else if (*p == '}' && --depth == 0) {
            size_t length = (size_t)(p - start) + 1;
            char *slice = heap_caps_malloc(length + 1, MALLOC_CAP_SPIRAM);
            if (!slice) return NULL;
            memcpy(slice, start, length);
            slice[length] = 0;
            cJSON *root = cJSON_Parse(slice);
            heap_caps_free(slice);
            return root;
        }
    }
    return NULL;
}

static const char *json_text(const cJSON *object, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}

// `fctime` is "202611131800": seed the clock from it so the day labels and the
// "today" check work even before SNTP has ever run.
static void weather_seed_clock_stamp(const char *stamp)
{
    if (!stamp || strlen(stamp) < 12 || time(NULL) >= 1735689600) return;
    int year, month, day, hour;
    if (sscanf(stamp, "%4d%2d%2d%2d", &year, &month, &day, &hour) != 4) return;
    if (year < 2025 || year > 2099 || month < 1 || month > 12 || day < 1 || day > 31) return;
    struct tm parts = {0};
    parts.tm_year = year - 1900;
    parts.tm_mon = month - 1;
    parts.tm_mday = day;
    parts.tm_hour = hour;
    struct timeval value = {.tv_sec = timegm(&parts) - 8 * 3600, .tv_usec = 0};
    if (settimeofday(&value, NULL) == 0) ESP_LOGI(TAG, "clock seeded from weather stamp %s", stamp);
}

static bool weather_parse_cn(const char *body)
{
    cJSON *sk = js_object(body, "dataSK");
    cJSON *today = js_object(body, "cityDZ");
    cJSON *fc = js_object(body, "fc");
    bool ok = false;
    const cJSON *days = fc ? cJSON_GetObjectItemCaseSensitive(fc, "f") : NULL;
    if (sk && today && cJSON_IsArray(days) && cJSON_GetArraySize(days) > 0) {
        const cJSON *info = cJSON_GetObjectItemCaseSensitive(today, "weatherinfo");
        weather_seed_clock_stamp(json_text(info, "fctime"));

        const char *temperature = json_text(sk, "temp");
        weather_temp_c = temperature[0] ? (int)lround(atof(temperature)) : 0;
        weather_humidity_pct = atoi(json_text(sk, "SD"));
        weather_code = 0;   // this feed describes the sky as words
        copy_condition(weather_desc_text, sizeof(weather_desc_text), json_text(sk, "weather"));

        const cJSON *first = cJSON_GetArrayItem(days, 0);
        weather_high_c = atoi(json_text(first, "fc"));
        weather_low_c = atoi(json_text(first, "fd"));

        // "11/13" plus the year from the (already seeded) clock. A December list
        // read in January belongs to the next year, hence the two adjustments.
        time_t now = time(NULL) + 8 * 3600;
        struct tm parts;
        gmtime_r(&now, &parts);
        int year = parts.tm_year + 1900, month_now = parts.tm_mon + 1;

        forecast_count = 0;
        for (int i = 0; i < FORECAST_DAYS; ++i) {
            const cJSON *day = cJSON_GetArrayItem(days, i);
            if (!cJSON_IsObject(day)) break;
            int month = 0, day_of_month = 0;
            if (sscanf(json_text(day, "fi"), "%d/%d", &month, &day_of_month) != 2) break;
            int year_of_day = year;
            if (month < month_now - 6) ++year_of_day;
            else if (month > month_now + 6) --year_of_day;
            // Bound the fields so the compiler can prove the ISO layout fits.
            if (month < 1 || month > 12 || day_of_month < 1 || day_of_month > 31) break;
            if (year_of_day < 2000 || year_of_day > 2099) year_of_day = 2000;
            forecast_high_c[i] = atoi(json_text(day, "fc"));
            forecast_low_c[i] = atoi(json_text(day, "fd"));
            forecast_code[i] = 0;
            copy_condition(forecast_desc_text[i], sizeof(forecast_desc_text[i]),
                           weather_code_text(json_text(day, "fa")));
            snprintf(forecast_iso[i], sizeof(forecast_iso[i]), "%04d-%02d-%02d",
                     year_of_day, month, day_of_month);
            format_day(forecast_iso[i], i, forecast_day_text[i], forecast_date_text[i]);
            forecast_count = i + 1;
        }
        if (forecast_count > 0) ok = true;
        ESP_LOGI(TAG, "weather source=cn city=%s temp=%d days=%d", json_text(sk, "cityname"),
                 weather_temp_c, forecast_count);
    }
    cJSON_Delete(sk);
    cJSON_Delete(today);
    cJSON_Delete(fc);
    return ok;
}

static bool weather_parse(const char *body)
{
    if (strstr(body, "var dataSK") || strstr(body, "var fc")) return weather_parse_cn(body);
    cJSON *root = cJSON_Parse(body);
    if (!root) return false;
    bool ok = weather_parse_openmeteo(root);
    if (ok) ESP_LOGI(TAG, "weather source=open-meteo");
    cJSON_Delete(root);
    return ok;
}

static void weather_task(void *argument)
{
    int result = 3;
    char *body = heap_caps_malloc(WEATHER_BODY_SIZE, MALLOC_CAP_SPIRAM);
    if (!body) {
        snprintf(weather_error, sizeof(weather_error), "内存不足");
        weather_state = 3;
        vTaskDelete(NULL);
        return;
    }
    // Reuse the Wi-Fi credentials saved by the assistant setup page.
    int64_t deadline = esp_timer_get_time() + 25000000;
    while (esp_timer_get_time() < deadline &&
           assistant_wifi_state() != ASSISTANT_WIFI_CONNECTED) {
        // A transient FAILED is no longer terminal: assistant_wifi_poll()
        // retries the link with backoff while this task waits for an IP.
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (assistant_wifi_state() != ASSISTANT_WIFI_CONNECTED) {
        snprintf(weather_error, sizeof(weather_error), "无线网络未连接，请先在小智助手配网");
    } else if (weather_request(body, WEATHER_BODY_SIZE, weather_error, sizeof(weather_error))) {
        if (weather_parse(body)) {
            result = 2;
            ESP_LOGI(TAG, "weather %s %dC code=%d high=%d low=%d humid=%d%% days=%d",
                     weather_request_city->name, weather_temp_c, weather_code, weather_high_c,
                     weather_low_c, weather_humidity_pct, forecast_count);
        } else {
            snprintf(weather_error, sizeof(weather_error), "天气数据解析失败");
            // Keep a snippet: the mirror answers throttled requests with a short
            // JSON message instead of an HTTP error, and that text says why.
            char snippet[97];
            size_t length = strlen(body);
            if (length > sizeof(snippet) - 1) length = sizeof(snippet) - 1;
            memcpy(snippet, body, length);
            snippet[length] = 0;
            ESP_LOGW(TAG, "weather body rejected: %s", snippet);
        }
    }
    if (result == 3) ESP_LOGW(TAG, "weather failed: %s", weather_error);
    free(body);
    weather_cache_write_wanted = result == 2;
    weather_state = result;
    vTaskDelete(NULL);
}

static void weather_start(void)
{
    if (weather_state == 1) return;
    const weather_city_t *place = weather_place_current();
    weather_snapshot = *place;
    snprintf(weather_snapshot_code, sizeof(weather_snapshot_code), "%s", place->code);
    weather_snapshot.code = weather_snapshot_code;
    weather_request_city = &weather_snapshot;
    weather_request_city_index = weather_place_id();
    weather_state = 1;
    weather_ready = false;
    weather_cached_view = false;
    if (weather_status) lv_label_set_text(weather_status, "正在连接网络并获取天气…");
    if (assistant_wifi_open() != ESP_OK) {
        weather_state = 3;
        snprintf(weather_error, sizeof(weather_error), "无线网络初始化失败");
    } else if (xTaskCreatePinnedToCoreWithCaps(weather_task, "weather", 20480,
                                               NULL, 3, NULL, 0,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        weather_state = 3;
        snprintf(weather_error, sizeof(weather_error), "无法创建天气任务");
    }
}

static void weather_refresh_clicked(lv_event_t *event)
{
    weather_start();
}

static void weather_apply(void);
static void weather_apply_cache(const weather_cache_t *cached);

static void open_weather(void)
{
    make_page("天气");

    // Current conditions, one compact card.
    lv_obj_t *card = lv_obj_create(page);
    lv_obj_remove_style_all(card);
    lv_obj_set_pos(card, 24, 74);
    lv_obj_set_size(card, 432, 120);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(LINE), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    label_at(card, weather_place_current()->name, 20, 10, &ui_font_places, MUTED);
    weather_temp = label_at(card, "--", 20, 42, &ui_font_weather, ACCENT);
    weather_desc = label_at(card, "等待更新", 154, 10, &ui_font_28, TEXT);
    weather_detail = label_at(card, "最高 --°  最低 --°  湿度 --%", 154, 53, &ui_font_20, MUTED);
    lv_obj_set_width(weather_detail, 260);
    lv_label_set_long_mode(weather_detail, LV_LABEL_LONG_WRAP);

    // Five day outlook: 今天, 明天, then 周三... Wide enough for the longer
    // condition words such as 雷暴冰雹 without clipping.
    for (int i = 0; i < FORECAST_DAYS; ++i) {
        int x = 24 + i * 88;
        lv_obj_t *tile = lv_obj_create(page);
        lv_obj_remove_style_all(tile);
        lv_obj_set_pos(tile, x, 208);
        lv_obj_set_size(tile, 80, 166);
        lv_obj_set_style_radius(tile, 16, 0);
        lv_obj_set_style_bg_color(tile, lv_color_hex(i == 0 ? 0x223247 : CARD), 0);
        lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(tile, 1, 0);
        lv_obj_set_style_border_color(tile, lv_color_hex(i == 0 ? 0x3c5a78 : LINE), 0);
        lv_obj_remove_flag(tile, LV_OBJ_FLAG_SCROLLABLE);

        forecast_day[i] = label_at(tile, "--", 0, 0, &ui_font_20, TEXT);
        lv_obj_align(forecast_day[i], LV_ALIGN_TOP_MID, 0, 8);
        forecast_date[i] = label_at(tile, "", 0, 0, &ui_font_16, MUTED);
        lv_obj_align(forecast_date[i], LV_ALIGN_TOP_MID, 0, 37);
        forecast_high[i] = label_at(tile, "--", 0, 0, &ui_font_24, 0xf0a08a);
        lv_obj_align(forecast_high[i], LV_ALIGN_TOP_MID, 0, 62);
        forecast_low[i] = label_at(tile, "--", 0, 0, &ui_font_20, 0x86b6d8);
        lv_obj_align(forecast_low[i], LV_ALIGN_TOP_MID, 0, 96);
        forecast_desc[i] = label_at(tile, "", 0, 0, &ui_font_16, MUTED);
        lv_obj_align(forecast_desc[i], LV_ALIGN_BOTTOM_MID, 0, -9);
    }

    weather_status = label_at(page, "正在连接网络并获取天气…", 24, 388, &ui_font_places, MUTED);
    lv_obj_set_width(weather_status, 300);
    lv_label_set_long_mode(weather_status, LV_LABEL_LONG_WRAP);
    label_at(page, "城市可在系统设置中更换", 24, 448, &ui_font_16, MUTED);

    lv_obj_t *refresh = lv_button_create(page);
    lv_obj_set_pos(refresh, 340, 386);
    lv_obj_set_size(refresh, 116, 44);
    lv_obj_set_style_radius(refresh, 12, 0);
    lv_obj_set_style_bg_color(refresh, lv_color_hex(0x24344b), 0);
    ui_input_attach(refresh);
    lv_obj_add_event_cb(refresh, weather_refresh_clicked, LV_EVENT_CLICKED, NULL);
    weather_refresh = refresh;
    lv_obj_t *text = lv_label_create(refresh);
    lv_label_set_text(text, "刷新");
    lv_obj_set_style_text_font(text, &ui_font_20, 0);
    lv_obj_center(text);

    if (weather_state != 1) weather_state = 0;
    weather_ready = false;
    weather_cached_view = false;

    // Reuse the report already fetched today - going online costs a Wi-Fi
    // bring-up plus a TLS handshake, which is pointless on every open. The
    // refresh button bypasses this and forces a new request. The lookup itself
    // is deferred to the main loop, see weather_cache_read_wanted.
    weather_cache_read_wanted = true;
}

// Runs on the main task (internal RAM stack) and decides whether the page can
// show the stored snapshot or has to go online.
static void weather_open_resolve(void)
{
    const weather_cache_t *cached = weather_cache_current();
    char today[12];
    bool known = weather_today(today, sizeof(today));
    // Without a synced clock the day cannot be compared, so at least avoid a
    // second fetch within the same power cycle.
    bool usable = cached && (known ? strcmp(cached->day, today) == 0 : weather_cache_boot);
    if (usable) {
        ESP_LOGI(TAG, "weather from cache day=%s city=%d", cached->day, cached->city);
        weather_apply_cache(cached);
    } else weather_start();
}

static void weather_apply(void)
{
    if (!weather_temp) return;
    lv_label_set_text_fmt(weather_temp, "%d°", weather_temp_c);
    lv_label_set_text(weather_desc, weather_desc_text[0] ? weather_desc_text
                                                         : weather_text(weather_code));
    lv_label_set_text_fmt(weather_detail, "最高 %d°  最低 %d°  湿度 %d%%", weather_high_c,
                          weather_low_c, weather_humidity_pct);
    for (int i = 0; i < FORECAST_DAYS; ++i) {
        if (!forecast_day[i]) continue;
        if (i < forecast_count) {
            lv_label_set_text(forecast_day[i], forecast_day_text[i]);
            lv_label_set_text(forecast_date[i], forecast_date_text[i]);
            lv_label_set_text_fmt(forecast_high[i], "%d°", forecast_high_c[i]);
            lv_label_set_text_fmt(forecast_low[i], "%d°", forecast_low_c[i]);
            lv_label_set_text(forecast_desc[i], forecast_desc_text[i][0] ? forecast_desc_text[i]
                                                                        : weather_text(forecast_code[i]));
        } else {
            lv_label_set_text(forecast_day[i], "--");
            lv_label_set_text(forecast_date[i], "");
            lv_label_set_text(forecast_high[i], "--");
            lv_label_set_text(forecast_low[i], "--");
            lv_label_set_text(forecast_desc[i], "");
        }
    }
    if (weather_cached_view)
        lv_label_set_text_fmt(weather_status, "今日已更新 · %s", weather_place_current()->name);
    else
        lv_label_set_text_fmt(weather_status, "更新于刚刚 · %s", weather_place_current()->name);
    weather_ready = true;
}

static void weather_apply_cache(const weather_cache_t *cached)
{
    if (!weather_temp) return;
    weather_temp_c = cached->temp;
    weather_code = cached->code;
    weather_humidity_pct = cached->humidity;
    weather_high_c = cached->high;
    weather_low_c = cached->low;
    forecast_count = cached->count > FORECAST_DAYS ? FORECAST_DAYS : cached->count;
    copy_condition(weather_desc_text, sizeof(weather_desc_text), cached->desc);
    for (int i = 0; i < FORECAST_DAYS; ++i) {
        forecast_high_c[i] = cached->high_c[i];
        forecast_low_c[i] = cached->low_c[i];
        forecast_code[i] = cached->code_d[i];
        copy_condition(forecast_desc_text[i], sizeof(forecast_desc_text[i]), cached->desc_d[i]);
        snprintf(forecast_iso[i], sizeof(forecast_iso[i]), "%s", cached->date[i]);
        format_day(cached->date[i], i, forecast_day_text[i], forecast_date_text[i]);
    }
    weather_cached_view = true;
    weather_apply();
}

// --- public -----------------------------------------------------------------

void tools_ui_init(esp_codec_dev_handle_t microphone) { mic = microphone; }

bool tools_ui_active(void) { return page != NULL; }

void tools_ui_close(void) { close_page(); }

void tools_ui_suspend(void)
{
    closing_quietly = true;
    close_page();
    closing_quietly = false;
}

void tools_ui_open(int which)
{
    if (page) close_page();
    tool = which;
    if (which == TOOL_METER) open_meter();
    else open_weather();
}

void tools_ui_poll(void)
{
    // NVS work happens here, never inside the fetch task: its stack lives in
    // PSRAM and the flash cache cannot be disabled from there.
    if (weather_state != 1 && weather_cache_write_wanted) {
        weather_cache_write_wanted = false;
        weather_cache_save();
        weather_cache_boot = true;
    }
    if (weather_cache_read_wanted && page && tool == TOOL_WEATHER && weather_state != 1) {
        weather_cache_read_wanted = false;
        weather_open_resolve();
    }
    if (!page) return;
    if (tool == TOOL_METER) {
        meter_update();
        return;
    }
    if (tool != TOOL_WEATHER) return;
    if (weather_state == 2 && !weather_ready) weather_apply();
    else if (weather_state == 3 && weather_status) {
        // A failed refresh must not wipe a report that is already on screen.
        if (weather_ready) lv_label_set_text_fmt(weather_status, "%s（仍在显示今日缓存）", weather_error);
        else lv_label_set_text(weather_status, weather_error);
        weather_state = 0;
        if (weather_refresh) lv_obj_remove_state(weather_refresh, LV_STATE_DISABLED);
    }
}
