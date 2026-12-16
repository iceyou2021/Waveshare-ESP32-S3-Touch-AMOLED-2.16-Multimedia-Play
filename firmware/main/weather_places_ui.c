#include "weather_places_ui.h"
#include "weather_places.h"
#include "ui_fonts.h"
#include "ui_input.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

LV_FONT_DECLARE(ui_font_places);
static lv_obj_t *page, *list, *keyboard, *input, *lat_input, *lon_input, *hint;
static void (*changed)(void);
static int province, city, mode;
static unsigned limit;
enum { BROWSE, SEARCH, COORDS };

static lv_obj_t *label(lv_obj_t *parent, const char *s, int x, int y)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_label_set_text(obj, s);
    lv_obj_set_style_text_font(obj, &ui_font_places, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(0xedf3fa), 0);
    lv_obj_set_pos(obj, x, y);
    return obj;
}

static lv_obj_t *button(lv_obj_t *parent, const char *s, int x, int y, int w, int h,
                        lv_event_cb_t cb, void *data)
{
    lv_obj_t *obj = lv_button_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_radius(obj, 10, 0);
    lv_obj_set_style_bg_color(obj, lv_color_hex(0x25374d), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    ui_input_attach(obj);
    lv_obj_add_event_cb(obj, cb, LV_EVENT_CLICKED, data);
    lv_obj_t *text = label(obj, s, 0, 0);
    lv_obj_set_width(text, w - 12);
    lv_label_set_long_mode(text, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(text);
    return obj;
}

void weather_places_ui_close(void)
{
    if (page) lv_obj_delete(page);
    page = list = keyboard = input = lat_input = lon_input = hint = NULL;
    changed = NULL;
}

static void finish(void)
{
    void (*cb)(void) = changed;
    weather_places_ui_close();
    if (cb) cb();
}

static void render(void);

static void back(lv_event_t *e)
{
    if (mode != BROWSE) { mode = BROWSE; render(); }
    else if (city >= 0) { city = -1; render(); }
    else if (province >= 0) { province = -1; render(); }
    else weather_places_ui_close();
}

static void row_clicked(lv_event_t *e)
{
    unsigned id = (unsigned)(uintptr_t)lv_event_get_user_data(e) - 1;
    if (mode == SEARCH || city >= 0) {
        weather_place_select(id);
        finish();
    } else if (province >= 0) {
        city = id;
        render();
    } else {
        province = id;
        render();
    }
}

static void use_city(lv_event_t *e)
{
    unsigned n;
    const place_node_t *cities = weather_cities(&n);
    if (city >= 0 && (unsigned)city < n && cities[city].count) {
        weather_place_select(cities[city].first);
        finish();
    }
}

static void more(lv_event_t *e) { limit += 40; render(); }

static void search_province(lv_event_t *e)
{
    province = (int)(uintptr_t)lv_event_get_user_data(e) - 1;
    city = -1;
    mode = BROWSE;
    render();
}

static void search_city(lv_event_t *e)
{
    unsigned n;
    const place_node_t *cities = weather_cities(&n);
    city = (int)(uintptr_t)lv_event_get_user_data(e) - 1;
    province = cities[city].parent;
    mode = BROWSE;
    render();
}

static bool matches(const place_node_t *node, const char *q)
{
    return !*q || strstr(node->name, q) || strstr(node->search, q);
}

static void fill_list(void)
{
    if (!list) return;
    lv_obj_clean(list);
    unsigned pn, cn, dn;
    const place_node_t *p = weather_provinces(&pn);
    const place_node_t *c = weather_cities(&cn);
    const place_node_t *d = weather_districts(&dn);
    if (mode == SEARCH) {
        const char *q = input ? lv_textarea_get_text(input) : "";
        if (!*q) { label(list, "输入地名拼音或首字母", 8, 8); return; }
        char query[80];
        snprintf(query, sizeof(query), "%s", q);
        for (char *s = query; *s; ++s) if ((unsigned char)*s < 128) *s = tolower((unsigned char)*s);
        unsigned found = 0;
        for (unsigned i = 0; i < pn; ++i) {
            if (!matches(&p[i], query)) continue;
            if (found++ < limit)
                button(list, p[i].name, 0, 0, 350, 38, search_province, (void *)(uintptr_t)(i + 1));
        }
        for (unsigned i = 0; i < cn; ++i) {
            if (!matches(&c[i], query)) continue;
            if (found++ < limit) {
                char title[96];
                snprintf(title, sizeof(title), "%s / %s", p[c[i].parent].name, c[i].name);
                button(list, title, 0, 0, 350, 38, search_city, (void *)(uintptr_t)(i + 1));
            }
        }
        for (unsigned i = 0; i < dn; ++i) {
            unsigned ci = d[i].parent, pi = c[ci].parent;
            if (!matches(&d[i], query)) continue;
            if (found++ < limit) {
                char title[128];
                snprintf(title, sizeof(title), "%s / %s / %s", p[pi].name, c[ci].name, d[i].name);
                button(list, title, 0, 0, 350, 38, row_clicked, (void *)(uintptr_t)(i + 1));
            }
        }
        if (found > limit) button(list, "更多", 0, 0, 350, 38, more, NULL);
        if (!found) label(list, "没有找到匹配地点", 8, 8);
        return;
    }
    const place_node_t *nodes = p;
    unsigned first = 0, count = pn;
    if (city >= 0) { nodes = d; first = c[city].first; count = c[city].count; }
    else if (province >= 0) { nodes = c; first = p[province].first; count = p[province].count; }
    for (unsigned i = first; i < first + count; ++i)
        button(list, nodes[i].name, 0, 0, 350, 38, row_clicked, (void *)(uintptr_t)(i + 1));
}

static void search_changed(lv_event_t *e) { limit = 40; fill_list(); }

static void keyboard_done(lv_event_t *e)
{
    if (mode == SEARCH) {
        lv_obj_add_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_height(list, 350);
    }
}

static void focus_field(lv_event_t *e)
{
    if (keyboard) {
        lv_keyboard_set_textarea(keyboard, lv_event_get_target(e));
        lv_obj_remove_flag(keyboard, LV_OBJ_FLAG_HIDDEN);
        if (mode == SEARCH && list) lv_obj_set_height(list, 166);
    }
}

static lv_obj_t *field(const char *placeholder, int y)
{
    lv_obj_t *obj = lv_textarea_create(page);
    lv_obj_set_pos(obj, 48, y);
    lv_obj_set_size(obj, 384, 42);
    lv_textarea_set_one_line(obj, true);
    lv_textarea_set_placeholder_text(obj, placeholder);
    lv_obj_set_style_text_font(obj, &ui_font_places, 0);
    lv_obj_add_event_cb(obj, focus_field, LV_EVENT_FOCUSED, NULL);
    lv_obj_add_event_cb(obj, focus_field, LV_EVENT_CLICKED, NULL);
    return obj;
}

static bool parse_coord(lv_obj_t *obj, float *value)
{
    const char *s = lv_textarea_get_text(obj);
    char *end;
    *value = strtof(s, &end);
    return *s && !*end;
}

static void save_coords(lv_event_t *e)
{
    float lat, lon;
    if (!parse_coord(lat_input, &lat) || !parse_coord(lon_input, &lon) ||
        !weather_place_coordinates(lat, lon)) {
        lv_label_set_text(hint, "请输入有效的经纬度");
        return;
    }
    finish();
}

static void switch_mode(lv_event_t *e)
{
    mode = (int)(intptr_t)lv_event_get_user_data(e);
    limit = 40;
    render();
}

static void render(void)
{
    if (!page) return;
    lv_obj_clean(page);
    list = keyboard = input = lat_input = lon_input = hint = NULL;
    button(page, "返回", 24, 14, 72, 38, back, NULL);
    if (mode == COORDS) {
        label(page, "自定义位置", 112, 20);
        label(page, "纬度（-90 至 90）", 48, 60);
        lat_input = field("例如 30.1234", 86);
        label(page, "经度（-180 至 180）", 48, 132);
        lon_input = field("例如 120.1234", 158);
        lv_textarea_set_accepted_chars(lat_input, "-0123456789.");
        lv_textarea_set_accepted_chars(lon_input, "-0123456789.");
        const weather_city_t *current = weather_place_current();
        if (weather_place_id() == WEATHER_PLACE_CUSTOM) {
            char buf[24];
            snprintf(buf, sizeof(buf), "%.5f", current->latitude); lv_textarea_set_text(lat_input, buf);
            snprintf(buf, sizeof(buf), "%.5f", current->longitude); lv_textarea_set_text(lon_input, buf);
        }
        button(page, "保存", 340, 208, 92, 38, save_coords, NULL);
        hint = label(page, "使用 WGS84 坐标", 48, 214);
        keyboard = lv_keyboard_create(page);
        lv_obj_set_size(keyboard, 480, 206);
        lv_obj_align(keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_keyboard_set_mode(keyboard, LV_KEYBOARD_MODE_NUMBER);
        lv_keyboard_set_textarea(keyboard, lat_input);
        return;
    }
    if (mode == SEARCH) {
        label(page, "搜索地点", 112, 20);
        input = field("输入拼音首字母，例如 WZ", 60);
        lv_obj_add_event_cb(input, search_changed, LV_EVENT_VALUE_CHANGED, NULL);
        keyboard = lv_keyboard_create(page);
        lv_obj_set_size(keyboard, 480, 200);
        lv_obj_align(keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_keyboard_set_mode(keyboard, LV_KEYBOARD_MODE_TEXT_UPPER);
        lv_keyboard_set_textarea(keyboard, input);
        lv_obj_add_event_cb(keyboard, keyboard_done, LV_EVENT_READY, NULL);
        lv_obj_add_event_cb(keyboard, keyboard_done, LV_EVENT_CANCEL, NULL);
    } else {
        unsigned pn, cn;
        const place_node_t *p = weather_provinces(&pn), *c = weather_cities(&cn);
        const char *title = city >= 0 ? c[city].name : province >= 0 ? p[province].name : "选择天气地点";
        label(page, title, 112, 20);
        if (city >= 0) button(page, "使用本市", 320, 14, 136, 38, use_city, NULL);
        button(page, "搜索", 24, 58, 100, 36, switch_mode, (void *)(intptr_t)SEARCH);
        button(page, "经纬度", 132, 58, 120, 36, switch_mode, (void *)(intptr_t)COORDS);
    }
    list = lv_obj_create(page);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 48, mode == SEARCH ? 108 : 100);
    lv_obj_set_size(list, 384, mode == SEARCH ? 166 : 354);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 5, 0);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
    fill_list();
}

void weather_places_ui_open(void (*on_change)(void))
{
    if (page) return;
    changed = on_change;
    mode = BROWSE;
    unsigned dn, cn;
    const place_node_t *d = weather_districts(&dn), *c = weather_cities(&cn);
    int id = weather_place_id();
    city = id >= 0 && (unsigned)id < dn ? d[id].parent : -1;
    province = city >= 0 && (unsigned)city < cn ? c[city].parent : -1;
    page = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, 480, 480);
    lv_obj_set_style_bg_color(page, lv_color_hex(0x141d29), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    render();
}
