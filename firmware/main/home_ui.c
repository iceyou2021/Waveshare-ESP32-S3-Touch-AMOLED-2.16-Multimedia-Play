#include "ui_fonts.h"
#include "home_ui.h"
#include <stdio.h>
#include "board_status.h"
#include "clock_ui.h"
#include "display_control.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "media_ui.h"
#include "media_settings.h"
#include "usb_storage_mode.h"
#include "wallpaper.h"
#include "ui_transition.h"
#include "ui_input.h"
#include "ui_nav.h"
#include "tools_ui.h"
#include "assistant_ui.h"
#include "recorder_ui.h"

static const uint32_t BG = 0x0b111a, CARD = 0x182332, LINE = 0x28384d;
// Muted labels sit straight on the wallpaper now that the cards are glass, so
// they are a step brighter than a grey that only had to work on a flat tile.
static const uint32_t TEXT = 0xedf3fa, MUTED = 0xd5dfeb;

// Utilities panel: original 2 x 3 card grid, six cards per page.
#define TOOLS_PER_PAGE 6
static lv_obj_t *tool_cards[TOOLS_PER_PAGE];
static lv_obj_t *tools_counter, *tools_prev, *tools_next;
static unsigned tools_page;

static lv_obj_t *clock_label, *battery_text, *battery_fill, *battery_charge, *panel;
static lv_obj_t *usb_confirm_box, *usb_confirm_value;
static lv_obj_t *usb_reader_page;
static bool usb_confirm_exit;
static void usb_storage_clicked(lv_event_t *event);
// Everything that belongs to the home grid lives in this transparent layer. The
// wallpaper sits underneath it on the screen, so hiding the layer lets a panel
// show the exact same background without the home cards shining through.
static lv_obj_t *home_layer;
static lv_obj_t *weather_city, *weather_temp, *weather_condition, *weather_range, *weather_stale;
static lv_obj_t *status_banner;
static lv_obj_t *media_counts[MEDIA_MUSIC + 1];
static unsigned displayed_counts[MEDIA_MUSIC + 1];
static int64_t status_until;
static lv_obj_t *city_value, *city_dialog;
static bool panel_leaving;
static home_action_cb_t action_callback;

