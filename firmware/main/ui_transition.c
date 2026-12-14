#include "display_control.h"
#include "ui_transition.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "media_settings.h"

static lv_obj_t *panel_transition;
static lv_anim_completed_cb_t panel_completion;
static int panel_level = 100;
static int applied_brightness = -1;

static void set_veil_opacity(void *object, int32_t opacity)
{
    lv_obj_set_style_bg_opa(object, opacity, 0);
}

static void remove_veil(lv_anim_t *animation)
{
    lv_obj_t *parent = lv_obj_get_parent(animation->var);
    lv_obj_delete(animation->var);
    // Clear the last veil frame once, rather than relying on later scrolling
    // to repaint stale dimmed pixels outside the moving rows.
    if (parent) lv_obj_invalidate(parent);
}

static lv_obj_t *transition_layer(lv_obj_t *page, bool leaving)
{
    lv_obj_t *veil = lv_obj_create(page);
    lv_obj_remove_style_all(veil);
    lv_obj_set_size(veil, lv_pct(100), lv_pct(100));
    lv_obj_remove_flag(veil, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_GESTURE_BUBBLE);
    if (!leaving) lv_obj_remove_flag(veil, LV_OBJ_FLAG_CLICKABLE);
    return veil;
}

static void transition(lv_obj_t *page, bool leaving, lv_anim_completed_cb_t complete)
{
    ui_transition_cancel_panel_fade();
    lv_obj_t *veil = transition_layer(page, leaving);
    lv_obj_set_style_bg_color(veil, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(veil, leaving ? LV_OPA_TRANSP : LV_OPA_80, 0);

    lv_anim_t animation;
    lv_anim_init(&animation);
    lv_anim_set_var(&animation, veil);
    lv_anim_set_exec_cb(&animation, set_veil_opacity);
    lv_anim_set_values(&animation, leaving ? LV_OPA_TRANSP : LV_OPA_80,
                       leaving ? LV_OPA_80 : LV_OPA_TRANSP);
    lv_anim_set_delay(&animation, leaving ? 0 : 30);
    lv_anim_set_duration(&animation, leaving ? 160 : 240);
    lv_anim_set_completed_cb(&animation, complete ? complete : remove_veil);
    lv_anim_start(&animation);
}

void ui_transition_in(lv_obj_t *page) { transition(page, false, NULL); }

void ui_transition_out(lv_obj_t *page, lv_anim_completed_cb_t complete)
{
    transition(page, true, complete);
}

static void set_panel_level(void *object, int32_t level)
{
    panel_level = level;
    int percent = (media_settings_brightness() * level + 50) / 100;
    if (percent == applied_brightness) return;
    if (display_brightness_set(percent) == ESP_OK) applied_brightness = percent;
}

static void restore_panel_level(void)
{
    set_panel_level(NULL, 100);
    applied_brightness = -1;
}

static void cancel_panel_transition(lv_event_t *event)
{
    if (lv_event_get_target(event) != panel_transition) return;
    panel_transition = NULL;
    restore_panel_level();
}

static void finish_panel_transition(lv_anim_t *animation)
{
    lv_anim_completed_cb_t complete = panel_completion;
    panel_transition = NULL;
    ESP_LOGI("transition", "Panel fade complete level=%d", panel_level);
    if (complete) complete(animation);
    else remove_veil(animation);
    if (!panel_transition) restore_panel_level();
}

static void transition_panel(lv_obj_t *page, bool leaving, lv_anim_completed_cb_t complete)
{
    if (panel_transition) {
        lv_obj_t *previous = panel_transition;
        panel_transition = NULL;
        lv_obj_delete(previous);
    }
    panel_transition = transition_layer(page, leaving);
    panel_completion = complete;
    lv_obj_add_event_cb(panel_transition, cancel_panel_transition, LV_EVENT_DELETE, NULL);

    // Draw the new static scene at minimum brightness, then brighten the panel
    // without changing the scene's pixels or the user's saved brightness.
    int start = leaving ? panel_level : 0;
    set_panel_level(NULL, start);
    if (!leaving) lv_obj_invalidate(page);
    ESP_LOGI("transition", "Panel fade %s from=%d", leaving ? "out" : "in", start);

    lv_anim_t animation;
    lv_anim_init(&animation);
    lv_anim_set_var(&animation, panel_transition);
    lv_anim_set_exec_cb(&animation, set_panel_level);
    lv_anim_set_values(&animation, start, leaving ? 0 : 100);
    lv_anim_set_delay(&animation, leaving ? 0 : 60);
    lv_anim_set_duration(&animation, leaving ? 160 : 240);
    lv_anim_set_completed_cb(&animation, finish_panel_transition);
    lv_anim_start(&animation);
}

void ui_transition_panel_in(lv_obj_t *page, lv_anim_completed_cb_t complete)
{
    transition_panel(page, false, complete);
}

void ui_transition_panel_out(lv_obj_t *page, lv_anim_completed_cb_t complete)
{
    transition_panel(page, true, complete);
}

void ui_transition_cancel_panel_fade(void)
{
    if (panel_transition) lv_obj_delete(panel_transition);
}
