#include "ui_input.h"

// Anything beyond this many pixels between press and release counts as a drag.
enum { TAP_SLOP = 16 };

static lv_point_t anchor;
static bool anchored;

static void remember(lv_event_t *event)
{
    lv_indev_t *input = lv_indev_active();
    anchored = input != NULL;
    anchor.x = anchor.y = 0;
    if (input) lv_indev_get_point(input, &anchor);
}

void ui_input_forget(void)
{
    anchored = false;
}

bool ui_input_tapped(void)
{
    if (!anchored) return true;
    anchored = false;
    lv_indev_t *input = lv_indev_active();
    if (!input) return true;
    lv_point_t point;
    lv_indev_get_point(input, &point);
    int dx = point.x - anchor.x, dy = point.y - anchor.y;
    if (dx < 0) dx = -dx;
    if (dy < 0) dy = -dy;
    return dx <= TAP_SLOP && dy <= TAP_SLOP;
}

static void filter(lv_event_t *event)
{
    if (!ui_input_tapped()) lv_event_stop_processing(event);
}

void ui_input_attach(lv_obj_t *obj)
{
    lv_obj_add_event_cb(obj, remember, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(obj, filter, LV_EVENT_CLICKED, NULL);
}

void ui_input_back_attach(lv_obj_t *obj)
{
    lv_obj_set_ext_click_area(obj, 12);
    ui_input_attach(obj);
}
