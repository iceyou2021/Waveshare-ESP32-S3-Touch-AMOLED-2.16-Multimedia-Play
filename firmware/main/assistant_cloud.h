#pragma once
#include <stdbool.h>

typedef enum {
    ASSISTANT_CLOUD_READY,
    ASSISTANT_CLOUD_BIND,
    ASSISTANT_CLOUD_TIME_ERROR,
    ASSISTANT_CLOUD_HTTP_ERROR,
    ASSISTANT_CLOUD_UNSUPPORTED,
} assistant_cloud_result_t;

typedef struct {
    char host[192];
    char client_id[256];
    char username[384];
    char password[384];
    char publish_topic[128];
    char subscribe_topic[128];
    int port;
} assistant_mqtt_config_t;

typedef struct {
    char device_id[18];
    char client_id[37];
    char url[384];
    char token[320];
    char code[16];
    int version;
    assistant_mqtt_config_t mqtt;
} assistant_cloud_t;

assistant_cloud_result_t assistant_cloud_discover(assistant_cloud_t *cloud, bool check_binding);
