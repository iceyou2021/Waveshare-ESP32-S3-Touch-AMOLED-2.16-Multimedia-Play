#include "battery_ui.h"
#include "ui_fonts.h"
#include "ui_input.h"
#include "ui_nav.h"
#include "board_status.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "battery";

// Same palette as the rest of the shell, so the page does not look like a
// bolt-on.
#define C_BG     0x0b111a
#define C_CARD   0x182332
#define C_LINE   0x28384d
#define C_TEXT   0xe9eef6
#define C_MUTED  0x76839a
#define C_LIVE   0x68cfb1
#define C_WARN   0xe2726f
#define C_CHARGE 0x63cbe2

enum {
    REFRESH_US = 1000000,     // the labels, once a second
    SAMPLE_US = 60000000,     // one trend point per minute
    HISTORY_POINTS = 60,      // one hour of trend
    // A trend needs travel to mean anything, and the gauge only reports whole
    // percent: with fewer than ten points the slope is rounding noise.
    MIN_RATE_POINTS = 10,
};

static lv_obj_t *page;
static lv_obj_t *percent_label, *state_label;
static lv_obj_t *volt_label, *curr_label, *power_label;
static lv_obj_t *estimate_label, *trend_label;
static lv_obj_t *chart;
static lv_chart_series_t *series;

static int32_t history[HISTORY_POINTS];
static unsigned history_len;
static int64_t next_refresh, next_sample;