static lv_obj_t *label_at(lv_obj_t *parent, const char *text, int x, int y,
                          const lv_font_t *font, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

// A dark hairline around the glyphs keeps them legible where the picture behind
// the glass is bright. The card alone cannot do that without going opaque, and
// an opaque card hides the wallpaper this whole change is about.
static void outline_text(lv_obj_t *label, int32_t width)
{
    lv_obj_set_style_text_outline_stroke_color(label, lv_color_black(), 0);
    lv_obj_set_style_text_outline_stroke_opa(label, LV_OPA_70, 0);
    lv_obj_set_style_text_outline_stroke_width(label, width, 0);
}

// The panels are transparent so the wallpaper shows through. LVGL only
// invalidates the bounds of a child that moves (a card on a page flip, the rows
// inside the settings scroller), so the wallpaper pixels underneath the left
// margin of the panel are never redrawn and stale dark rows show up as a broken
// black line once a picture is set. A full-screen invalidate after each layout
// change forces the picture underneath to be repainted again.
static void repaint_backdrop(lv_event_t *event)
{
    (void)event;
    lv_obj_invalidate(lv_screen_active());
}

static void destroy_panel(void)
{
    // The home grid comes back as soon as no panel is covering it.
    if (home_layer) lv_obj_remove_flag(home_layer, LV_OBJ_FLAG_HIDDEN);
    if (city_dialog) {
        lv_obj_delete(city_dialog);
        city_dialog = NULL;
    }
    if (panel) lv_obj_delete(panel);
    panel = NULL;
    city_value = NULL;
    for (unsigned i = 0; i < TOOLS_PER_PAGE; ++i) tool_cards[i] = NULL;
    tools_counter = tools_prev = tools_next = NULL;
    tools_page = 0;
    panel_leaving = false;
}

static void finish_panel_exit(lv_anim_t *animation)
{
    destroy_panel();
    ui_transition_in(lv_screen_active());
}

static void close_panel(lv_event_t *event)
{
    if (!panel || panel_leaving) return;
    panel_leaving = true;
    ui_transition_out(panel, finish_panel_exit);
}

static void run_test(lv_event_t *event)
{
    int action = (intptr_t)lv_event_get_user_data(event);
    destroy_panel();
    action_callback(action);
}

// Compact header with a round back button, used by the panels that need more
// vertical room for setting rows.
static void make_panel_compact(const char *title)
{
    destroy_panel();
    panel = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, 480, 480);
    // A whisper of tint rather than a fully transparent panel: it is all but
    // invisible over the wallpaper, but it gives LVGL something to repaint
    // when only a child scrolls, so the left margin cannot keep stale black.
    // Hiding the home layer above keeps the home cards from bleeding through.
    if (home_layer) lv_obj_add_flag(home_layer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_bg_color(panel, lv_color_hex(BG), 0);
    lv_obj_set_style_bg_opa(panel, 24, 0);
    lv_obj_set_style_text_color(panel, lv_color_hex(TEXT), 0);
    lv_obj_set_style_text_font(panel, &ui_font_16, 0);
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    // The panel is see-through now, so its title can land on a bright part of
    // the picture. A hairline keeps it legible without a solid header bar.
    outline_text(label_at(panel, title, 88, 20, &ui_font_28, TEXT), 2);
    lv_obj_t *back = lv_button_create(panel);
    lv_obj_remove_style_all(back);
    lv_obj_set_pos(back, 24, 16);
    lv_obj_set_size(back, 46, 46);
    lv_obj_set_style_radius(back, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(CARD), 0);
    lv_obj_set_style_bg_opa(back, 148, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    ui_input_back_attach(back);
    lv_obj_add_event_cb(back, close_panel, LV_EVENT_CLICKED, NULL);
    lv_obj_t *icon = lv_label_create(back);
    lv_label_set_text(icon, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(icon, &ui_font_20, 0);
    lv_obj_set_style_text_color(icon, lv_color_hex(TEXT), 0);
    lv_obj_center(icon);
}

static void brightness_changed(lv_event_t *event)
{
    lv_obj_t *slider = lv_event_get_target(event);
    int brightness = lv_slider_get_value(slider);
    lv_label_set_text_fmt((lv_obj_t *)lv_event_get_user_data(event), "%d%%", brightness);
    display_brightness_set(brightness);
    // Writing flash on every step would wear the partition and stutter the
    // slider, so only the released value is persisted.
    if (lv_event_get_code(event) == LV_EVENT_RELEASED) media_settings_set_brightness(brightness);
}

static void volume_changed(lv_event_t *event)
{
    int volume = lv_slider_get_value(lv_event_get_target(event));
    lv_label_set_text_fmt((lv_obj_t *)lv_event_get_user_data(event), "%d%%", volume);
    if (lv_event_get_code(event) == LV_EVENT_RELEASED) media_ui_set_volume(volume);
}

static lv_obj_t *setting_tile(lv_obj_t *list, const char *title, lv_event_cb_t change)
{
    lv_obj_t *tile = lv_button_create(list);
    lv_obj_remove_style_all(tile);
    lv_obj_set_size(tile, lv_pct(100), 62);
    lv_obj_set_style_radius(tile, 16, 0);
    lv_obj_set_style_bg_color(tile, lv_color_hex(CARD), 0);
    lv_obj_set_style_bg_opa(tile, 148, 0);   // same glass as the home cards
    lv_obj_set_style_border_width(tile, 1, 0);
    lv_obj_set_style_border_color(tile, lv_color_hex(LINE), 0);
    lv_obj_set_style_border_opa(tile, 70, 0);
    lv_obj_set_style_bg_color(tile, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(tile, LV_OPA_80, LV_STATE_PRESSED);
    ui_input_attach(tile);
    lv_obj_t *name = label_at(tile, title, 0, 0, &ui_font_20, TEXT);
    outline_text(name, 1);
    lv_obj_align(name, LV_ALIGN_LEFT_MID, 16, 0);
    lv_obj_t *value = label_at(tile, "", 0, 0, &ui_font_20, 0x8fd1ed);
    lv_obj_align(value, LV_ALIGN_RIGHT_MID, -38, 0);
    lv_obj_t *chevron = label_at(tile, LV_SYMBOL_RIGHT, 0, 0, &ui_font_16, 0x5d6d82);
    lv_obj_align(chevron, LV_ALIGN_RIGHT_MID, -14, 0);
    lv_obj_add_event_cb(tile, change, LV_EVENT_CLICKED, value);
    return value;
}

// Full-width brightness and volume rows.
static lv_obj_t *slider_card(lv_obj_t *list, const char *title, int min, int max, int value,
                             uint32_t accent, lv_event_cb_t change)
{
    lv_obj_t *card = lv_obj_create(list);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, lv_pct(100), 88);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(CARD), 0);
    lv_obj_set_style_bg_opa(card, 148, 0);   // same glass as the home cards
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(LINE), 0);
    lv_obj_set_style_border_opa(card, 70, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);
    label_at(card, title, 16, 9, &ui_font_20, TEXT);
    lv_obj_t *readout = label_at(card, "", 0, 0, &ui_font_20, 0x8fd1ed);
    lv_label_set_text_fmt(readout, "%d%%", value);
    lv_obj_align(readout, LV_ALIGN_TOP_RIGHT, -16, 10);
    lv_obj_t *slider = lv_slider_create(card);
    lv_obj_set_pos(slider, 16, 54);
    lv_obj_set_size(slider, 398, 8);
    lv_slider_set_range(slider, min, max);
    lv_slider_set_value(slider, value, LV_ANIM_OFF);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(slider, lv_color_hex(0x33445a), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider, lv_color_hex(accent), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, lv_color_hex(0xd8e7f4), LV_PART_KNOB);
    lv_obj_set_ext_click_area(slider, 12);
    lv_obj_add_event_cb(slider, change, LV_EVENT_VALUE_CHANGED, readout);
    lv_obj_add_event_cb(slider, change, LV_EVENT_RELEASED, readout);
    return card;
}

// The utilities panel keeps the original 2 x 3 grid (206 x 111 cards at
// 24/250 x 79/205/331) and pages six entries at a time.  To add a feature,
// append one row at the END of tool_entries[]: it automatically lands on the
// last page, so existing cards never move.
typedef struct {
    const char *icon;
    const char *title;
    uint32_t accent;
    intptr_t action;
} tool_entry_t;

static const tool_entry_t tool_entries[] = {
    { LV_SYMBOL_TINT,       "天气",     0xcbb180, TOOL_WEATHER },
    { LV_SYMBOL_VOLUME_MAX, "分贝仪",   0x9bafc9, TOOL_METER },
    { LV_SYMBOL_FILE,       "阅读",     0x8fc7a0, 9 },
    { LV_SYMBOL_SHUFFLE,    "2048",     0xcf9ddb, 10 },
    { LV_SYMBOL_DIRECTORY,  "文件管理", 0x7cc7e1, 11 },
    // ---- page 2 and later ----
    { LV_SYMBOL_AUDIO,      "录音备忘", 0xeea489, 12 },
    { LV_SYMBOL_CHARGE,     "粒子引力", 0x7fa8e0, 14 },
    { LV_SYMBOL_EYE_OPEN,   "刮刮乐",   0xd39bd0, 15 },
    { LV_SYMBOL_BATTERY_FULL, "电量续航", 0x8fc7a0, 16 },
    { LV_SYMBOL_UPLOAD,     "无线传文件", 0x63cbe2, 17 },
};

static unsigned tools_pages(void)
{
    return (sizeof(tool_entries) / sizeof(tool_entries[0]) + TOOLS_PER_PAGE - 1) / TOOLS_PER_PAGE;
}

// Original card look: large icon centred near the top, title near the bottom.
static lv_obj_t *tool_card(int x, int y, const char *icon, const char *title,
                           uint32_t accent, intptr_t action)
{
    lv_obj_t *card = lv_button_create(panel);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_size(card, 206, 111);
    lv_obj_set_style_radius(card, 22, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(CARD), 0);
    lv_obj_set_style_bg_opa(card, 148, 0);   // same glass as the home cards
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(LINE), 0);
    lv_obj_set_style_border_opa(card, 70, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(card, LV_OPA_80, LV_STATE_PRESSED);
    ui_input_attach(card);
    lv_obj_add_event_cb(card, run_test, LV_EVENT_CLICKED, (void *)action);
    lv_obj_t *glyph = label_at(card, icon, 0, 0, &ui_font_28, accent);
    lv_obj_align(glyph, LV_ALIGN_TOP_MID, 0, 12);
    lv_obj_t *name = label_at(card, title, 0, 0, &ui_font_20, TEXT);
    lv_obj_align(name, LV_ALIGN_BOTTOM_MID, 0, -14);
    return card;
}

static void tools_render(void)
{
    const unsigned count = sizeof(tool_entries) / sizeof(tool_entries[0]);
    unsigned pages = tools_pages();
    if (tools_page >= pages) tools_page = 0;
    for (unsigned slot = 0; slot < TOOLS_PER_PAGE; ++slot) {
        if (tool_cards[slot]) lv_obj_delete(tool_cards[slot]);
        tool_cards[slot] = NULL;
    }
    unsigned first = tools_page * TOOLS_PER_PAGE;
    for (unsigned slot = 0; slot < TOOLS_PER_PAGE && first + slot < count; ++slot) {
        const tool_entry_t *entry = &tool_entries[first + slot];
        tool_cards[slot] = tool_card(24 + (slot % 2) * 226, 79 + (slot / 2) * 126,
                                    entry->icon, entry->title, entry->accent, entry->action);
    }
    lv_label_set_text_fmt(tools_counter, "%u / %u", tools_page + 1, pages);
    lv_obj_set_style_opa(tools_prev, tools_page ? LV_OPA_COVER : LV_OPA_40, 0);
    lv_obj_set_style_opa(tools_next, tools_page + 1 < pages ? LV_OPA_COVER : LV_OPA_40, 0);
    repaint_backdrop(NULL);
}

static void tools_step(lv_event_t *event)
{
    int direction = (int)(intptr_t)lv_event_get_user_data(event);
    int page = (int)tools_page + direction;
    if (page < 0 || (unsigned)page >= tools_pages()) return;
    tools_page = (unsigned)page;
    tools_render();
}

static void tools_gesture(lv_event_t *event)
{
    lv_indev_t *input = lv_indev_active();
    if (!input) return;
    lv_dir_t direction = lv_indev_get_gesture_dir(input);
    if (direction != LV_DIR_LEFT && direction != LV_DIR_RIGHT) return;
    lv_indev_wait_release(input);
    int page = (int)tools_page + (direction == LV_DIR_LEFT ? 1 : -1);
    if (page < 0 || (unsigned)page >= tools_pages()) return;
    tools_page = (unsigned)page;
    tools_render();
}

static lv_obj_t *tools_nav_button(int x, const char *symbol, int direction)
{
    lv_obj_t *button = lv_button_create(panel);
    lv_obj_set_pos(button, x, 17);
    lv_obj_set_size(button, 38, 38);
    lv_obj_set_style_radius(button, 12, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x1b2839), 0);
    lv_obj_set_style_bg_opa(button, 148, 0);
    lv_obj_set_style_border_width(button, 1, 0);
    lv_obj_set_style_border_color(button, lv_color_hex(LINE), 0);
    lv_obj_set_style_border_opa(button, 70, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    ui_input_attach(button);
    lv_obj_add_event_cb(button, tools_step, LV_EVENT_CLICKED, (void *)(intptr_t)direction);
    lv_obj_t *glyph = label_at(button, symbol, 0, 0, &ui_font_20, TEXT);
    lv_obj_center(glyph);
    return button;
}

static void tools_panel_open(void)
{
    make_panel_compact("工具/娱乐");
    tools_page = 0;
    tools_counter = label_at(panel, "", 0, 0, &ui_font_16, MUTED);
    lv_obj_set_pos(tools_counter, 286, 27);
    tools_prev = tools_nav_button(356, LV_SYMBOL_LEFT, -1);
    tools_next = tools_nav_button(402, LV_SYMBOL_RIGHT, 1);
    // Children carry LV_OBJ_FLAG_GESTURE_BUBBLE by default. Stop that chain at
    // the panel so the swipe is delivered here instead of climbing to the screen.
    lv_obj_remove_flag(panel, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(panel, tools_gesture, LV_EVENT_GESTURE, NULL);
    tools_render();
    ui_transition_in(panel);
}

static void show_photo_interval(lv_obj_t *value)
{
    int seconds = media_settings_photo_interval();
    if (seconds == 60) lv_label_set_text(value, "1 分钟");
    else lv_label_set_text_fmt(value, "%d 秒", seconds);
}

static void photo_interval_changed(lv_event_t *event)
{
    media_settings_cycle_photo_interval();
    show_photo_interval(lv_event_get_user_data(event));
}

static const char *photo_order_text(void)
{
    return media_settings_photo_sequential() ? "按文件名" : "随机";
}

static void photo_order_changed(lv_event_t *event)
{
    media_settings_set_photo_sequential(!media_settings_photo_sequential());
    lv_label_set_text(lv_event_get_user_data(event), photo_order_text());
}

static void photo_effect_changed(lv_event_t *event)
{
    media_settings_cycle_photo_effect();
    lv_label_set_text(lv_event_get_user_data(event), media_settings_photo_effect_name());
}

static const char *video_order_text(void)
{
    switch (media_settings_video_mode()) {
    case VIDEO_RANDOM: return "随机";
    case VIDEO_REPEAT: return "单个循环";
    default: return "按文件名";
    }
}

static void video_order_changed(lv_event_t *event)
{
    media_settings_cycle_video_mode();
    lv_label_set_text(lv_event_get_user_data(event), video_order_text());
}

static void show_screen_timeout(lv_obj_t *value)
{
    int minutes = media_settings_screen_minutes();
    if (minutes) lv_label_set_text_fmt(value, "%d 分钟", minutes);
    else lv_label_set_text(value, "关闭");
}

static void screen_timeout_changed(lv_event_t *event)
{
    media_settings_cycle_screen_minutes();
    show_screen_timeout(lv_event_get_user_data(event));
}

// City picker. The old row cycled one city per tap, which is unusable now that
// the list covers most of the country, so tapping the tile opens a scrollable
// list and jumps to the current choice.
static void city_pick(lv_event_t *event)
{
    int index = (intptr_t)lv_event_get_user_data(event);
    media_settings_set_city_index(index);
    if (city_value) lv_label_set_text(city_value, media_settings_city_name(index));
    ESP_LOGI("home", "weather city -> %s", media_settings_city_name(index));
    lv_obj_t *dialog = city_dialog;
    city_dialog = NULL;
    if (dialog) lv_obj_delete(dialog);
}

static void city_dialog_close(lv_event_t *event)
{
    lv_obj_t *dialog = city_dialog;
    city_dialog = NULL;
    if (dialog) lv_obj_delete(dialog);
}

static void city_picker(lv_event_t *event)
{
    if (city_dialog) return;
    city_dialog = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(city_dialog);
    lv_obj_set_size(city_dialog, 480, 480);
    lv_obj_set_style_bg_color(city_dialog, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(city_dialog, LV_OPA_60, 0);
    lv_obj_remove_flag(city_dialog, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(city_dialog, city_dialog_close, LV_EVENT_CLICKED, NULL);

    lv_obj_t *card = lv_obj_create(city_dialog);
    lv_obj_remove_style_all(card);
    lv_obj_set_pos(card, 48, 46);
    lv_obj_set_size(card, 384, 388);
    lv_obj_set_style_radius(card, 22, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x141d29), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x33455a), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);

    label_at(card, "选择天气城市", 24, 18, &ui_font_20, TEXT);
    lv_obj_t *close = lv_button_create(card);
    lv_obj_remove_style_all(close);
    lv_obj_set_pos(close, 324, 14);
    lv_obj_set_size(close, 36, 36);
    lv_obj_set_style_radius(close, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(close, lv_color_hex(0x25374d), 0);
    lv_obj_set_style_bg_opa(close, LV_OPA_COVER, 0);
    ui_input_attach(close);
    lv_obj_add_event_cb(close, city_dialog_close, LV_EVENT_CLICKED, NULL);
    lv_obj_t *icon = label_at(close, LV_SYMBOL_CLOSE, 0, 0, &ui_font_16, TEXT);
    lv_obj_center(icon);

    lv_obj_t *list = lv_obj_create(card);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 24, 66);
    lv_obj_set_size(list, 336, 296);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 6, 0);
    lv_obj_set_style_pad_column(list, 0, 0);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_width(list, 5, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(list, lv_color_hex(0x3d5168), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(list, LV_OPA_COVER, LV_PART_SCROLLBAR);

    int current = media_settings_city_index();
    int count = media_settings_city_count();
    lv_obj_t *focused = NULL;
    for (int i = 0; i < count; ++i) {
        bool active = i == current;
        lv_obj_t *row = lv_button_create(list);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 326, 44);
        lv_obj_set_style_radius(row, 12, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(active ? 0x2c4a63 : CARD), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, active ? 1 : 0, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(0x63cbe2), 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(0x2f4a63), LV_STATE_PRESSED);
        ui_input_attach(row);
        lv_obj_add_event_cb(row, city_pick, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *name = lv_label_create(row);
        lv_label_set_text(name, media_settings_city_name(i));
        lv_obj_set_style_text_font(name, &ui_font_16, 0);
        lv_obj_set_style_text_color(name, lv_color_hex(active ? 0xbfe9f6 : TEXT), 0);
        lv_obj_center(name);
        if (active) focused = row;
    }
    // Scroll to the current city so the list does not start at Beijing every
    // time; the layout has to be resolved before the target row has a position.
    lv_obj_update_layout(list);
    if (focused) lv_obj_scroll_to_view(focused, LV_ANIM_OFF);
}

static void show_idle_timeout(lv_obj_t *value)
{
    int minutes = media_settings_idle_minutes();
    if (minutes) lv_label_set_text_fmt(value, "%d 分钟", minutes);
    else lv_label_set_text(value, "关闭");
}

static void idle_timeout_changed(lv_event_t *event)
{
    media_settings_cycle_idle_minutes();
    show_idle_timeout(lv_event_get_user_data(event));
}

static void show_sleep_timer(lv_obj_t *value)
{
    int minutes = media_settings_sleep_minutes();
    if (minutes) lv_label_set_text_fmt(value, "%d 分钟", minutes);
    else lv_label_set_text(value, "关闭");
}

static void sleep_timer_changed(lv_event_t *event)
{
    media_settings_cycle_sleep_minutes();
    show_sleep_timer(lv_event_get_user_data(event));
}

static void show_night_mode(lv_obj_t *value)
{
    lv_label_set_text(value, media_settings_night_mode() ? "开启 22-7" : "关闭");
}

static void night_mode_changed(lv_event_t *event)
{
    media_settings_set_night_mode(!media_settings_night_mode());
    show_night_mode(lv_event_get_user_data(event));
}

static lv_obj_t *boot_anim_value, *shutdown_anim_value;
static lv_obj_t *scope_value;

// "播放范围" is a two-way switch, not a folder picker: 单文件夹 keeps playback
// inside the folder of the file you opened from the grid, 全部 walks the card.
static void show_scope_value(lv_obj_t *value)
{
    if (!value || !lv_obj_is_valid(value)) return;
    lv_label_set_text(value, media_settings_folder_only() ? "单文件夹" : "全部");
    lv_obj_set_width(value, 186);
    lv_label_set_long_mode(value, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(value, LV_ALIGN_RIGHT_MID, -38, 0);
}

// The range is worked out again from the next file that is opened, so a tap
// only has to flip the switch and repaint the row.
static void scope_toggle(lv_event_t *event)
{
    media_settings_set_folder_only(!media_settings_folder_only());
    show_scope_value(lv_event_get_user_data(event));
    ESP_LOGI("settings", "range row -> %s", media_settings_folder_only() ? "one folder" : "all");
}

// These two rows are switches, not pickers: the file itself is chosen by
// long-pressing it in the photo or video viewer. "未设置" means nothing has been
// chosen yet, so the tap is ignored instead of turning on an empty animation.
static void show_anim_value(lv_obj_t *value, bool shutdown_mode)
{
    if (!value || !lv_obj_is_valid(value)) return;
    const char *path = shutdown_mode ? media_settings_shutdown_anim() : media_settings_boot_anim();
    bool on = shutdown_mode ? media_settings_shutdown_anim_on() : media_settings_boot_anim_on();
    lv_label_set_text(value, path[0] ? (on ? "开" : "关") : "未设置");
    // Short on/off text now, so let the label size itself and sit flush with
    // the other rows' values instead of stretching a 226 px box leftwards.
    lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(value, LV_ALIGN_RIGHT_MID, -38, 0);
}

static void boot_anim_toggle(lv_event_t *event)
{
    if (!media_settings_boot_anim()[0]) return;
    media_settings_set_boot_anim_on(!media_settings_boot_anim_on());
    show_anim_value(lv_event_get_user_data(event), false);
}

static void shutdown_anim_toggle(lv_event_t *event)
{
    if (!media_settings_shutdown_anim()[0]) return;
    media_settings_set_shutdown_anim_on(!media_settings_shutdown_anim_on());
    show_anim_value(lv_event_get_user_data(event), true);
}

static void thumbnail_tool_clicked(lv_event_t *event)
{
    media_ui_thumbnail_tool_open();
}

static void usb_confirm_cancel(lv_event_t *event)
{
    if (usb_confirm_box) lv_msgbox_close(usb_confirm_box);
    usb_confirm_box = NULL;
}

static void usb_reader_page_open(void)
{
    if (!panel || usb_reader_page) return;
    usb_reader_page = lv_obj_create(panel);
    lv_obj_remove_style_all(usb_reader_page);
    lv_obj_set_size(usb_reader_page, 480, 480);
    lv_obj_center(usb_reader_page);
    lv_obj_set_style_bg_color(usb_reader_page, lv_color_hex(0x0b111a), 0);
    lv_obj_set_style_bg_opa(usb_reader_page, LV_OPA_COVER, 0);
    lv_obj_add_flag(usb_reader_page, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(usb_reader_page, 0, 0);
    lv_obj_set_scrollbar_mode(usb_reader_page, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(usb_reader_page, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(usb_reader_page);
    lv_label_set_text(title, "USB 读卡器模式");
    lv_obj_set_style_text_font(title, &ui_font_28, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xedf3fa), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 76);

    lv_obj_t *status = lv_label_create(usb_reader_page);
    lv_label_set_text(status, "电脑可读取和写入 SD 卡");
    lv_obj_set_style_text_font(status, &ui_font_20, 0);
    lv_obj_set_style_text_color(status, lv_color_hex(0x8fd1ed), 0);
    lv_obj_align(status, LV_ALIGN_TOP_MID, 0, 146);

    lv_obj_t *instruction = lv_label_create(usb_reader_page);
    lv_label_set_text(instruction, "正在由电脑管理存储卡\n请勿在设备上操作媒体文件");
    lv_obj_set_style_text_font(instruction, &ui_font_20, 0);
    lv_obj_set_style_text_color(instruction, lv_color_hex(0xc6d2df), 0);
    lv_obj_set_style_text_align(instruction, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(instruction, LV_ALIGN_CENTER, 0, -8);

    lv_obj_t *exit = lv_button_create(usb_reader_page);
    lv_obj_remove_style_all(exit);
    lv_obj_set_size(exit, 340, 66);
    lv_obj_align(exit, LV_ALIGN_BOTTOM_MID, 0, -74);
    lv_obj_set_style_radius(exit, 18, 0);
    lv_obj_set_style_bg_color(exit, lv_color_hex(0x24465e), 0);
    lv_obj_set_style_bg_opa(exit, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(exit, lv_color_hex(0x356584), LV_STATE_PRESSED);
    ui_input_attach(exit);
    lv_obj_t *exit_label = lv_label_create(exit);
    lv_label_set_text(exit_label, "安全弹出后退出");
    lv_obj_set_style_text_font(exit_label, &ui_font_20, 0);
    lv_obj_set_style_text_color(exit_label, lv_color_hex(0xffffff), 0);
    lv_obj_center(exit_label);
    lv_obj_add_event_cb(exit, usb_storage_clicked, LV_EVENT_CLICKED, usb_confirm_value);

    lv_obj_t *warning = lv_label_create(usb_reader_page);
    lv_label_set_text(warning, "请先在电脑端安全弹出 SD 卡");
    lv_obj_set_style_text_font(warning, &ui_font_16, 0);
    lv_obj_set_style_text_color(warning, lv_color_hex(0xe2b86e), 0);
    lv_obj_align(warning, LV_ALIGN_BOTTOM_MID, 0, -30);
}

static void usb_confirm_accept(lv_event_t *event)
{
    if (usb_confirm_box) lv_msgbox_close(usb_confirm_box);
    usb_confirm_box = NULL;
    esp_err_t result = usb_confirm_exit ? usb_storage_mode_exit() : usb_storage_mode_enter();
    if (result == ESP_OK && usb_confirm_exit) {
        if (usb_reader_page) lv_obj_delete(usb_reader_page);
        usb_reader_page = NULL;
        lv_label_set_text(usb_confirm_value, "点击进入");
    } else if (result == ESP_OK) {
        lv_label_set_text(usb_confirm_value, "电脑弹出后退出");
        usb_reader_page_open();
    } else {
        lv_label_set_text(usb_confirm_value, "切换失败");
    }
}

static void usb_storage_clicked(lv_event_t *event)
{
    if (usb_confirm_box) return;
    usb_confirm_value = lv_event_get_user_data(event);
    usb_confirm_exit = usb_storage_mode_active();
    if (!usb_confirm_exit && (media_ui_thumbnail_busy() || media_ui_video_session() ||
        media_ui_playback_active() || media_ui_music_session() || recorder_ui_busy() || assistant_ui_active())) {
        lv_label_set_text(usb_confirm_value, "请先停止播放");
        return;
    }

    usb_confirm_box = lv_msgbox_create(NULL);
    lv_obj_set_size(usb_confirm_box, 420, 250);
    lv_obj_center(usb_confirm_box);
    lv_obj_set_style_bg_color(usb_confirm_box, lv_color_hex(0x142131), 0);
    lv_obj_set_style_bg_opa(usb_confirm_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(usb_confirm_box, lv_color_hex(0x5b829f), 0);
    lv_obj_set_style_border_width(usb_confirm_box, 2, 0);
    lv_obj_set_style_radius(usb_confirm_box, 18, 0);
    lv_obj_t *title = lv_msgbox_add_title(usb_confirm_box,
                                          usb_confirm_exit ? "退出 USB 读卡器" : "进入 USB 读卡器");
    lv_obj_set_style_text_font(title, &ui_font_20, 0);
    lv_obj_t *text = lv_msgbox_add_text(usb_confirm_box, usb_confirm_exit ?
        "请先在电脑上安全弹出 SD 卡，再确认退出。" :
        "确认后 USB 口将切换为存储设备，电脑可读写 SD 卡；退出前请在电脑安全弹出。");
    lv_obj_set_style_text_font(text, &ui_font_20, 0);
    lv_obj_set_width(text, 380);
    lv_obj_set_style_text_color(text, lv_color_hex(0xedf3fa), 0);
    lv_obj_t *cancel = lv_msgbox_add_footer_button(usb_confirm_box, "取消");
    lv_obj_t *accept = lv_msgbox_add_footer_button(usb_confirm_box,
                                                   usb_confirm_exit ? "确认退出" : "确认进入");
    lv_obj_set_style_text_font(lv_obj_get_child(cancel, 0), &ui_font_20, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(accept, 0), &ui_font_20, 0);
    lv_obj_add_event_cb(cancel, usb_confirm_cancel, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(accept, usb_confirm_accept, LV_EVENT_CLICKED, NULL);
}

static void card_clicked(lv_event_t *event)
{
    if (recorder_ui_busy()) return;
    int action = (intptr_t)lv_event_get_user_data(event);
    ESP_LOGI("home", "card action=%d", action);
    if (action >= 6) media_ui_cancel_pending();
    if (action >= 3 && action <= 5) {
        media_ui_show(action - 2);
    } else if (action == 6) {
        assistant_ui_open();
    } else if (action == 7) {
        tools_panel_open();
    } else if (action == 8) {
        make_panel_compact("系统设置");
        city_dialog = NULL;
        lv_obj_t *list = lv_obj_create(panel);
        lv_obj_remove_style_all(list);
        lv_obj_set_pos(list, 24, 78);
        lv_obj_set_size(list, 432, 402);
        lv_obj_set_scroll_dir(list, LV_DIR_VER);
        lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
        // Let LVGL invalidate the viewport; repainting the full screen during
        // momentum scrolling also redraws the static header and margins.
        lv_obj_set_style_bg_color(list, lv_color_hex(0x607891), LV_PART_SCROLLBAR);
        lv_obj_set_style_bg_opa(list, LV_OPA_70, LV_PART_SCROLLBAR);
        lv_obj_set_style_width(list, 3, LV_PART_SCROLLBAR);
        lv_obj_set_style_pad_right(list, 4, 0);
        lv_obj_set_style_pad_bottom(list, 18, 0);
        lv_obj_set_style_pad_row(list, 14, 0);
        lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
        lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
        slider_card(list, "屏幕亮度", 10, 100, display_brightness_get(), 0x63cbe2, brightness_changed);
        slider_card(list, "系统音量", 0, 100, media_settings_volume(), 0x68cfb1, volume_changed);
        show_photo_interval(setting_tile(list, "相册轮播间隔", photo_interval_changed));
        lv_label_set_text(setting_tile(list, "图片切换顺序", photo_order_changed), photo_order_text());
        lv_label_set_text(setting_tile(list, "图片切换效果", photo_effect_changed),
                          media_settings_photo_effect_name());
        lv_label_set_text(setting_tile(list, "视频切换顺序", video_order_changed), video_order_text());
        show_screen_timeout(setting_tile(list, "自动熄屏", screen_timeout_changed));
        show_idle_timeout(setting_tile(list, "闲置自动关机", idle_timeout_changed));
        show_sleep_timer(setting_tile(list, "睡眠定时", sleep_timer_changed));
        show_night_mode(setting_tile(list, "夜间模式", night_mode_changed));
        boot_anim_value = setting_tile(list, "开机动画", boot_anim_toggle);
        show_anim_value(boot_anim_value, false);
        shutdown_anim_value = setting_tile(list, "关机动画", shutdown_anim_toggle);
        show_anim_value(shutdown_anim_value, true);
        scope_value = setting_tile(list, "播放范围", scope_toggle);
        show_scope_value(scope_value);
        city_value = setting_tile(list, "天气城市", city_picker);
        lv_label_set_text(city_value, media_settings_city()->name);
        lv_label_set_text(setting_tile(list, "USB读卡器", usb_storage_clicked), "点击进入");
        setting_tile(list, "生成图片/视频缩略图", thumbnail_tool_clicked);
        ui_transition_in(panel);
    }
}

static void create_card(lv_obj_t *screen, const char *title, const char *icon,
                        const char *detail, int x, int y, uint32_t accent, int action)
{
    lv_obj_t *card = lv_button_create(screen);
    lv_obj_remove_style_all(card);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_size(card, 206, 94);
    lv_obj_set_style_radius(card, 19, 0);
    // A sheet of tinted glass rather than a solid tile: the wallpaper has to
    // stay visible behind the grid, which is the whole point of setting one.
    // Half the old card colour is enough to read as a card over a bright
    // picture while still showing it through, and the wallpaper's own shade
    // underneath supplies the rest of the contrast for the small captions.
    // No wallpaper means a slightly darker tile over the plain background,
    // which nobody notices.
    lv_obj_set_style_bg_color(card, lv_color_hex(CARD), 0);
    lv_obj_set_style_bg_opa(card, 148, 0);   // 58%: still see-through, still readable
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(LINE), 0);
    lv_obj_set_style_border_opa(card, LV_OPA_70, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(card, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(card, lv_color_hex(accent), LV_STATE_PRESSED);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    ui_input_attach(card);
    lv_obj_add_event_cb(card, card_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)action);

    lv_obj_t *badge = lv_obj_create(card);
    lv_obj_remove_style_all(badge);
    lv_obj_set_pos(badge, 15, 13);
    lv_obj_set_size(badge, 38, 38);
    lv_obj_set_style_radius(badge, 12, 0);
    lv_obj_set_style_bg_color(badge, lv_color_mix(lv_color_hex(accent), lv_color_hex(CARD), 35), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
    lv_obj_remove_flag(badge, LV_OBJ_FLAG_CLICKABLE);
    if (action == 6) {
        lv_obj_t *tail = lv_obj_create(badge);
        lv_obj_remove_style_all(tail);
        lv_obj_set_pos(tail, 10, 20);
        lv_obj_set_size(tail, 6, 9);
        lv_obj_set_style_radius(tail, 1, 0);
        lv_obj_set_style_bg_color(tail, lv_color_hex(accent), 0);
        lv_obj_set_style_bg_opa(tail, LV_OPA_COVER, 0);
        lv_obj_remove_flag(tail, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t *bubble = lv_obj_create(badge);
        lv_obj_remove_style_all(bubble);
        lv_obj_set_pos(bubble, 7, 8);
        lv_obj_set_size(bubble, 25, 18);
        lv_obj_set_style_radius(bubble, 6, 0);
        lv_obj_set_style_bg_color(bubble, lv_color_hex(accent), 0);
        lv_obj_set_style_bg_opa(bubble, LV_OPA_COVER, 0);
        lv_obj_remove_flag(bubble, LV_OBJ_FLAG_CLICKABLE);
        for (int i = 0; i < 3; ++i) {
            lv_obj_t *point = lv_obj_create(bubble);
            lv_obj_remove_style_all(point);
            lv_obj_set_pos(point, 5 + i * 6, 8);
            lv_obj_set_size(point, 3, 3);
            lv_obj_set_style_radius(point, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(point, lv_color_hex(CARD), 0);
            lv_obj_set_style_bg_opa(point, LV_OPA_COVER, 0);
            lv_obj_remove_flag(point, LV_OBJ_FLAG_CLICKABLE);
        }
    } else {
        lv_obj_t *glyph = label_at(badge, icon, 0, 0, &ui_font_24, accent);
        lv_obj_center(glyph);
    }

    outline_text(label_at(card, title, 16, 61, &ui_font_20, TEXT), 2);
    lv_obj_t *meta = label_at(card, detail, 0, 18, &ui_font_12, MUTED);
    outline_text(meta, 1);
    if (action >= 3 && action <= 5) media_counts[action - 2] = meta;
    lv_obj_align(meta, LV_ALIGN_TOP_RIGHT, -15, 18);
    lv_obj_t *dot = lv_obj_create(card);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, 5, 5);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(accent), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_pos(dot, 184, 73);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
}

static void clock_clicked(lv_event_t *event)
{
    ESP_LOGI("home", "clock tapped");
    clock_ui_show();
}

static void weather_clicked(lv_event_t *event)
{
    action_callback(TOOL_WEATHER);
}

static void make_weather_strip(lv_obj_t *screen)
{
    lv_obj_t *strip = lv_button_create(screen);
    lv_obj_remove_style_all(strip);
    lv_obj_set_pos(strip, 28, 418);
    lv_obj_set_size(strip, 424, 42);
    lv_obj_set_style_radius(strip, 14, 0);
    lv_obj_set_style_bg_color(strip, lv_color_hex(0x121d2b), 0);
    lv_obj_set_style_bg_color(strip, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    // Same glass as the cards above it.
    lv_obj_set_style_bg_opa(strip, 148, 0);   // same glass as the cards
    lv_obj_set_style_bg_opa(strip, LV_OPA_80, LV_STATE_PRESSED);
    ui_input_attach(strip);
    lv_obj_add_event_cb(strip, weather_clicked, LV_EVENT_CLICKED, NULL);

    weather_city = label_at(strip, "", 0, 0, &ui_font_16, TEXT);
    lv_obj_align(weather_city, LV_ALIGN_LEFT_MID, 16, 0);
    weather_temp = label_at(strip, "", 0, 0, &ui_font_24, 0x68cfb1);
    lv_obj_align(weather_temp, LV_ALIGN_LEFT_MID, 92, 0);
    weather_condition = label_at(strip, "", 0, 0, &ui_font_20, TEXT);
    lv_obj_align(weather_condition, LV_ALIGN_LEFT_MID, 155, 0);
    weather_stale = label_at(strip, "待更新", 0, 0, &ui_font_12, 0xe4b477);
    lv_obj_align(weather_stale, LV_ALIGN_LEFT_MID, 244, 0);
    weather_range = label_at(strip, "", 0, 0, &ui_font_16, MUTED);
    lv_obj_align(weather_range, LV_ALIGN_RIGHT_MID, -36, 0);
    lv_obj_t *arrow = label_at(strip, LV_SYMBOL_RIGHT, 0, 0, &ui_font_16, MUTED);
    lv_obj_align(arrow, LV_ALIGN_RIGHT_MID, -13, 0);

    // Diagnostics and USB transfer feedback briefly cover the weather strip.
    status_banner = label_at(strip, "", 0, 0, &ui_font_16, TEXT);
    lv_obj_set_size(status_banner, 424, 42);
    lv_obj_set_style_bg_color(status_banner, lv_color_hex(0x121d2b), 0);
    lv_obj_set_style_bg_opa(status_banner, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(status_banner, 14, 0);
    lv_obj_set_style_pad_top(status_banner, 9, 0);
    lv_obj_set_style_text_align(status_banner, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(status_banner, LV_LABEL_LONG_DOT);
    lv_obj_add_flag(status_banner, LV_OBJ_FLAG_HIDDEN);
}

static void update_weather_strip(void)
{
    weather_summary_t summary;
    lv_label_set_text(weather_city, media_settings_city()->name);
    if (tools_ui_weather_summary(&summary)) {
        lv_label_set_text_fmt(weather_temp, "%d°", summary.temp);
        lv_label_set_text(weather_condition, summary.condition);
        lv_label_set_text_fmt(weather_range, "%d° / %d°", summary.low, summary.high);
        if (summary.stale) lv_obj_remove_flag(weather_stale, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(weather_stale, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_label_set_text(weather_temp, "");
        lv_label_set_text(weather_condition, "点击查看天气");
        lv_label_set_text(weather_range, "");
        lv_obj_add_flag(weather_stale, LV_OBJ_FLAG_HIDDEN);
    }
}

static void update_media_counts(void)
{
    const char *formats[] = {NULL, "%u 张图片", "%u 个视频", "%u 首音乐"};
    for (int kind = MEDIA_PHOTO; kind <= MEDIA_MUSIC; ++kind) {
        unsigned count = media_ui_count(kind);
        if (displayed_counts[kind] == count) continue;
        displayed_counts[kind] = count;
        lv_label_set_text_fmt(media_counts[kind], formats[kind], count);
    }
}

void home_ui_create(home_action_cb_t callback)
{
    action_callback = callback;
    board_status_init();
    lv_obj_t *screen = lv_screen_active();
    ui_nav_set_home(screen);   // ultimate fallback for full-screen pages
    lv_obj_set_style_bg_color(screen, lv_color_hex(BG), 0);
    lv_obj_set_style_bg_grad_dir(screen, LV_GRAD_DIR_NONE, 0);
    lv_obj_set_style_text_color(screen, lv_color_hex(TEXT), 0);
    lv_obj_set_style_text_font(screen, &ui_font_16, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    // Behind every widget, and before any of them exist. Nothing has been
    // created on this screen yet, so the picture lands at the bottom of the
    // stack; a missing or broken wallpaper simply stays hidden.
    wallpaper_attach(screen);
    home_layer = lv_obj_create(screen);
    lv_obj_remove_style_all(home_layer);
    lv_obj_set_pos(home_layer, 0, 0);
    lv_obj_set_size(home_layer, 480, 480);
    lv_obj_set_style_bg_opa(home_layer, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(home_layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(home_layer, LV_OBJ_FLAG_CLICKABLE);
    // The header turns into the wall clock after a few seconds; tapping it
    // opens the full face. A plain label is a fragile tap target, so an
    // invisible container carries the click instead.
    lv_obj_t *clock_hit = lv_obj_create(home_layer);
    lv_obj_remove_style_all(clock_hit);
    lv_obj_set_pos(clock_hit, 20, 16);
    lv_obj_set_size(clock_hit, 136, 60);
    lv_obj_remove_flag(clock_hit, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(clock_hit, LV_OBJ_FLAG_CLICKABLE);
    ui_input_attach(clock_hit);
    lv_obj_add_event_cb(clock_hit, clock_clicked, LV_EVENT_CLICKED, NULL);
    clock_label = label_at(clock_hit, "多媒体", 10, 11, &ui_font_28, TEXT);
    label_at(home_layer, "多媒体中心", 32, 65, &ui_font_12, MUTED);

    battery_text = label_at(home_layer, "--%", 0, 0, &ui_font_16, TEXT);
    lv_obj_align(battery_text, LV_ALIGN_TOP_RIGHT, -72, 36);
    battery_charge = label_at(home_layer, LV_SYMBOL_CHARGE, 0, 0, &ui_font_16, 0x65d4b3);
    lv_obj_align(battery_charge, LV_ALIGN_TOP_RIGHT, -119, 36);
    lv_obj_t *body = lv_obj_create(home_layer);
    lv_obj_remove_style_all(body);
    lv_obj_set_pos(body, 417, 38);
    lv_obj_set_size(body, 27, 14);
    lv_obj_set_style_radius(body, 3, 0);
    lv_obj_set_style_border_width(body, 1, 0);
    lv_obj_set_style_border_color(body, lv_color_hex(0x9eadc1), 0);
    battery_fill = lv_obj_create(body);
    lv_obj_remove_style_all(battery_fill);
    lv_obj_set_pos(battery_fill, 3, 3);
    lv_obj_set_size(battery_fill, 21, 8);
    lv_obj_set_style_radius(battery_fill, 1, 0);
    lv_obj_set_style_bg_opa(battery_fill, LV_OPA_COVER, 0);
    lv_obj_t *nub = lv_obj_create(home_layer);
    lv_obj_remove_style_all(nub);
    lv_obj_set_pos(nub, 445, 42);
    lv_obj_set_size(nub, 2, 6);
    lv_obj_set_style_radius(nub, 1, 0);
    lv_obj_set_style_bg_color(nub, lv_color_hex(0x9eadc1), 0);
    lv_obj_set_style_bg_opa(nub, LV_OPA_COVER, 0);

    create_card(home_layer, "相册", LV_SYMBOL_IMAGE, "", 28, 99, 0x63cbe2, 3);
    create_card(home_layer, "视频", LV_SYMBOL_VIDEO, "", 246, 99, 0x7b9cf3, 4);
    create_card(home_layer, "音乐", LV_SYMBOL_AUDIO, "", 28, 205, 0x68cfb1, 5);
    for (int kind = MEDIA_PHOTO; kind <= MEDIA_MUSIC; ++kind) displayed_counts[kind] = UINT32_MAX;
    create_card(home_layer, "小智助手", LV_SYMBOL_CALL, "智能对话", 246, 205, 0xa6a3e4, 6);
    create_card(home_layer, "工具/娱乐", LV_SYMBOL_LIST, "工具与游戏", 28, 311, 0xcbb180, 7);
    create_card(home_layer, "系统设置", LV_SYMBOL_SETTINGS, "显示、声音与轮播", 246, 311, 0x9bafc9, 8);

    make_weather_strip(home_layer);
    home_ui_poll();
}

void home_ui_poll(void)
{
    static int64_t next_poll;
    if (!battery_text || esp_timer_get_time() < next_poll) return;
    next_poll = esp_timer_get_time() + 5000000;
    update_weather_strip();
    update_media_counts();
    if (status_until && esp_timer_get_time() >= status_until) {
        lv_obj_add_flag(status_banner, LV_OBJ_FLAG_HIDDEN);
        status_until = 0;
    }
    board_status_t status = board_status_read();
    if (status.clock_valid) lv_label_set_text_fmt(clock_label, "%02u:%02u", status.hour, status.minute);
    if (!status.available)
        lv_label_set_text(battery_text, "--%");
    else if (!status.battery_present) lv_label_set_text(battery_text, "外接供电");
    else if (status.charge_done) lv_label_set_text(battery_text, "已充满");
    else if (status.percent < 0) lv_label_set_text(battery_text, "--%");
    else lv_label_set_text_fmt(battery_text, "%d%%", status.percent);
    lv_obj_align(battery_text, LV_ALIGN_TOP_RIGHT, -72, 36);
    if (status.charging && status.battery_present && !status.charge_done)
        lv_obj_remove_flag(battery_charge, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(battery_charge, LV_OBJ_FLAG_HIDDEN);
    int fill_percent = status.charge_done ? 100 : status.percent;
    if (fill_percent < 0) lv_obj_add_flag(battery_fill, LV_OBJ_FLAG_HIDDEN);
    else {
        lv_obj_remove_flag(battery_fill, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_width(battery_fill, fill_percent * 21 / 100);
        lv_obj_set_style_bg_color(battery_fill, lv_color_hex(fill_percent <= 15 ? 0xe49a65 : 0x68cfb1), 0);
    }
    static bool logged;
    if (!logged) {
        ESP_LOGI("home", "power available=%d battery=%d percent=%d charging=%d usb=%d charge_state=%u full=%d rtc_valid=%d",
            status.available, status.battery_present, status.percent, status.charging, status.usb_power,
            status.charge_state, status.charge_done, status.clock_valid);
        logged = true;
    }
}

void home_ui_show_status(const char *text)
{
    if (text && text[0]) {
        lv_label_set_text(status_banner, text);
        lv_obj_remove_flag(status_banner, LV_OBJ_FLAG_HIDDEN);
        status_until = esp_timer_get_time() + 5000000;
    } else {
        lv_obj_add_flag(status_banner, LV_OBJ_FLAG_HIDDEN);
        status_until = 0;
    }
}
