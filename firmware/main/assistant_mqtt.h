#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "assistant_cloud.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"

typedef struct assistant_mqtt assistant_mqtt_t;
assistant_mqtt_t *assistant_mqtt_open(const assistant_mqtt_config_t *config, RingbufHandle_t messages);
void assistant_mqtt_close(assistant_mqtt_t *mqtt);
bool assistant_mqtt_connected(const assistant_mqtt_t *mqtt);
bool assistant_mqtt_failed(const assistant_mqtt_t *mqtt);
bool assistant_mqtt_send_text(assistant_mqtt_t *mqtt, const char *text);
bool assistant_mqtt_open_audio(assistant_mqtt_t *mqtt, const cJSON *hello);
bool assistant_mqtt_send_audio(assistant_mqtt_t *mqtt, const uint8_t *opus, unsigned bytes, uint32_t timestamp);
unsigned assistant_mqtt_receive_audio(assistant_mqtt_t *mqtt, uint8_t *opus, size_t capacity);
