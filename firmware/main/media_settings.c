#include "media_settings.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static atomic_int volume=70, brightness=45;
static music_mode_t music_mode = MUSIC_RANDOM;
static const int photo_intervals[] = {5, 10, 30, 60};
static unsigned photo_interval_index;
static bool photo_sequential;
static video_mode_t video_mode = VIDEO_SEQ;
static photo_effect_t photo_effect = PHOTO_EFFECT_FADE;
// Gravity well speed presets, in percent of the base simulation step.
static const int particle_speeds[] = {60, 100, 160, 240};
static unsigned particle_speed_index = 2;

static const int idle_minutes[] = {0, 5, 10, 30, 60};
static unsigned idle_index;
static const int screen_minutes[] = {0, 1, 3, 5, 10};
static unsigned screen_index;
// Sleep timer stays out of NVS on purpose - see the header comment.
static const int sleep_minutes[] = {0, 15, 30, 60, 90};
static unsigned sleep_index;
static unsigned sleep_generation;
static bool night_mode;
// Fixed city table keeps the weather page usable without a text keyboard. The
// list is long enough to cover most users, so settings shows it as a picker
// instead of the old one-city-at-a-time cycle.
static const weather_city_t cities[] = {
    {"北京", 39.90f, 116.40f, "101010100"}, {"上海", 31.23f, 121.47f, "101020100"}, {"广州", 23.13f, 113.26f, "101280101"},
    {"深圳", 22.55f, 114.06f, "101280601"}, {"杭州", 30.27f, 120.16f, "101210101"}, {"成都", 30.67f, 104.07f, "101270101"},
    {"武汉", 30.59f, 114.31f, "101200101"}, {"西安", 34.34f, 108.94f, "101110101"}, {"南京", 32.06f, 118.80f, "101190101"},
    {"重庆", 29.56f, 106.55f, "101040100"}, {"天津", 39.08f, 117.20f, "101030100"}, {"苏州", 31.30f, 120.62f, "101190401"},
    {"石家庄", 38.04f, 114.51f, "101090101"}, {"太原", 37.87f, 112.55f, "101100101"}, {"呼和浩特", 40.84f, 111.75f, "101080101"},
    {"沈阳", 41.81f, 123.43f, "101070101"}, {"大连", 38.91f, 121.61f, "101070201"}, {"长春", 43.82f, 125.32f, "101060101"},
    {"哈尔滨", 45.80f, 126.53f, "101050101"}, {"无锡", 31.49f, 120.31f, "101190201"}, {"常州", 31.81f, 119.97f, "101191101"},
    {"南通", 31.98f, 120.89f, "101190501"}, {"徐州", 34.26f, 117.19f, "101190801"}, {"扬州", 32.39f, 119.41f, "101190601"},
    {"宁波", 29.87f, 121.55f, "101210401"}, {"温州", 28.00f, 120.70f, "101210701"}, {"嘉兴", 30.75f, 120.76f, "101210301"},
    {"绍兴", 30.00f, 120.58f, "101210501"}, {"金华", 29.08f, 119.65f, "101210901"}, {"台州", 28.66f, 121.42f, "101210601"},
    {"合肥", 31.82f, 117.23f, "101220101"}, {"芜湖", 31.35f, 118.43f, "101220301"}, {"福州", 26.07f, 119.30f, "101230101"},
    {"厦门", 24.48f, 118.09f, "101230201"}, {"泉州", 24.87f, 118.68f, "101230501"}, {"南昌", 28.68f, 115.86f, "101240101"},
    {"赣州", 25.83f, 114.93f, "101240701"}, {"济南", 36.65f, 117.12f, "101120101"}, {"青岛", 36.07f, 120.38f, "101120201"},
    {"烟台", 37.46f, 121.45f, "101120501"}, {"潍坊", 36.71f, 119.16f, "101120601"}, {"临沂", 35.10f, 118.36f, "101120901"},
    {"郑州", 34.75f, 113.63f, "101180101"}, {"洛阳", 34.62f, 112.45f, "101180901"}, {"开封", 34.80f, 114.31f, "101180801"},
    {"南阳", 32.99f, 112.53f, "101180701"}, {"宜昌", 30.69f, 111.29f, "101200901"}, {"襄阳", 32.01f, 112.12f, "101200201"},
    {"长沙", 28.23f, 112.94f, "101250101"}, {"株洲", 27.83f, 113.13f, "101250301"}, {"岳阳", 29.36f, 113.13f, "101251001"},
    {"珠海", 22.27f, 113.58f, "101280701"}, {"佛山", 23.02f, 113.12f, "101280801"}, {"东莞", 23.02f, 113.75f, "101281601"},
    {"中山", 22.52f, 113.39f, "101281701"}, {"惠州", 23.11f, 114.42f, "101280301"}, {"汕头", 23.35f, 116.68f, "101280501"},
    {"南宁", 22.82f, 108.37f, "101300101"}, {"桂林", 25.28f, 110.29f, "101300501"}, {"柳州", 24.33f, 109.42f, "101300301"},
    {"海口", 20.04f, 110.32f, "101310101"}, {"三亚", 18.25f, 109.51f, "101310201"}, {"绵阳", 31.47f, 104.68f, "101270401"},
    {"宜宾", 28.77f, 104.63f, "101271101"}, {"贵阳", 26.65f, 106.63f, "101260101"}, {"遵义", 27.73f, 106.93f, "101260201"},
    {"昆明", 25.04f, 102.72f, "101290101"}, {"大理", 25.61f, 100.27f, "101290201"}, {"丽江", 26.86f, 100.23f, "101291401"},
    {"拉萨", 29.65f, 91.14f, "101140101"}, {"咸阳", 34.33f, 108.71f, "101110201"}, {"宝鸡", 34.36f, 107.14f, "101110901"},
    {"兰州", 36.06f, 103.83f, "101160101"}, {"西宁", 36.62f, 101.78f, "101150101"}, {"银川", 38.49f, 106.23f, "101170101"},
    {"乌鲁木齐", 43.83f, 87.62f, "101130101"}, {"唐山", 39.63f, 118.18f, "101090501"}, {"保定", 38.87f, 115.46f, "101090201"},
    {"廊坊", 39.54f, 116.68f, "101090601"}, {"秦皇岛", 39.94f, 119.60f, "101091101"}, {"邯郸", 36.63f, 114.54f, "101091001"},
    {"大同", 40.08f, 113.30f, "101100201"}, {"包头", 40.66f, 109.84f, "101080201"}, {"吉林", 43.84f, 126.55f, "101060201"},
    {"鞍山", 41.11f, 122.99f, "101070301"}, {"大庆", 46.59f, 125.10f, "101050901"}, {"齐齐哈尔", 47.35f, 123.92f, "101050201"},
};
static unsigned city_index;
static nvs_handle_t settings;
static bool available;
// Paths are copied instead of read on demand: the media index is rebuilt on a
// rescan, so a stored pointer into it would dangle.
#define ANIM_PATH_MAX 256
static char boot_anim[ANIM_PATH_MAX];
static char shutdown_anim[ANIM_PATH_MAX];
static char wallpaper_path[ANIM_PATH_MAX];
static bool boot_anim_on, shutdown_anim_on;
// Folder the photo / video / music pages are limited to. Empty means the whole
// card. Stored as a path ("/sdcard/pictures/trip") so a renamed folder simply
// stops matching instead of pointing at whatever took its index.
static bool folder_only;