static lv_obj_t *text_at(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

// One column of the three-up figure row: a small caption over a value.
static lv_obj_t *figure(lv_obj_t *parent, int x, const char *caption, uint32_t accent)
{
    lv_obj_t *box = lv_obj_create(parent);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, x, 0);
    lv_obj_set_size(box, 136, 74);
    lv_obj_set_style_radius(box, 16, 0);
    lv_obj_set_style_bg_color(box, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_set_style_border_color(box, lv_color_hex(C_LINE), 0);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *cap = text_at(box, caption, &ui_font_12, C_MUTED);
    lv_obj_align(cap, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_t *value = text_at(box, "--", &ui_font_20, accent);
    lv_obj_align(value, LV_ALIGN_BOTTOM_MID, 0, -12);
    return value;
}

static void chart_redraw(void)
{
    if (!chart || !series) return;
    lv_chart_set_all_value(chart, series, LV_CHART_POINT_NONE);
    for (unsigned i = 0; i < history_len; ++i)
        lv_chart_set_value_by_id(chart, series, i, history[i]);
    lv_chart_refresh(chart);
}

static void trend_push(int percent)
{
    if (percent < 0) return;
    if (history_len == HISTORY_POINTS) {
        memmove(history, history + 1, sizeof(history[0]) * (HISTORY_POINTS - 1));
        --history_len;
    }
    history[history_len++] = percent;
    chart_redraw();
}

// Minutes left, worked out from the percentage the gauge itself reports. This
// avoids guessing the pack capacity: whatever the cell really holds, the slope
// of the last few readings is already in percent per minute.
static bool trend_minutes(int percent, bool charging, int *minutes)
{
    if (history_len < MIN_RATE_POINTS) return false;
    int first = history[0], last = history[history_len - 1];
    int moved = charging ? last - first : first - last;
    if (moved <= 0) return false;
    double rate = (double)moved / (double)(history_len - 1);
    int target = charging ? 100 - percent : percent;
    if (target <= 0) return false;
    double left = target / rate;
    if (left <= 0 || left > 60 * 24) return false;
    *minutes = (int)(left + 0.5);
    return true;
}

static void refresh(void)
{
    board_status_t status = board_status_read();
    int percent = status.percent;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;

    uint32_t accent = C_LIVE;
    const char *state = "电池供电";
    if (!status.available || !status.battery_present) {
        state = "未检测到电池 · 外部供电";
        accent = C_MUTED;
    } else if (status.charge_done) {
        state = "已充满";
        accent = C_CHARGE;
    } else if (status.charging) {
        state = "充电中";
        accent = C_CHARGE;
    } else if (status.usb_power) {
        state = "外部供电";
        accent = C_LIVE;
    }
    if (status.battery_present && percent <= 15 && !status.charging && !status.usb_power)
        accent = C_WARN;

    if (percent_label) {
        lv_label_set_text_fmt(percent_label, "%d%%", percent);
        lv_obj_set_style_text_color(percent_label, lv_color_hex(accent), 0);
    }
    if (state_label) lv_label_set_text(state_label, state);

    if (volt_label) {
        if (status.millivolt)
            lv_label_set_text_fmt(volt_label, "%d.%02d V", status.millivolt / 1000,
                                  status.millivolt % 1000 / 10);
        else lv_label_set_text(volt_label, "--");
    }
    if (curr_label) {
        if (status.current_valid)
            lv_label_set_text_fmt(curr_label, "%d mA", status.milliamp);
        else lv_label_set_text(curr_label, "--");
    }
    if (power_label) {
        // Negative current times the pack voltage is the drain; show the
        // magnitude and let the caption say which way the energy flows.
        if (status.current_valid && status.millivolt) {
            long mw = (long)status.millivolt * (status.milliamp < 0 ? -status.milliamp
                                                                   : status.milliamp) / 1000;
            lv_label_set_text_fmt(power_label, "%ld mW", mw);
        } else lv_label_set_text(power_label, "--");
    }

    if (estimate_label) {
        int left = 0;
        bool charging = status.charging || status.usb_power;
        if (!status.battery_present) {
            lv_label_set_text(estimate_label, "当前由外部供电");
        } else if (status.charge_done) {
            lv_label_set_text(estimate_label, "电量已满");
        } else if (trend_minutes(percent, charging, &left)) {
            if (left >= 60)
                lv_label_set_text_fmt(estimate_label, charging ? "预计 %d 小时 %d 分后充满"
                                                               : "预计还能用 %d 小时 %d 分",
                                      left / 60, left % 60);
            else
                lv_label_set_text_fmt(estimate_label, charging ? "预计 %d 分钟后充满"
                                                               : "预计还能用 %d 分钟", left);
        } else {
            lv_label_set_text(estimate_label, charging ? "正在积累充电曲线" : "正在积累耗电曲线");
        }
    }
    if (trend_label) {
        if (history_len < 2) lv_label_set_text(trend_label, "近 1 小时电量 · 采样中");
        else lv_label_set_text_fmt(trend_label, "近 %u 分钟电量 · 每分钟一点",
                                   history_len - 1);
    }
}

static void close_clicked(lv_event_t *event) { battery_ui_close(); }

void battery_ui_open(void)
{
    if (page) return;
    ui_nav_push();
    page = lv_obj_create(NULL);
    lv_obj_set_size(page, 480, 480);
    lv_obj_set_style_bg_color(page, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(page, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_text_font(page, &ui_font_16, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *back = lv_button_create(page);
    lv_obj_remove_style_all(back);
    lv_obj_set_pos(back, 24, 16);
    lv_obj_set_size(back, 46, 46);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    ui_input_back_attach(back);
    lv_obj_add_event_cb(back, close_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *glyph = text_at(back, LV_SYMBOL_LEFT, &ui_font_20, C_TEXT);
    lv_obj_center(glyph);

    lv_obj_t *title = text_at(page, "电池与续航", &ui_font_28, C_TEXT);
    lv_obj_set_pos(title, 88, 20);
    lv_obj_t *notice = text_at(page, "电流与功率暂不支持读取", &ui_font_12, C_MUTED);
    lv_obj_align(notice, LV_ALIGN_TOP_MID, 0, 70);

    percent_label = text_at(page, "0%", &ui_font_charge, C_LIVE);
    lv_obj_align(percent_label, LV_ALIGN_TOP_MID, 0, 92);
    state_label = text_at(page, "", &ui_font_16, C_MUTED);
    lv_obj_align(state_label, LV_ALIGN_TOP_MID, 0, 178);

    lv_obj_t *row = lv_obj_create(page);
    lv_obj_remove_style_all(row);
    lv_obj_set_pos(row, 26, 208);
    lv_obj_set_size(row, 428, 74);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    volt_label = figure(row, 0, "电压", C_TEXT);
    curr_label = figure(row, 146, "电流", C_TEXT);
    power_label = figure(row, 292, "功率", 0xe0a06a);

    estimate_label = text_at(page, "", &ui_font_20, C_LIVE);
    lv_obj_align(estimate_label, LV_ALIGN_TOP_MID, 0, 292);

    trend_label = text_at(page, "近 1 小时电量 · 采样中", &ui_font_12, C_MUTED);
    lv_obj_set_pos(trend_label, 30, 330);

    chart = lv_chart_create(page);
    lv_obj_set_pos(chart, 26, 352);
    lv_obj_set_size(chart, 428, 104);
    lv_obj_set_style_bg_color(chart, lv_color_hex(C_CARD), 0);
    lv_obj_set_style_bg_opa(chart, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(chart, 1, 0);
    lv_obj_set_style_border_color(chart, lv_color_hex(C_LINE), 0);
    lv_obj_set_style_radius(chart, 16, 0);
    lv_obj_set_style_pad_all(chart, 10, 0);
    lv_obj_set_style_line_width(chart, 3, LV_PART_ITEMS);
    lv_obj_set_style_line_rounded(chart, true, LV_PART_ITEMS);
    // No dots on the line: at 60 points they read as noise.
    lv_obj_set_style_size(chart, 0, 0, LV_PART_INDICATOR);
    lv_obj_set_style_line_color(chart, lv_color_hex(0x22314a), LV_PART_MAIN);
    lv_obj_remove_flag(chart, LV_OBJ_FLAG_CLICKABLE);
    lv_chart_set_type(chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(chart, HISTORY_POINTS);
    lv_chart_set_range(chart, LV_CHART_AXIS_PRIMARY_Y, 0, 100);
    lv_chart_set_div_line_count(chart, 4, 0);
    series = lv_chart_add_series(chart, lv_color_hex(C_LIVE), LV_CHART_AXIS_PRIMARY_Y);
    lv_chart_set_all_value(chart, series, LV_CHART_POINT_NONE);

    history_len = 0;
    chart_redraw();
    refresh();
    // The first point lands immediately so the chart is not empty while the
    // user stands there, even though the trend needs a few more to say anything.
    trend_push(board_status_read().percent);
    next_refresh = 0;
    next_sample = esp_timer_get_time() + SAMPLE_US;

    lv_screen_load(page);
    board_status_t first = board_status_read();
    ESP_LOGI(TAG, "battery page opened %d%% %dmV %dmA", first.percent, first.millivolt,
             first.milliamp);
}

void battery_ui_close(void)
{
    if (!page) return;
    lv_obj_t *old = page;
    page = NULL;
    percent_label = state_label = volt_label = curr_label = power_label = NULL;
    estimate_label = trend_label = chart = NULL;
    series = NULL;
    history_len = 0;
    ui_nav_pop(old);
    ui_nav_forget(old);
    lv_obj_delete(old);
    ESP_LOGI(TAG, "battery page closed");
}

bool battery_ui_active(void) { return page != NULL; }

void battery_ui_poll(void)
{
    if (!page) return;
    int64_t now = esp_timer_get_time();
    if (now < next_refresh) return;
    next_refresh = now + REFRESH_US;
    refresh();
    if (now >= next_sample) {
        next_sample = now + SAMPLE_US;
        trend_push(board_status_read().percent);
        refresh();
    }
}
