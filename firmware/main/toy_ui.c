#include "toy_ui.h"
#include "media_image.h"
#include "media_settings.h"
#include "media_ui.h"
#include "ui_fonts.h"
#include "ui_input.h"
#include "ui_nav.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "lvgl.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "toy"

#define SCREEN_W 480
#define SCREEN_H 480
// Both toys are full-screen pages: the content runs edge to edge and the only
// chrome is a translucent floating back button plus a hint line at the bottom.
#define STAGE_W SCREEN_W
#define STAGE_H SCREEN_H

#define BG_COLOR 0x070b12
#define CARD_COLOR 0x182332
#define LINE_COLOR 0x28384d
#define TEXT_COLOR 0xedf3fa
#define MUTED_COLOR 0x8d9db3
#define HINT_BOTTOM_GAP 22

enum { MODE_NONE, MODE_PARTICLES, MODE_SCRATCH };

static int mode;
static lv_obj_t *page;
static lv_obj_t *hint_label;
static lv_obj_t *back_button;
static lv_timer_t *tick;

// --- shared page chrome -----------------------------------------------------

static void back_clicked(lv_event_t *event)
{
    (void)event;
    toy_ui_close();
}

static void make_page(const char *hint)
{
    page = lv_obj_create(NULL);
    lv_obj_remove_style_all(page);
    lv_obj_set_size(page, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(page, lv_color_hex(BG_COLOR), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(page, lv_color_hex(TEXT_COLOR), 0);
    lv_obj_set_style_text_font(page, &ui_font_16, 0);
    lv_obj_remove_flag(page, LV_OBJ_FLAG_SCROLLABLE);

    back_button = ui_nav_floating_back(page, back_clicked);

    hint_label = lv_label_create(page);
    lv_label_set_text(hint_label, hint);
    lv_obj_set_width(hint_label, SCREEN_W - 32);
    lv_obj_set_style_text_align(hint_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(hint_label, &ui_font_16, 0);
    lv_obj_set_style_text_color(hint_label, lv_color_hex(TEXT_COLOR), 0);
    lv_obj_set_style_text_opa(hint_label, 0xd0, 0);
    lv_obj_align(hint_label, LV_ALIGN_BOTTOM_MID, 0, -HINT_BOTTOM_GAP);
}

// The stage / canvas is created after the chrome, so lift the controls back on
// top once the content exists.
static void raise_chrome(void)
{
    if (hint_label) lv_obj_move_foreground(hint_label);
    if (back_button) lv_obj_move_foreground(back_button);
}

// --- particle gravity well --------------------------------------------------

#define PARTICLE_COUNT 200
#define PARTICLE_MAX_SPEED 13.0f

typedef struct {
    float x, y, vx, vy;
    // Fixed hue per particle; see particle_draw().
    uint16_t hue;
} particle_t;

static particle_t *particles;
static lv_obj_t *particle_stage;
static bool pointer_down;
static int pointer_x, pointer_y;
// Simulation speed multiplier, taken from settings so the cloud can be slowed
// down or sped up; 1.0 is the old hard-coded behaviour.
static float particle_speed = 1.0f;
static lv_obj_t *particle_speed_label;

static void particle_draw(lv_event_t *event)
{
    if (!particles || !particle_stage) return;
    lv_layer_t *layer = lv_event_get_layer(event);
    lv_area_t stage;
    lv_obj_get_coords(particle_stage, &stage);

    for (unsigned i = 0; i < PARTICLE_COUNT; ++i) {
        const particle_t *p = &particles[i];
        float speed = sqrtf(p->vx * p->vx + p->vy * p->vy);
        float energy = speed / PARTICLE_MAX_SPEED;
        if (energy > 1.0f) energy = 1.0f;
        // Every particle owns a hue and only its brightness (and how far it
        // washes out towards white) follows the speed, so the cloud stays a
        // field of many colours instead of one blue-white mass.
        uint8_t value = (uint8_t)(168.0f + energy * 87.0f);
        uint8_t sat = (uint8_t)(250.0f - energy * 100.0f);

        lv_draw_rect_dsc_t dsc;
        lv_draw_rect_dsc_init(&dsc);
        dsc.radius = LV_RADIUS_CIRCLE;
        dsc.bg_opa = LV_OPA_COVER;
        dsc.bg_color = lv_color_hsv_to_rgb(p->hue, sat, value);
        int32_t cx = stage.x1 + (int32_t)p->x;
        int32_t cy = stage.y1 + (int32_t)p->y;
        int32_t half = energy > 0.55f ? 2 : 1;
        lv_area_t dot = {cx - half, cy - half, cx + half, cy + half};
        lv_draw_rect(layer, &dsc, &dot);
    }

    if (pointer_down) {
        lv_draw_rect_dsc_t halo;
        lv_draw_rect_dsc_init(&halo);
        halo.radius = LV_RADIUS_CIRCLE;
        halo.bg_color = lv_color_hex(0x8fb8ff);
        halo.bg_opa = 0x30;
        lv_area_t ring = {stage.x1 + pointer_x - 26, stage.y1 + pointer_y - 26,
                          stage.x1 + pointer_x + 26, stage.y1 + pointer_y + 26};
        lv_draw_rect(layer, &halo, &ring);
    }
}

static void particle_press(lv_event_t *event)
{
    (void)event;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t point;
    lv_indev_get_point(indev, &point);
    pointer_x = point.x;
    pointer_y = point.y;
    pointer_down = true;
}

static void particle_release(lv_event_t *event)
{
    (void)event;
    pointer_down = false;
}

static void particle_tick(lv_timer_t *timer)
{
    (void)timer;
    if (!particles || !particle_stage) return;
    // The page can be covered by another screen; skip the physics then so the
    // main loop keeps its budget for whatever is actually visible.
    if (lv_screen_active() != page) return;

    for (unsigned i = 0; i < PARTICLE_COUNT; ++i) {
        particle_t *p = &particles[i];
        if (pointer_down) {
            float dx = (float)pointer_x - p->x;
            float dy = (float)pointer_y - p->y;
            // Softening keeps the force finite when the finger sits on a particle.
            float d2 = dx * dx + dy * dy + 1400.0f;
            float inv = 1.0f / sqrtf(d2);
            float pull = 5200.0f / d2;
            p->vx += dx * inv * pull;
            p->vy += dy * inv * pull;
        }
        // A very weak pull to the middle keeps the cloud from drifting away.
        p->vx += (STAGE_W * 0.5f - p->x) * 0.000018f;
        p->vy += (STAGE_H * 0.5f - p->y) * 0.000018f;
        p->vx *= 0.985f;
        p->vy *= 0.985f;

        float speed = sqrtf(p->vx * p->vx + p->vy * p->vy);
        if (speed > PARTICLE_MAX_SPEED) {
            p->vx *= PARTICLE_MAX_SPEED / speed;
            p->vy *= PARTICLE_MAX_SPEED / speed;
        }
        p->x += p->vx * particle_speed;
        p->y += p->vy * particle_speed;
        if (p->x < 3) { p->x = 3; p->vx = -p->vx * 0.55f; }
        if (p->x > STAGE_W - 3) { p->x = STAGE_W - 3; p->vx = -p->vx * 0.55f; }
        if (p->y < 3) { p->y = 3; p->vy = -p->vy * 0.55f; }
        if (p->y > STAGE_H - 3) { p->y = STAGE_H - 3; p->vy = -p->vy * 0.55f; }
    }
    lv_obj_invalidate(particle_stage);
}

static void particle_speed_clicked(lv_event_t *event)
{
    (void)event;
    media_settings_cycle_particle_speed();
    particle_speed = (float)media_settings_particle_speed() / 100.0f;
    if (particle_speed_label)
        lv_label_set_text_fmt(particle_speed_label, "速度 %s", media_settings_particle_speed_name());
    ESP_LOGI(TAG, "particle speed %.2f", (double)particle_speed);
}

// Small pill in the top-right corner: the cloud's pace is a matter of taste, so
// it is a live switch instead of a trip to the settings page.
static void build_particle_speed_pill(void)
{
    lv_obj_t *pill = lv_button_create(page);
    lv_obj_remove_style_all(pill);
    lv_obj_set_pos(pill, 338, 16);
    lv_obj_set_size(pill, 126, 44);
    lv_obj_set_style_radius(pill, 22, 0);
    lv_obj_set_style_bg_color(pill, lv_color_hex(0x182332), 0);
    lv_obj_set_style_bg_opa(pill, 0xc8, 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_border_color(pill, lv_color_hex(LINE_COLOR), 0);
    lv_obj_set_style_bg_color(pill, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    lv_obj_add_event_cb(pill, particle_speed_clicked, LV_EVENT_CLICKED, NULL);

    particle_speed_label = lv_label_create(pill);
    lv_label_set_text_fmt(particle_speed_label, "速度 %s", media_settings_particle_speed_name());
    lv_obj_set_style_text_font(particle_speed_label, &ui_font_16, 0);
    lv_obj_set_style_text_color(particle_speed_label, lv_color_hex(TEXT_COLOR), 0);
    lv_obj_center(particle_speed_label);
    lv_obj_move_foreground(pill);
}

static void build_particles(void)
{
    particles = calloc(PARTICLE_COUNT, sizeof(particle_t));
    if (!particles) {
        ESP_LOGE(TAG, "particle allocation failed");
        lv_label_set_text(hint_label, "内存不足");
        return;
    }
    for (unsigned i = 0; i < PARTICLE_COUNT; ++i) {
        particles[i].x = (float)(20 + esp_random() % (STAGE_W - 40));
        particles[i].y = (float)(20 + esp_random() % (STAGE_H - 40));
        particles[i].vx = ((float)(esp_random() % 200) - 100.0f) * 0.02f;
        particles[i].vy = ((float)(esp_random() % 200) - 100.0f) * 0.02f;
        // Golden-angle stepping spreads the hues so neighbours never look
        // alike; the small jitter avoids a visible repeating pattern.
        particles[i].hue = (uint16_t)((i * 137u + esp_random() % 17u) % 360u);
    }

    particle_stage = lv_obj_create(page);
    lv_obj_remove_style_all(particle_stage);
    lv_obj_set_pos(particle_stage, 0, 0);
    lv_obj_set_size(particle_stage, STAGE_W, STAGE_H);
    lv_obj_set_style_bg_color(particle_stage, lv_color_hex(0x04060b), 0);
    lv_obj_set_style_bg_opa(particle_stage, LV_OPA_COVER, 0);
    lv_obj_remove_flag(particle_stage, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(particle_stage, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(particle_stage, particle_draw, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_event_cb(particle_stage, particle_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(particle_stage, particle_press, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(particle_stage, particle_release, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(particle_stage, particle_release, LV_EVENT_PRESS_LOST, NULL);

    raise_chrome();
    // Created last so the pill sits above the stage that paints the particles.
    particle_speed = (float)media_settings_particle_speed() / 100.0f;
    build_particle_speed_pill();
    tick = lv_timer_create(particle_tick, 40, NULL);
    pointer_down = false;
}

// --- scratch card -----------------------------------------------------------

// Radius of the finger eraser, in pixels.
#define SCRATCH_RADIUS 24
// Sampling distance between two erases, so a slow drag does not rewrite the
// same circle dozens of times per second.
#define SCRATCH_STEP 6
#define SCRATCH_PATH_LENGTH 512
// Longest side to ask the decoder for when loading the photo under the coating.
// It is drawn COVER across the 480 px panel, so the source has to be wider than
// the panel; 800 leaves room for a tall portrait.
#define SCRATCH_SOURCE_SIDE 800
// Share of the coating that counts as "revealed": at this point the rest of the
// coating is wiped in one go and the whole picture is shown.
#define SCRATCH_REVEAL_PERCENT 70

static const char *const SCRATCH_HINT = "手指刮开涂层，看看藏着什么";

static lv_obj_t *scratch_canvas;
static lv_obj_t *scratch_image;
static lv_obj_t *scratch_reload_btn;
static uint8_t *scratch_buf;
static uint32_t scratch_stride;
static int scratch_w, scratch_h;
static media_image_t scratch_photo;
static char scratch_last_path[SCRATCH_PATH_LENGTH];
// Progress is measured on the summed alpha of the coating, not on a count of
// fully cleared pixels: a pixel that first gets the soft edge of a stroke only
// reaches alpha 0 later, and counting it as "already done" made the percentage
// stop around half way no matter how long the user kept scratching.
static uint32_t scratch_alpha_left;
static uint32_t scratch_alpha_total;
static unsigned scratch_shown_percent;
static bool scratch_revealed;
static int scratch_last_x, scratch_last_y;
static bool scratch_has_last;

// Copy the nth photo path out of the media index. The index gets reshuffled by
// rescans, so the caller keeps its own copy instead of a borrowed pointer.
static bool scratch_photo_at(unsigned nth, char *out, size_t size)
{
    int kind = 0;
    for (unsigned i = 0, seen = 0;; ++i) {
        const char *path = media_ui_indexed_path(i, &kind);
        if (!path) return false;
        if (kind != MEDIA_PHOTO) continue;
        if (seen++ != nth) continue;
        snprintf(out, size, "%s", path);
        return true;
    }
}

// Pick a random photo from the gallery. A fixed picture would make the toy
// pointless: every round should hide something new.
static bool scratch_load_bottom(void)
{
    char chosen[SCRATCH_PATH_LENGTH] = {0};
    unsigned photos = media_ui_count(MEDIA_PHOTO);
    unsigned pick = 0;
    if (photos) {
        pick = (unsigned)esp_random() % photos;
        if (!scratch_photo_at(pick, chosen, sizeof(chosen))) {
            ESP_LOGW(TAG, "scratch index mismatch photos=%u", photos);
            chosen[0] = '\0';
        }
        // Do not hand out the same picture twice in a row. A single-photo card
        // has nothing to alternate with, so the check is skipped there.
        if (photos > 1 && chosen[0] && !strcmp(chosen, scratch_last_path) &&
            scratch_photo_at((pick + 1u) % photos, chosen, sizeof(chosen)))
            pick = (pick + 1u) % photos;
        // The bottom photo is drawn with LV_IMAGE_ALIGN_COVER, so it needs a
        // decode at least 480 px wide - the fitted decode is that size on its
        // *longest* side, which for a portrait leaves the width well short.
        if (chosen[0] && media_image_load_detail(chosen, &scratch_photo, SCRATCH_SOURCE_SIDE) == ESP_OK) {
            snprintf(scratch_last_path, sizeof(scratch_last_path), "%s", chosen);
            ESP_LOGI(TAG, "scratch bottom=%s (%u/%u)", chosen, pick + 1, photos);
            return true;
        }
        ESP_LOGW(TAG, "scratch pick failed, scanning in order");
    }
    // Last resort: the first photo that actually decodes, so one corrupt file
    // cannot leave the card blank.
    int kind = 0;
    for (unsigned i = 0;; ++i) {
        const char *path = media_ui_indexed_path(i, &kind);
        if (!path) break;
        if (kind != MEDIA_PHOTO) continue;
        if (chosen[0] && !strcmp(path, chosen)) continue;
        if (media_image_load_detail(path, &scratch_photo, SCRATCH_SOURCE_SIDE) == ESP_OK) {
            snprintf(scratch_last_path, sizeof(scratch_last_path), "%s", path);
            ESP_LOGI(TAG, "scratch bottom=%s (fallback)", path);
            return true;
        }
    }
    ESP_LOGW(TAG, "scratch has no photo, plain background");
    return false;
}

// Put the chosen photo under the coating. Returns false when nothing loaded.
static bool scratch_show_bottom(void)
{
    if (!scratch_load_bottom()) return false;
    scratch_image = lv_image_create(page);
    lv_image_set_src(scratch_image, &scratch_photo.descriptor);
    lv_obj_set_pos(scratch_image, 0, 0);
    lv_obj_set_size(scratch_image, scratch_w, scratch_h);
    lv_image_set_inner_align(scratch_image, LV_IMAGE_ALIGN_COVER);
    // The coating canvas has to stay on top. A new round creates this image
    // after the canvas already exists, so push it to the back of the page.
    lv_obj_move_background(scratch_image);
    return true;
}

static void scratch_at(int cx, int cy)
{
    if (!scratch_buf || scratch_w <= 0 || scratch_h <= 0) return;
    if (scratch_revealed) return;
    if (cx < 0 || cy < 0 || cx >= scratch_w || cy >= scratch_h) return;
    if (scratch_has_last) {
        int dx = cx - scratch_last_x;
        int dy = cy - scratch_last_y;
        if (dx * dx + dy * dy < SCRATCH_STEP * SCRATCH_STEP) return;
    }
    scratch_last_x = cx;
    scratch_last_y = cy;
    scratch_has_last = true;

    int x1 = cx - SCRATCH_RADIUS, x2 = cx + SCRATCH_RADIUS;
    int y1 = cy - SCRATCH_RADIUS, y2 = cy + SCRATCH_RADIUS;
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 > scratch_w - 1) x2 = scratch_w - 1;
    if (y2 > scratch_h - 1) y2 = scratch_h - 1;

    const int limit = SCRATCH_RADIUS * SCRATCH_RADIUS;
    // Soft outer edge: the last few pixels fade instead of cutting a hard ring.
    const int feather = SCRATCH_RADIUS - 6;
    const int soft_limit = feather * feather;
    uint32_t removed = 0;
    for (int y = y1; y <= y2; ++y) {
        uint8_t *row = scratch_buf + (size_t)y * scratch_stride;
        int dy = y - cy;
        for (int x = x1; x <= x2; ++x) {
            int dx = x - cx;
            int d2 = dx * dx + dy * dy;
            if (d2 > limit) continue;
            uint8_t *px = row + (size_t)x * 4;
            uint8_t target = 0;
            if (d2 > soft_limit)
                target = (uint8_t)((limit - d2) * 255 / (limit - soft_limit));
            if (px[3] > target) {
                removed += (uint32_t)(px[3] - target);
                px[3] = target;
            }
        }
    }
    if (!removed) return;
    scratch_alpha_left = removed > scratch_alpha_left ? 0 : scratch_alpha_left - removed;
    if (!scratch_alpha_total) return;

    lv_area_t area = {.x1 = x1, .y1 = y1, .x2 = x2, .y2 = y2};
    lv_obj_invalidate_area(scratch_canvas, &area);

    uint32_t lifted = scratch_alpha_total - scratch_alpha_left;
    unsigned percent = (unsigned)((uint64_t)lifted * 100u / scratch_alpha_total);
    if (percent > 100) percent = 100;
    if (percent / 5 != scratch_shown_percent / 5) {
        scratch_shown_percent = percent;
        lv_label_set_text_fmt(hint_label, "已揭开 %u%% · 继续刮", percent);
        if (!(percent % 10)) ESP_LOGI(TAG, "scratch progress %u%%", percent);
    }
    if (percent >= SCRATCH_REVEAL_PERCENT) {
        // Reaching the threshold finishes the card: wipe whatever is left in one
        // pass so the whole picture is visible at 70 percent.
        scratch_revealed = true;
        for (int y = 0; y < scratch_h; ++y) {
            uint8_t *row = scratch_buf + (size_t)y * scratch_stride;
            for (int x = 0; x < scratch_w; ++x) row[(size_t)x * 4 + 3] = 0;
        }
        scratch_alpha_left = 0;
        lv_obj_invalidate(scratch_canvas);
        lv_label_set_text_fmt(hint_label, "揭开 %u%% · 点右上换一张", percent);
        if (scratch_reload_btn)
            lv_obj_remove_flag(scratch_reload_btn, LV_OBJ_FLAG_HIDDEN);
        ESP_LOGI(TAG, "scratch revealed at %u%%", percent);
    }
}

static void scratch_press(lv_event_t *event)
{
    (void)event;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t point;
    lv_indev_get_point(indev, &point);
    scratch_at(point.x, point.y);
}

static void scratch_release(lv_event_t *event)
{
    (void)event;
    scratch_has_last = false;
}

static void scratch_paint_coating(void)
{
    // Diagonal stripes instead of a flat fill read as a real scratch layer and
    // cost one linear pass at open time.
    for (int y = 0; y < scratch_h; ++y) {
        uint8_t *row = scratch_buf + (size_t)y * scratch_stride;
        for (int x = 0; x < scratch_w; ++x) {
            uint8_t *px = row + (size_t)x * 4;
            // ARGB8888 is stored B,G,R,A on this target. Keep blue highest so
            // the coating reads as cool grey next to the dark blue UI.
            uint8_t base = (((x + y) / 22) & 1) ? 0x40 : 0x2e;
            px[0] = (uint8_t)(base + 12);
            px[1] = (uint8_t)(base + 4);
            px[2] = base;
            px[3] = 0xff;
        }
    }
    scratch_alpha_total = (uint32_t)scratch_w * (uint32_t)scratch_h * 255u;
    scratch_alpha_left = scratch_alpha_total;
}

static void scratch_new_round(void);
static void scratch_reload_clicked(lv_event_t *event);

static void build_scratch(void)
{
    scratch_w = STAGE_W;
    scratch_h = STAGE_H;

    if (!scratch_show_bottom()) {
        lv_obj_t *fallback = lv_obj_create(page);
        lv_obj_remove_style_all(fallback);
        lv_obj_set_pos(fallback, 0, 0);
        lv_obj_set_size(fallback, scratch_w, scratch_h);
        lv_obj_set_style_bg_color(fallback, lv_color_hex(0x152238), 0);
        lv_obj_set_style_bg_opa(fallback, LV_OPA_COVER, 0);
        lv_obj_t *note = lv_label_create(fallback);
        lv_label_set_text(note, "相册里还没有照片\n刮开也看不到东西");
        lv_obj_set_style_text_font(note, &ui_font_16, 0);
        lv_obj_set_style_text_color(note, lv_color_hex(MUTED_COLOR), 0);
        lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(note);
    }

    scratch_stride = lv_draw_buf_width_to_stride(scratch_w, LV_COLOR_FORMAT_ARGB8888);
    size_t bytes = (size_t)scratch_stride * scratch_h;
    scratch_buf = heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_SPIRAM);
    if (!scratch_buf) {
        ESP_LOGE(TAG, "scratch buffer allocation failed (%u bytes)", (unsigned)bytes);
        lv_label_set_text(hint_label, "内存不足，无法刮图");
        raise_chrome();
        return;
    }
    scratch_paint_coating();

    scratch_canvas = lv_canvas_create(page);
    lv_canvas_set_buffer(scratch_canvas, scratch_buf, scratch_w, scratch_h,
                         LV_COLOR_FORMAT_ARGB8888);
    lv_obj_set_pos(scratch_canvas, 0, 0);
    lv_obj_set_style_bg_opa(scratch_canvas, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(scratch_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scratch_canvas, scratch_press, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(scratch_canvas, scratch_press, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(scratch_canvas, scratch_release, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(scratch_canvas, scratch_release, LV_EVENT_PRESS_LOST, NULL);

    // Reroll sits in the opposite corner, translucent like the back button.
    scratch_reload_btn = lv_button_create(page);
    lv_obj_remove_style_all(scratch_reload_btn);
    lv_obj_set_pos(scratch_reload_btn, SCREEN_W - 16 - 96, 16);
    lv_obj_set_size(scratch_reload_btn, 96, 46);
    lv_obj_set_style_radius(scratch_reload_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(scratch_reload_btn, lv_color_hex(0x0b1220), 0);
    lv_obj_set_style_bg_opa(scratch_reload_btn, 0xb4, 0);
    lv_obj_set_style_bg_color(scratch_reload_btn, lv_color_hex(0x25374d), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(scratch_reload_btn, 0xe0, LV_STATE_PRESSED);
    // Hidden until something is revealed, so the card itself stays the focus.
    lv_obj_add_flag(scratch_reload_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(scratch_reload_btn, scratch_reload_clicked, LV_EVENT_CLICKED, NULL);
    lv_obj_t *reload_text = lv_label_create(scratch_reload_btn);
    lv_label_set_text(reload_text, "换一张");
    lv_obj_set_style_text_font(reload_text, &ui_font_16, 0);
    lv_obj_set_style_text_color(reload_text, lv_color_hex(TEXT_COLOR), 0);
    lv_obj_center(reload_text);

    scratch_shown_percent = 0;
    scratch_revealed = false;
    scratch_has_last = false;
    raise_chrome();
}

static void scratch_reload_clicked(lv_event_t *event)
{
    (void)event;
    scratch_new_round();
}

static void scratch_new_round(void)
{
    if (!page || mode != MODE_SCRATCH) return;
    if (scratch_image) {
        lv_obj_delete(scratch_image);
        scratch_image = NULL;
    }
    media_image_free(&scratch_photo);
    scratch_show_bottom();
    if (scratch_buf) {
        scratch_paint_coating();
        lv_obj_invalidate(scratch_canvas);
    }
    scratch_shown_percent = 0;
    scratch_revealed = false;
    scratch_has_last = false;
    if (scratch_reload_btn)
        lv_obj_add_flag(scratch_reload_btn, LV_OBJ_FLAG_HIDDEN);
    if (hint_label) lv_label_set_text(hint_label, SCRATCH_HINT);
    raise_chrome();
    ESP_LOGI(TAG, "scratch new round psram_free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

// --- lifecycle --------------------------------------------------------------

bool toy_ui_active(void)
{
    return page != NULL;
}

void toy_ui_close(void)
{
    if (!page) return;
    int closing = mode;
    if (tick) {
        lv_timer_delete(tick);
        tick = NULL;
    }
    lv_obj_t *old = page;
    page = NULL;
    mode = MODE_NONE;
    hint_label = NULL;
    back_button = NULL;
    pointer_down = false;

    ui_nav_pop(old);
    lv_obj_delete(old);

    if (closing == MODE_PARTICLES) {
        free(particles);
        particles = NULL;
        particle_stage = NULL;
        particle_speed_label = NULL;
    } else if (closing == MODE_SCRATCH) {
        scratch_canvas = NULL;
        scratch_image = NULL;
        scratch_reload_btn = NULL;
        media_image_free(&scratch_photo);
        if (scratch_buf) {
            heap_caps_free(scratch_buf);
            scratch_buf = NULL;
        }
        scratch_w = scratch_h = 0;
        scratch_alpha_total = scratch_alpha_left = 0;
    }
    ESP_LOGI(TAG, "closed mode=%d psram_free=%u", closing,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

void toy_ui_open_particles(void)
{
    if (page) toy_ui_close();
    mode = MODE_PARTICLES;
    ui_nav_push();
    make_page("按住屏幕，粒子会追着手指 · 右上角可调速");
    build_particles();
    lv_screen_load(page);
    ESP_LOGI(TAG, "particles opened count=%d speed=%d%%", PARTICLE_COUNT,
             media_settings_particle_speed());
}

void toy_ui_open_scratch(void)
{
    if (page) toy_ui_close();
    mode = MODE_SCRATCH;
    ui_nav_push();
    make_page(SCRATCH_HINT);
    build_scratch();
    lv_screen_load(page);
    ESP_LOGI(TAG, "scratch opened size=%dx%d", scratch_w, scratch_h);
}