void media_settings_init(void)
{
    esp_err_t err=nvs_flash_init();
    if(err!=ESP_OK || nvs_open("media",NVS_READWRITE,&settings)!=ESP_OK) {
        ESP_LOGW("settings","Persistent settings unavailable; existing storage is preserved");
        return;
    }
    available=true;
    int32_t value;
    if(nvs_get_i32(settings,"volume",&value)==ESP_OK && value>=0 && value<=100) atomic_store(&volume,value);
    if(nvs_get_i32(settings,"brightness",&value)==ESP_OK && value>=10 && value<=100) atomic_store(&brightness,value);
    if(nvs_get_i32(settings,"music_mode",&value)==ESP_OK && value>=0 && value<MUSIC_MODE_COUNT) music_mode=value;
    if (nvs_get_i32(settings, "photo_seconds", &value) == ESP_OK) {
        for (unsigned i = 0; i < sizeof(photo_intervals) / sizeof(photo_intervals[0]); ++i) {
            if (value == photo_intervals[i]) photo_interval_index = i;
        }
    }
    if (nvs_get_i32(settings, "photo_order", &value) == ESP_OK) photo_sequential = value == 1;
    // Earlier builds stored a boolean here; 0/1 map onto the first two modes.
    if (nvs_get_i32(settings, "video_order", &value) == ESP_OK && value >= 0 && value < VIDEO_MODE_COUNT)
        video_mode = (video_mode_t)value;
    if (nvs_get_i32(settings, "photo_effect", &value) == ESP_OK &&
        value >= 0 && value < PHOTO_EFFECT_COUNT)
        photo_effect = (photo_effect_t)value;
    if (nvs_get_i32(settings, "particle_speed", &value) == ESP_OK) {
        for (unsigned i = 0; i < sizeof(particle_speeds) / sizeof(particle_speeds[0]); ++i)
            if (value == particle_speeds[i]) particle_speed_index = i;
    }
    if (nvs_get_i32(settings, "idle_minutes", &value) == ESP_OK) {
        for (unsigned i = 0; i < sizeof(idle_minutes) / sizeof(idle_minutes[0]); ++i)
            if (value == idle_minutes[i]) idle_index = i;
    }
    if (nvs_get_i32(settings, "screen_minutes", &value) == ESP_OK) {
        for (unsigned i = 0; i < sizeof(screen_minutes) / sizeof(screen_minutes[0]); ++i)
            if (value == screen_minutes[i]) screen_index = i;
    }
    if (nvs_get_i32(settings, "weather_city", &value) == ESP_OK &&
        value >= 0 && (unsigned)value < sizeof(cities) / sizeof(cities[0])) city_index = value;
    if (nvs_get_i32(settings, "night_mode", &value) == ESP_OK) night_mode = value == 1;
    // An over-long stored string leaves the buffer untouched and returns
    // ESP_ERR_NVS_INVALID_LENGTH, hence the explicit reset to "disabled".
    boot_anim[0] = 0;
    shutdown_anim[0] = 0;
    size_t length = sizeof(boot_anim);
    if (nvs_get_str(settings, "boot_anim", boot_anim, &length) != ESP_OK) boot_anim[0] = 0;
    length = sizeof(shutdown_anim);
    if (nvs_get_str(settings, "shut_anim", shutdown_anim, &length) != ESP_OK) shutdown_anim[0] = 0;
    wallpaper_path[0] = 0;
    length = sizeof(wallpaper_path);
    if (nvs_get_str(settings, "wallpaper", wallpaper_path, &length) != ESP_OK) wallpaper_path[0] = 0;
    if (nvs_get_i32(settings, "boot_on", &value) == ESP_OK) boot_anim_on = value == 1;
    if (nvs_get_i32(settings, "shut_on", &value) == ESP_OK) shutdown_anim_on = value == 1;
    if (nvs_get_i32(settings, "folder_only", &value) == ESP_OK) folder_only = value == 1;
    ESP_LOGI("settings", "animations boot=%s/%d shutdown=%s/%d range=%s",
             boot_anim[0] ? boot_anim : "(none)", boot_anim_on,
             shutdown_anim[0] ? shutdown_anim : "(none)", shutdown_anim_on,
             folder_only ? "(one folder)" : "(all folders)");
}
int media_settings_volume(void) { return atomic_load(&volume); }
int media_settings_brightness(void) { return atomic_load(&brightness); }
static void save(const char *key,int value)
{
    if(!available) return;
    esp_err_t err=nvs_set_i32(settings,key,value);
    if(err==ESP_OK) err=nvs_commit(settings);
    if(err!=ESP_OK) ESP_LOGW("settings","Save failed: %s",esp_err_to_name(err));
}
void media_settings_set_volume(int value)
{
    if(value<0) value=0;
    if(value>100) value=100;
    if(atomic_exchange(&volume,value)!=value) save("volume",value);
}
void media_settings_set_brightness(int value)
{
    if(value<10) value=10;
    if(value>100) value=100;
    if(atomic_exchange(&brightness,value)!=value) save("brightness",value);
}

