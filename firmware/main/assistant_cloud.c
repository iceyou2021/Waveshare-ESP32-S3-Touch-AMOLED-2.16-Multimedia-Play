#include "assistant_cloud.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif_sntp.h"

#define DISCOVERY_URL "https://api.tenclass.net/xiaozhi/ota/"
#define BOARD_TYPE "waveshare-esp32-s3-touch-amoled-2.16"
enum { RESPONSE_LIMIT = 8192 };

typedef struct {
    char data[RESPONSE_LIMIT];
    size_t length;
    bool overflow;
} response_t;

static esp_err_t http_event(esp_http_client_event_t *event)
{
    response_t *response = event->user_data;
    if (event->event_id != HTTP_EVENT_ON_DATA || !response) return ESP_OK;
    if (event->data_len >= sizeof(response->data) - response->length) {
        response->overflow = true;
        return ESP_ERR_INVALID_SIZE;
    }
    if (!response->overflow) {
        memcpy(response->data + response->length, event->data, event->data_len);
        response->length += event->data_len;
    }
    return ESP_OK;
}

static int post(const assistant_cloud_t *cloud, const char *url, const char *body, response_t *response)
{
    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 6500,
        .disable_auto_redirect = true,
        .event_handler = http_event,
        .user_data = response,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return -1;
    esp_http_client_set_header(client, "Activation-Version", "1");
    esp_http_client_set_header(client, "Device-Id", cloud->device_id);
    esp_http_client_set_header(client, "Client-Id", cloud->client_id);
    esp_http_client_set_header(client, "User-Agent", BOARD_TYPE "/0.4.0");
    esp_http_client_set_header(client, "Accept-Language", "zh-CN");
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, body, strlen(body));
    esp_err_t err = esp_http_client_perform(client);
    int status = err == ESP_OK && (!response || !response->overflow) ?
        esp_http_client_get_status_code(client) : -1;
    esp_http_client_cleanup(client);
    ESP_LOGI("assistant_cloud", "Service discovery HTTP status=%d", status);
    return status;
}

static bool sync_clock(void)
{
    if (time(NULL) >= 1735689600) return true;
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    if (esp_netif_sntp_init(&config) != ESP_OK) return false;
    esp_netif_sntp_sync_wait(pdMS_TO_TICKS(7500));
    esp_netif_sntp_deinit();
    return time(NULL) >= 1735689600;
}

static const char *json_string(const cJSON *object, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}

static bool copy_header_value(char *target, size_t capacity, const char *value)
{
    size_t length = strlen(value);
    if (length >= capacity) return false;
    for (size_t i = 0; i < length; ++i)
        if ((unsigned char)value[i] < 32 || (unsigned char)value[i] >= 127) return false;
    memcpy(target, value, length + 1);
    return true;
}

