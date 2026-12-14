#include "ui_nav.h"
#include <string.h>
#include "esp_log.h"
#include "ui_fonts.h"
#include "ui_input.h"

#define UI_NAV_DEPTH 8
static lv_obj_t *stack[UI_NAV_DEPTH];
static unsigned depth;
static lv_obj_t *home_screen;
static const char *TAG = "ui_nav";

void ui_nav_set_home(lv_obj_t *screen)
{
    home_screen = screen;
}

void ui_nav_push(void)
{
    if (depth == UI_NAV_DEPTH) {
        // Pathological nesting: drop the oldest entry rather than overflow.
        memmove(&stack[0], &stack[1], (UI_NAV_DEPTH - 1) * sizeof(stack[0]));
        --depth;
    }
    stack[depth++] = lv_screen_active();
}

void ui_nav_forget(lv_obj_t *screen)
{
    for (unsigned i = 0; i < depth; ++i)
        if (stack[i] == screen) stack[i] = home_screen;
}

void ui_nav_reset(void)
{
    memset(stack, 0, sizeof(stack));
    depth = 0;
}

void ui_nav_pop(lv_obj_t *closing_page)
{
    lv_obj_t *target = home_screen;
    if (depth) {
        target = stack[--depth];
        stack[depth] = NULL;
    }
    // A page must never try to return to itself, and a NULL entry (a page that
    // was already forgotten) must not leave the display on a dead screen.
    if (!target || target == closing_page) target = home_screen;
    if (!target) {
        ESP_LOGW(TAG, "no screen to return to");
        return;
    }
    lv_screen_load(target);
    ESP_LOGD(TAG, "back to %p depth=%u", target, depth);
}

lv_obj_t *ui_nav_floating_back(lv_obj_t *parent, lv_event_cb_t on_click)
{
    // Full-screen pages have no header bar, so the back affordance floats over
    // the content. Half-transparent on purpose: the picture or particles behind
    // it stay visible.
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, 16, 16);
    lv_obj_set_size(button, 46, 46);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x0b1220), 0);
    lv_obj_set_style_bg_opa(button, 0xb4, 0);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(button, 0xe0, LV_STATE_PRESSED);
    ui_input_back_attach(button);
    if (on_click) lv_obj_add_event_cb(button, on_click, LV_EVENT_CLICKED, NULL);
    lv_obj_t *glyph = lv_label_create(button);
    lv_label_set_text(glyph, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_font(glyph, &ui_font_20, 0);
    lv_obj_set_style_text_color(glyph, lv_color_hex(0xedf3fa), 0);
    lv_obj_center(glyph);
    return button;
}