music_mode_t media_settings_music_mode(void) { return music_mode; }

void media_settings_set_music_mode(music_mode_t mode)
{
    if (mode >= MUSIC_MODE_COUNT || mode == music_mode) return;
    music_mode = mode;
    save("music_mode", mode);
}

int media_settings_photo_interval(void) { return photo_intervals[photo_interval_index]; }

void media_settings_cycle_photo_interval(void)
{
    photo_interval_index = (photo_interval_index + 1) % (sizeof(photo_intervals) / sizeof(photo_intervals[0]));
    save("photo_seconds", media_settings_photo_interval());
}

bool media_settings_photo_sequential(void) { return photo_sequential; }

void media_settings_set_photo_sequential(bool sequential)
{
    if (photo_sequential == sequential) return;
    photo_sequential = sequential;
    save("photo_order", sequential);
}

video_mode_t media_settings_video_mode(void) { return video_mode; }

void media_settings_cycle_video_mode(void)
{
    video_mode = (video_mode_t)((video_mode + 1) % VIDEO_MODE_COUNT);
    save("video_order", video_mode);
}

photo_effect_t media_settings_photo_effect(void) { return photo_effect; }

void media_settings_cycle_photo_effect(void)
{
    photo_effect = (photo_effect_t)((photo_effect + 1) % PHOTO_EFFECT_COUNT);
    save("photo_effect", photo_effect);
    ESP_LOGI("settings", "photo effect -> %s", media_settings_photo_effect_name());
}