static bool load_mqtt(assistant_mqtt_config_t *config, const cJSON *object)
{
    const char *endpoint = json_string(object, "endpoint");
    const char *port = strchr(endpoint, ':');
    size_t host_length = port ? (size_t)(port - endpoint) : strlen(endpoint);
    if (!host_length || host_length >= sizeof(config->host) ||
        strspn(endpoint, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != host_length)
        return false;
    int broker_port = 8883;
    if (port) {
        char *end;
        long value = strtol(port + 1, &end, 10);
        if (*end || value < 1 || value > 65535) return false;
        broker_port = value;
    }
    if (!copy_header_value(config->client_id, sizeof(config->client_id), json_string(object, "client_id")) ||
        !copy_header_value(config->username, sizeof(config->username), json_string(object, "username")) ||
        !copy_header_value(config->password, sizeof(config->password), json_string(object, "password")) ||
        !copy_header_value(config->publish_topic, sizeof(config->publish_topic), json_string(object, "publish_topic")) ||
        !copy_header_value(config->subscribe_topic, sizeof(config->subscribe_topic), json_string(object, "subscribe_topic")) ||
        !config->client_id[0] || !config->publish_topic[0]) return false;
    memcpy(config->host, endpoint, host_length);
    config->port = broker_port;
    return true;
}

assistant_cloud_result_t assistant_cloud_discover(assistant_cloud_t *cloud, bool check_binding)
{
    memset(cloud, 0, sizeof(*cloud));
    if (!sync_clock()) return ASSISTANT_CLOUD_TIME_ERROR;
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) return ASSISTANT_CLOUD_HTTP_ERROR;
    snprintf(cloud->device_id, sizeof(cloud->device_id), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(cloud->client_id, sizeof(cloud->client_id), "9f7c4ad2-a243-453f-92be-%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    if (check_binding) {
        int activated = post(cloud, DISCOVERY_URL "activate", "{}", NULL);
        if (activated < 0)
            ESP_LOGW("assistant_cloud", "Activation request failed (status=%d); continuing with discovery", activated);
    }
    char body[768];
    const esp_app_desc_t *app = esp_app_get_description();
    int length = snprintf(body, sizeof(body),
        "{\"version\":2,\"language\":\"zh-CN\",\"flash_size\":16777216,"
        "\"mac_address\":\"%s\",\"uuid\":\"%s\",\"chip_model_name\":\"esp32s3\","
        "\"application\":{\"name\":\"amoled_media\",\"version\":\"%s\"},"
        "\"board\":{\"type\":\"%s\",\"name\":\"ESP32-S3-Touch-AMOLED-2.16\","
        "\"manufacturer\":\"Waveshare\",\"mac\":\"%s\"},"
        "\"display\":{\"width\":480,\"height\":480,\"monochrome\":false}}",
        cloud->device_id, cloud->client_id, app->version, BOARD_TYPE, cloud->device_id);
    if (length < 0 || length >= sizeof(body)) return ASSISTANT_CLOUD_HTTP_ERROR;

    response_t *response = heap_caps_calloc(1, sizeof(*response), MALLOC_CAP_SPIRAM);
    if (!response) return ASSISTANT_CLOUD_HTTP_ERROR;
    int status = post(cloud, DISCOVERY_URL, body, response);
    cJSON *json = status == 200 ? cJSON_ParseWithLength(response->data, response->length + 1) : NULL;
    free(response);
    if (!json) return ASSISTANT_CLOUD_HTTP_ERROR;

    assistant_cloud_result_t result = ASSISTANT_CLOUD_UNSUPPORTED;
    const cJSON *activation = cJSON_GetObjectItemCaseSensitive(json, "activation");
    const char *code = json_string(activation, "code");
    if (*code && strlen(code) < sizeof(cloud->code) && strspn(code, "0123456789") == strlen(code)) {
        strcpy(cloud->code, code);
        result = ASSISTANT_CLOUD_BIND;
    } else {
        const cJSON *ws = cJSON_GetObjectItemCaseSensitive(json, "websocket");
        const char *url = json_string(ws, "url");
        const cJSON *version = cJSON_GetObjectItemCaseSensitive(ws, "version");
        cloud->version = cJSON_IsNumber(version) && version->valueint ? version->valueint : 1;
        if (strlen(url) > 6 && memcmp(url, "wss://", 6) == 0 && cloud->version >= 1 && cloud->version <= 3 &&
            copy_header_value(cloud->url, sizeof(cloud->url), url) &&
            copy_header_value(cloud->token, sizeof(cloud->token), json_string(ws, "token")))
            result = ASSISTANT_CLOUD_READY;
        else if (load_mqtt(&cloud->mqtt, cJSON_GetObjectItemCaseSensitive(json, "mqtt")))
            result = ASSISTANT_CLOUD_READY;
    }
    ESP_LOGI("assistant_cloud", "Service discovery result=%d websocket=%d mqtt=%d",
             result, cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(json, "websocket")),
             cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(json, "mqtt")));
    cJSON_Delete(json);
    return result;
}
