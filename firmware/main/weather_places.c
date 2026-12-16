#include "weather_places.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_log.h"
#include "nvs.h"

#include "weather_places_data.inc"
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static int selected;
static char code_text[10];
static weather_city_t current;
static nvs_handle_t storage;
static bool persistent;

const place_node_t *weather_provinces(unsigned *n) { *n = COUNT(provinces); return provinces; }
const place_node_t *weather_cities(unsigned *n) { *n = COUNT(cities); return cities; }
const place_node_t *weather_districts(unsigned *n) { *n = COUNT(districts); return districts; }
const weather_city_t *weather_place_current(void) { return &current; }
int weather_place_id(void) { return selected; }

static void save_place(void)
{
    if (!persistent) return;
    esp_err_t err = nvs_set_i32(storage, "id", selected);
    if (err == ESP_OK && selected != WEATHER_PLACE_CUSTOM)
        err = nvs_set_u32(storage, "code", districts[selected].code);
    if (err == ESP_OK && selected == WEATHER_PLACE_CUSTOM) {
        float coords[] = {current.latitude, current.longitude};
        err = nvs_set_blob(storage, "coords", coords, sizeof(coords));
    }
    if (err == ESP_OK) err = nvs_commit(storage);
    if (err != ESP_OK) ESP_LOGW("places", "Save failed: %s", esp_err_to_name(err));
}

static void use_district(unsigned id)
{
    selected = id;
    snprintf(code_text, sizeof(code_text), "%09lu", (unsigned long)districts[id].code);
    current = (weather_city_t){.name = districts[id].name, .code = code_text};
    media_settings_city_coordinates(code_text, &current.latitude, &current.longitude);
}

static bool use_coordinates(float lat, float lon)
{
    if (!isfinite(lat) || !isfinite(lon) || lat < -90 || lat > 90 || lon < -180 || lon > 180)
        return false;
    selected = WEATHER_PLACE_CUSTOM;
    current = (weather_city_t){.name = "自定义位置", .latitude = lat, .longitude = lon, .code = ""};
    return true;
}

void weather_places_init(const char *legacy_code, float lat, float lon)
{
    persistent = nvs_open("weather_place", NVS_READWRITE, &storage) == ESP_OK;
    int32_t id;
    if (persistent && nvs_get_i32(storage, "id", &id) == ESP_OK) {
        if (id == WEATHER_PLACE_CUSTOM) {
            float coords[2];
            size_t size = sizeof(coords);
            if (nvs_get_blob(storage, "coords", coords, &size) == ESP_OK &&
                size == sizeof(coords) && use_coordinates(coords[0], coords[1])) return;
        } else {
            uint32_t code;
            if (nvs_get_u32(storage, "code", &code) == ESP_OK) {
                for (unsigned i = 0; i < COUNT(districts); ++i) {
                    if (districts[i].code == code) { use_district(i); return; }
                }
            }
        }
    }
    // Preserve the previous city setting when upgrading older firmware.
    unsigned long code = legacy_code ? strtoul(legacy_code, NULL, 10) : 0;
    for (unsigned i = 0; i < COUNT(districts); ++i) {
        if (districts[i].code == code) { use_district(i); return; }
    }
    if (code && use_coordinates(lat, lon)) return;
    use_district(0);
}

void weather_place_select(unsigned id)
{
    if (id >= COUNT(districts)) return;
    use_district(id);
    save_place();
}

bool weather_place_coordinates(float lat, float lon)
{
    if (!use_coordinates(lat, lon)) return false;
    save_place();
    return true;
}