const char *media_settings_photo_effect_name(void)
{
    switch (photo_effect) {
    case PHOTO_EFFECT_CUT: return "无";
    case PHOTO_EFFECT_FADE: return "淡化";
    case PHOTO_EFFECT_SLIDE: return "滑动";
    default: return "淡化";
    }
}

// The old build felt sluggish at 1.0, so the default sits in the middle at 1.6.
int media_settings_particle_speed(void) { return particle_speeds[particle_speed_index]; }
void media_settings_cycle_particle_speed(void)
{
    particle_speed_index = (particle_speed_index + 1) % (sizeof(particle_speeds) / sizeof(particle_speeds[0]));
    save("particle_speed", particle_speeds[particle_speed_index]);
    ESP_LOGI("settings", "particle speed -> %d%%", media_settings_particle_speed());
}

const char *media_settings_particle_speed_name(void)
{
    switch (particle_speeds[particle_speed_index]) {
    case 60: return "×0.6";
    case 100: return "×1.0";
    case 240: return "×2.4";
    default: return "×1.6";
    }
}

int media_settings_idle_minutes(void) { return idle_minutes[idle_index]; }

void media_settings_cycle_idle_minutes(void)
{
    idle_index = (idle_index + 1) % (sizeof(idle_minutes) / sizeof(idle_minutes[0]));
    save("idle_minutes", media_settings_idle_minutes());
}

int media_settings_screen_minutes(void) { return screen_minutes[screen_index]; }

void media_settings_cycle_screen_minutes(void)
{
    screen_index = (screen_index + 1) % (sizeof(screen_minutes) / sizeof(screen_minutes[0]));
    save("screen_minutes", media_settings_screen_minutes());
}

int media_settings_sleep_minutes(void) { return sleep_minutes[sleep_index]; }

void media_settings_cycle_sleep_minutes(void)
{
    sleep_index = (sleep_index + 1) % (sizeof(sleep_minutes) / sizeof(sleep_minutes[0]));
    // The generation lets the main loop re-arm even when the text is unchanged
    // (cycling all the way round back to the same number).
    ++sleep_generation;
}

void media_settings_clear_sleep(void)
{
    sleep_index = 0;
    ++sleep_generation;
}

