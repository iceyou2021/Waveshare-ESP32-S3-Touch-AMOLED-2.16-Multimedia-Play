#include "charge_ui.h"
#include "ui_fonts.h"
#include "ui_nav.h"
#include "board_status.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdio.h>

static const char *TAG = "charge";

#define C_BG    0x000000
#define C_TEXT  0xe9eef6
#define C_MUTED 0x76839a
#define C_RING  0x1a2330
#define C_LIVE  0x68cfb1
#define C_PULSE 0x9ff0d3
#define C_DONE  0x63cbe2
#define C_WARN  0xe2726f

// The ring is informative but it must not trap the user, so it dismisses
// itself. Values are refreshed once a second, which is far below the cost of
// the PMU reads.
enum { AUTO_CLOSE_US = 5000000, REFRESH_US = 1000000, PULSE_US = 700000 };

static lv_obj_t *charge_page;
static lv_obj_t *ring, *percent_label, *state_label, *hint_label;
static int64_t opened_at, next_refresh, next_pulse;
static bool pulse_on;
static board_status_t last_status;

static lv_obj_t *text_at(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

static void charge_clicked(lv_event_t *event) { charge_ui_hide(); }

static void charge_refresh(void)
{
    board_status_t status = board_status_read();
    last_status = status;
    int percent = status.percent;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;

    uint32_t accent = C_LIVE;
    char state[64];
    if (!status.available || !status.battery_present) {
        snprintf(state, sizeof(state), "未检测到电池 · 外部供电");
        accent = C_MUTED;
    } else if (status.charge_done) {
        snprintf(state, sizeof(state), "已充满");
        accent = C_DONE;
    } else if (status.charging) {
        if (status.millivolt)
            snprintf(state, sizeof(state), "充电中 · %d.%02d V", status.millivolt / 1000,
                     status.millivolt % 1000 / 10);
        else snprintf(state, sizeof(state), "充电中");
    } else if (status.usb_power) {
        if (status.millivolt)
            snprintf(state, sizeof(state), "供电中 · %d.%02d V", status.millivolt / 1000,
                     status.millivolt % 1000 / 10);
        else snprintf(state, sizeof(state), "外部供电");
        accent = C_DONE;
    } else {
        if (status.millivolt)
            snprintf(state, sizeof(state), "电池供电 · %d.%02d V", status.millivolt / 1000,
                     status.millivolt % 1000 / 10);
        else snprintf(state, sizeof(state), "电池供电");
    }
    if (status.battery_present && percent <= 15 && !status.charging) accent = C_WARN;

    if (percent_label) lv_label_set_text_fmt(percent_label, "%d%%", percent);
    if (state_label) {
        lv_label_set_text(state_label, state);
        lv_obj_set_style_text_color(state_label, lv_color_hex(status.charging ? C_MUTED : accent), 0);
    }
    if (ring) {
        lv_arc_set_value(ring, percent);
        lv_obj_set_style_arc_color(ring, lv_color_hex(accent), LV_PART_INDICATOR);
    }
}

void charge_ui_show(void)
{
    if (charge_page) {
        opened_at = esp_timer_get_time();
        next_refresh = 0;
        return;
    }
    ui_nav_push();
    // Screen swap rather than an overlay: objects covering the home screen are
    // not composed into the panel on this setup.
    charge_page = lv_obj_create(NULL);
    lv_obj_set_size(charge_page, 480, 480);
    lv_obj_set_style_bg_color(charge_page, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(charge_page, LV_OPA_COVER, 0);
    lv_obj_remove_flag(charge_page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(charge_page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(charge_page, charge_clicked, LV_EVENT_CLICKED, NULL);

    ring = lv_arc_create(charge_page);
    lv_obj_set_size(ring, 296, 296);
    lv_obj_align(ring, LV_ALIGN_CENTER, 0, -34);
    lv_obj_remove_style(ring, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(ring, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(ring, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(ring, 0, LV_PART_MAIN);
    lv_obj_set_style_arc_width(ring, 22, LV_PART_MAIN);
    lv_obj_set_style_arc_width(ring, 22, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(ring, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(ring, lv_color_hex(C_RING), LV_PART_MAIN);
    lv_obj_set_style_arc_color(ring, lv_color_hex(C_LIVE), LV_PART_INDICATOR);

    percent_label = text_at(charge_page, "0%", &ui_font_charge, C_TEXT);
    lv_obj_align(percent_label, LV_ALIGN_CENTER, 0, -40);

    state_label = text_at(charge_page, "", &ui_font_16, C_MUTED);
    lv_obj_align(state_label, LV_ALIGN_CENTER, 0, 156);

    hint_label = text_at(charge_page, "轻触屏幕或等待自动返回", &ui_font_12, 0x4a5666);
    lv_obj_align(hint_label, LV_ALIGN_BOTTOM_MID, 0, -30);

    charge_refresh();
    opened_at = esp_timer_get_time();
    next_refresh = 0;
    next_pulse = 0;
    pulse_on = false;
    lv_screen_load(charge_page);
    ESP_LOGI(TAG, "charging page opened");
}

void charge_ui_hide(void)
{
    if (!charge_page) return;
    lv_obj_t *page = charge_page;
    charge_page = NULL;
    ring = percent_label = state_label = hint_label = NULL;
    ui_nav_pop(page);
    ui_nav_forget(page);
    lv_obj_delete(page);
    ESP_LOGI(TAG, "charging page closed");
}

bool charge_ui_active(void) { return charge_page != NULL; }

void charge_ui_poll(void)
{
    if (!charge_page) return;
    int64_t now = esp_timer_get_time();
    if (now - opened_at >= AUTO_CLOSE_US) {
        charge_ui_hide();
        return;
    }
    if (now >= next_refresh) {
        next_refresh = now + REFRESH_US;
        charge_refresh();
    }
    // A slow brightness pulse on the ring so it reads as "charging" even when
    // the percentage has not moved in the last minute.
    if (now >= next_pulse) {
        next_pulse = now + PULSE_US;
        pulse_on = !pulse_on;
        if (ring && last_status.charging)
            lv_obj_set_style_arc_color(ring, lv_color_hex(pulse_on ? C_PULSE : C_LIVE),
                                       LV_PART_INDICATOR);
    }
}
