#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "media_settings.h"

typedef struct {
    const char *name, *search;
    uint32_t code;
    uint16_t parent, first, count;
} place_node_t;

enum { WEATHER_PLACE_CUSTOM = 32767 };
void weather_places_init(const char *legacy_code, float latitude, float longitude);
const place_node_t *weather_provinces(unsigned *count);
const place_node_t *weather_cities(unsigned *count);
const place_node_t *weather_districts(unsigned *count);
const weather_city_t *weather_place_current(void);
int weather_place_id(void);
void weather_place_select(unsigned district);
bool weather_place_coordinates(float latitude, float longitude);