unsigned media_settings_sleep_generation(void) { return sleep_generation; }

bool media_settings_night_mode(void) { return night_mode; }

void media_settings_set_night_mode(bool enabled)
{
    if (night_mode == enabled) return;
    night_mode = enabled;
    save("night_mode", enabled ? 1 : 0);
}

const weather_city_t *media_settings_city(void) { return &cities[city_index]; }

bool media_settings_city_coordinates(const char *code, float *latitude, float *longitude)
{
    for (unsigned i = 0; code && i < sizeof(cities) / sizeof(cities[0]); ++i) {
        if (strcmp(code, cities[i].code) == 0) {
            *latitude = cities[i].latitude;
            *longitude = cities[i].longitude;
            return true;
        }
    }
    return false;
}

int media_settings_city_index(void) { return (int)city_index; }

int media_settings_city_count(void) { return (int)(sizeof(cities) / sizeof(cities[0])); }

const char *media_settings_city_name(int index)
{
    if (index < 0 || (unsigned)index >= sizeof(cities) / sizeof(cities[0])) return "";
    return cities[index].name;
}

void media_settings_set_city_index(int index)
{
    if (index < 0 || (unsigned)index >= sizeof(cities) / sizeof(cities[0]) ||
        (unsigned)index == city_index)
        return;
    city_index = (unsigned)index;
    save("weather_city", city_index);
}

void media_settings_cycle_city(void)
{
    city_index = (city_index + 1) % (sizeof(cities) / sizeof(cities[0]));
    save("weather_city", city_index);
}

static void save_string(const char *key, const char *value)
{
    if (!available) return;
    esp_err_t err = nvs_set_str(settings, key, value);
    if (err == ESP_OK) err = nvs_commit(settings);
    if (err != ESP_OK) ESP_LOGW("settings", "Save failed: %s", esp_err_to_name(err));
}

static void set_anim(char *slot, const char *key, const char *path)
{
    if (!path) path = "";
    if (!strcmp(slot, path)) return;
    snprintf(slot, ANIM_PATH_MAX, "%s", path);
    save_string(key, slot);
    ESP_LOGI("settings", "%s set to %s", key, slot[0] ? slot : "(none)");
}

const char *media_settings_boot_anim(void) { return boot_anim; }

void media_settings_set_boot_anim(const char *path)
{
    set_anim(boot_anim, "boot_anim", path);
    // Choosing a file arms the feature; the switch in settings only mutes it.
    if (path && path[0]) media_settings_set_boot_anim_on(true);
}

const char *media_settings_shutdown_anim(void) { return shutdown_anim; }

void media_settings_set_shutdown_anim(const char *path)
{
    set_anim(shutdown_anim, "shut_anim", path);
    if (path && path[0]) media_settings_set_shutdown_anim_on(true);
}

const char *media_settings_wallpaper(void) { return wallpaper_path; }

void media_settings_set_wallpaper(const char *path) { set_anim(wallpaper_path, "wallpaper", path); }

bool media_settings_boot_anim_on(void) { return boot_anim_on; }

void media_settings_set_boot_anim_on(bool on)
{
    if (boot_anim_on == on) return;
    boot_anim_on = on;
    save("boot_on", on ? 1 : 0);
}

bool media_settings_shutdown_anim_on(void) { return shutdown_anim_on; }

void media_settings_set_shutdown_anim_on(bool on)
{
    if (shutdown_anim_on == on) return;
    shutdown_anim_on = on;
    save("shut_on", on ? 1 : 0);
}

const char *media_settings_boot_anim_play(void) { return boot_anim_on ? boot_anim : ""; }

const char *media_settings_shutdown_anim_play(void) { return shutdown_anim_on ? shutdown_anim : ""; }

bool media_settings_folder_only(void) { return folder_only; }

void media_settings_set_folder_only(bool on)
{
    if (folder_only == on) return;
    folder_only = on;
    save("folder_only", on ? 1 : 0);
    ESP_LOGI("settings", "range set to %s", on ? "(one folder)" : "(all folders)");
}
