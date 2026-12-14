#include "wallpaper.h"
#include <stdint.h>
#include "esp_log.h"
#include "media_image.h"
#include "media_settings.h"

static const char *TAG = "wallpaper";

enum {
    SCREEN_SIDE = 480,
    // A black wash between the picture and the widgets. Without it the 12 px
    // labels disappear over a bright sky; too much of it and the wallpaper is
    // pointless. The home cards are translucent glass on top of this, so the
    // wash carries most of the contrast work: 44% is where a white sky still
    // shows as a picture and the small grey captions stay readable.
    SHADE_OPA = 112,
};

static media_image_t image;
static lv_draw_buf_t *backdrop_cache;
static lv_obj_t *backdrop;
static lv_obj_t *picture;
static lv_obj_t *shade;
static bool loaded;

// Position and scale are recomputed from the decoded size every time instead of
// being cached: a new picture can have a different aspect ratio, and cover
// cropping depends on the smaller side.
static void paint(void)
{
    if (!picture || !shade) return;
    int32_t w = image.descriptor.header.w;
    int32_t h = image.descriptor.header.h;
    if (!loaded || w <= 0 || h <= 0) {
        lv_obj_add_flag(picture, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(shade, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    // Cover, not fit: grow the smaller side to the panel so there are no bars.
    // The decode already caps the long side at 480, so the worst blow-up is
    // 480/270 on a 16:9 picture.
    int32_t side = w < h ? w : h;
    int32_t scale = (SCREEN_SIDE * 256 + side - 1) / side;
    lv_image_set_src(picture, &image.descriptor);
    lv_obj_set_size(picture, w, h);
    lv_obj_set_pos(picture, (SCREEN_SIDE - w) / 2, (SCREEN_SIDE - h) / 2);
    lv_image_set_scale(picture, (uint32_t)scale);
    lv_obj_remove_flag(picture, LV_OBJ_FLAG_HIDDEN);
    // The shade was created after the picture, so it already sits above it and
    // below every widget the home screen adds later. Nothing to reorder.
    lv_obj_remove_flag(shade, LV_OBJ_FLAG_HIDDEN);
}

// Bake cover scaling and the dark wash once per wallpaper change. Scrolling
// transparent settings rows then copies RGB565 pixels instead of transforming
// the source image and blending a full-screen shade on every refresh.
static void cache_backdrop(void)
{
    if (!backdrop || !loaded) return;
    lv_draw_buf_t *cache = lv_snapshot_take(backdrop, LV_COLOR_FORMAT_RGB565);
    if (!cache) {
        ESP_LOGW(TAG, "wallpaper cache unavailable; using live background");
        return;
    }
    lv_image_set_src(picture, NULL);
    lv_image_cache_drop(&image.descriptor);
    media_image_free(&image);
    backdrop_cache = cache;
    lv_image_set_src(picture, cache);
    lv_image_set_scale(picture, LV_SCALE_NONE);
    lv_obj_set_pos(picture, 0, 0);
    lv_obj_set_size(picture, SCREEN_SIDE, SCREEN_SIDE);
    lv_obj_add_flag(shade, LV_OBJ_FLAG_HIDDEN);
    ESP_LOGI(TAG, "wallpaper cached (%u bytes)", (unsigned)cache->data_size);
}

bool wallpaper_reload(void)
{
    const char *path = media_settings_wallpaper();
    // Drop the source before freeing: the descriptor the image object holds
    // points straight into that buffer.
    if (picture) lv_image_set_src(picture, NULL);
    if (backdrop_cache) {
        lv_image_cache_drop(backdrop_cache);
        lv_draw_buf_destroy(backdrop_cache);
        backdrop_cache = NULL;
    }
    if (loaded) media_image_free(&image);
    loaded = false;

    if (!path || !path[0]) {
        paint();
        return false;
    }
    esp_err_t err = media_image_load(path, &image);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "cannot decode %s: %s", path, esp_err_to_name(err));
        media_image_free(&image);
        paint();
        return false;
    }
    loaded = true;
    ESP_LOGI(TAG, "wallpaper %s (%ux%u)", path, (unsigned)image.descriptor.header.w,
             (unsigned)image.descriptor.header.h);
    paint();
    cache_backdrop();
    return true;
}

void wallpaper_attach(lv_obj_t *parent)
{
    if (picture || !parent) return;

    backdrop = lv_obj_create(parent);
    lv_obj_remove_style_all(backdrop);
    lv_obj_set_size(backdrop, SCREEN_SIDE, SCREEN_SIDE);
    lv_obj_set_style_bg_color(backdrop, lv_color_hex(0x0b111a), 0);
    lv_obj_set_style_bg_opa(backdrop, LV_OPA_COVER, 0);
    lv_obj_remove_flag(backdrop, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    picture = lv_image_create(backdrop);
    lv_obj_remove_style_all(picture);
    lv_obj_remove_flag(picture, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(picture, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(picture, LV_OBJ_FLAG_HIDDEN);

    shade = lv_obj_create(backdrop);
    lv_obj_remove_style_all(shade);
    lv_obj_set_pos(shade, 0, 0);
    lv_obj_set_size(shade, SCREEN_SIDE, SCREEN_SIDE);
    lv_obj_set_style_bg_color(shade, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(shade, SHADE_OPA, 0);
    lv_obj_remove_flag(shade, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(shade, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(shade, LV_OBJ_FLAG_HIDDEN);

    wallpaper_reload();
}

bool wallpaper_loaded(void) { return loaded; }
const char *wallpaper_source(void) { return media_settings_wallpaper(); }
