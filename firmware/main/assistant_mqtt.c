#include "assistant_mqtt.h"
#include "assistant_voice.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "mqtt_client.h"
#include "psa/crypto.h"

enum { UDP_HEADER = 16, MAX_OPUS = 1276 };
struct assistant_mqtt {
    esp_mqtt_client_handle_t client;
    const assistant_mqtt_config_t *config;
    RingbufHandle_t messages;
    atomic_bool connected, failed;
    uint8_t control[ASSISTANT_CONTROL_BYTES + 1];
    unsigned control_used;
    int fd;
    psa_key_id_t key;
    uint8_t nonce[UDP_HEADER];
    uint32_t sent_sequence, received_sequence;
};

static void mqtt_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    assistant_mqtt_t *mqtt = arg;
    esp_mqtt_event_handle_t event = data;
    if (id == MQTT_EVENT_CONNECTED) {
        if (!mqtt->config->subscribe_topic[0]) atomic_store(&mqtt->connected, true);
        else if (esp_mqtt_client_subscribe(mqtt->client, mqtt->config->subscribe_topic, 0) < 0)
            atomic_store(&mqtt->failed, true);
    }
    if (id == MQTT_EVENT_SUBSCRIBED) atomic_store(&mqtt->connected, true);
    if (id == MQTT_EVENT_DISCONNECTED || id == MQTT_EVENT_ERROR)
        atomic_store(&mqtt->failed, true);
    if (id != MQTT_EVENT_DATA) return;

    if (!event->current_data_offset) {
        const char *topic = mqtt->config->subscribe_topic;
        mqtt->control_used = 0;
        if (*topic && (event->topic_len != strlen(topic) ||
                       memcmp(event->topic, topic, event->topic_len))) return;
        if (event->total_data_len < 1 || event->total_data_len > ASSISTANT_CONTROL_BYTES) return;
        mqtt->control[0] = 1;
        mqtt->control_used = 1;
    }
    if (!mqtt->control_used || event->current_data_offset != mqtt->control_used - 1 ||
        event->data_len < 0 || event->data_len > sizeof(mqtt->control) - mqtt->control_used) {
        mqtt->control_used = 0;
        return;
    }
    memcpy(mqtt->control + mqtt->control_used, event->data, event->data_len);
    mqtt->control_used += event->data_len;
    if (mqtt->control_used == event->total_data_len + 1) {
        if (xRingbufferSend(mqtt->messages, mqtt->control, mqtt->control_used, 0) != pdTRUE)
            atomic_store(&mqtt->failed, true);
        mqtt->control_used = 0;
    }
}

assistant_mqtt_t *assistant_mqtt_open(const assistant_mqtt_config_t *config, RingbufHandle_t messages)
{
    assistant_mqtt_t *mqtt = heap_caps_calloc(1, sizeof(*mqtt), MALLOC_CAP_SPIRAM);
    if (!mqtt) return NULL;
    mqtt->fd = -1;
    mqtt->config = config;
    mqtt->messages = messages;
    esp_mqtt_client_config_t settings = {
        .broker.address.hostname = config->host,
        .broker.address.port = config->port,
        .broker.address.transport = MQTT_TRANSPORT_OVER_SSL,
        .broker.verification.crt_bundle_attach = esp_crt_bundle_attach,
        .credentials.client_id = config->client_id,
        .credentials.username = config->username,
        .credentials.authentication.password = config->password,
        .network.disable_auto_reconnect = true,
        .network.timeout_ms = 6500,
        .task.stack_size = 6144,
        .buffer.size = 2048,
    };
    mqtt->client = esp_mqtt_client_init(&settings);
    if (!mqtt->client ||
        esp_mqtt_client_register_event(mqtt->client, ESP_EVENT_ANY_ID, mqtt_event, mqtt) != ESP_OK ||
        esp_mqtt_client_start(mqtt->client) != ESP_OK) {
        assistant_mqtt_close(mqtt);
        return NULL;
    }
    return mqtt;
}

void assistant_mqtt_close(assistant_mqtt_t *mqtt)
{
    if (!mqtt) return;
    if (mqtt->client) esp_mqtt_client_destroy(mqtt->client);
    if (mqtt->fd >= 0) close(mqtt->fd);
    if (mqtt->key) psa_destroy_key(mqtt->key);
    free(mqtt);
}

bool assistant_mqtt_connected(const assistant_mqtt_t *mqtt) { return atomic_load(&mqtt->connected); }
bool assistant_mqtt_failed(const assistant_mqtt_t *mqtt) { return atomic_load(&mqtt->failed); }

bool assistant_mqtt_send_text(assistant_mqtt_t *mqtt, const char *text)
{
    return esp_mqtt_client_publish(mqtt->client, mqtt->config->publish_topic, text, 0, 0, 0) >= 0;
}

static bool decode_hex(const cJSON *json, uint8_t *bytes)
{
    if (!cJSON_IsString(json) || strlen(json->valuestring) != UDP_HEADER * 2) return false;
    for (unsigned i = 0; i < UDP_HEADER * 2; ++i) {
        char ch = json->valuestring[i];
        unsigned digit;
        if (ch >= '0' && ch <= '9') digit = ch - '0';
        else if (ch >= 'a' && ch <= 'f') digit = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') digit = ch - 'A' + 10;
        else return false;
        if (i & 1) bytes[i / 2] |= digit;
        else bytes[i / 2] = digit << 4;
    }
    return true;
}

bool assistant_mqtt_open_audio(assistant_mqtt_t *mqtt, const cJSON *hello)
{
    const cJSON *udp = cJSON_GetObjectItemCaseSensitive(hello, "udp");
    const cJSON *server = cJSON_GetObjectItemCaseSensitive(udp, "server");
    const cJSON *port = cJSON_GetObjectItemCaseSensitive(udp, "port");
    uint8_t key[UDP_HEADER];
    if (!cJSON_IsString(server) || !server->valuestring[0] || !cJSON_IsNumber(port) ||
        port->valueint < 1 || port->valueint > 65535 ||
        !decode_hex(cJSON_GetObjectItemCaseSensitive(udp, "nonce"), mqtt->nonce) ||
        !decode_hex(cJSON_GetObjectItemCaseSensitive(udp, "key"), key)) return false;

    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
    psa_set_key_algorithm(&attributes, PSA_ALG_CTR);
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attributes, 128);
    psa_status_t status = psa_crypto_init();
    if (status == PSA_SUCCESS) status = psa_import_key(&attributes, key, sizeof(key), &mqtt->key);
    memset(key, 0, sizeof(key));
    psa_reset_key_attributes(&attributes);
    if (status != PSA_SUCCESS) return false;

    char service[6];
    snprintf(service, sizeof(service), "%d", port->valueint);
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
    struct addrinfo *address;
    if (getaddrinfo(server->valuestring, service, &hints, &address)) return false;
    mqtt->fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    bool ready = mqtt->fd >= 0 && connect(mqtt->fd, address->ai_addr, address->ai_addrlen) == 0;
    freeaddrinfo(address);
    return ready;
}

static bool crypt_audio(assistant_mqtt_t *mqtt, const uint8_t *nonce, const uint8_t *input,
                        uint8_t *output, unsigned size)
{
    psa_cipher_operation_t op = PSA_CIPHER_OPERATION_INIT;
    size_t written = 0, final_size = 0;
    uint8_t tail[16];
    psa_status_t status = psa_cipher_encrypt_setup(&op, mqtt->key, PSA_ALG_CTR);
    if (status == PSA_SUCCESS) status = psa_cipher_set_iv(&op, nonce, UDP_HEADER);
    if (status == PSA_SUCCESS) status = psa_cipher_update(&op, input, size, output, size, &written);
    if (status == PSA_SUCCESS) status = psa_cipher_finish(&op, tail, sizeof(tail), &final_size);
    psa_cipher_abort(&op);
    return status == PSA_SUCCESS && written == size && !final_size;
}

static void write_be32(uint8_t *out, uint32_t value)
{
    out[0] = value >> 24;
    out[1] = value >> 16;
    out[2] = value >> 8;
    out[3] = value;
}

bool assistant_mqtt_send_audio(assistant_mqtt_t *mqtt, const uint8_t *opus, unsigned bytes, uint32_t timestamp)
{
    if (bytes > MAX_OPUS) return false;
    uint8_t packet[UDP_HEADER + MAX_OPUS];
    memcpy(packet, mqtt->nonce, UDP_HEADER);
    packet[2] = bytes >> 8;
    packet[3] = bytes;
    write_be32(packet + 8, timestamp);
    write_be32(packet + 12, ++mqtt->sent_sequence);
    return crypt_audio(mqtt, packet, opus, packet + UDP_HEADER, bytes) &&
           send(mqtt->fd, packet, UDP_HEADER + bytes, MSG_DONTWAIT) == UDP_HEADER + bytes;
}

unsigned assistant_mqtt_receive_audio(assistant_mqtt_t *mqtt, uint8_t *opus, size_t capacity)
{
    uint8_t packet[UDP_HEADER + MAX_OPUS + 1];
    int count = recv(mqtt->fd, packet, sizeof(packet), MSG_DONTWAIT);
    if (count <= UDP_HEADER || count == sizeof(packet) || packet[0] != 1) return 0;
    unsigned size = (packet[2] << 8) | packet[3];
    uint32_t sequence = ((uint32_t)packet[12] << 24) | ((uint32_t)packet[13] << 16) |
                        ((uint32_t)packet[14] << 8) | packet[15];
    if (size != count - UDP_HEADER || size > capacity || sequence <= mqtt->received_sequence ||
        !crypt_audio(mqtt, packet, packet + UDP_HEADER, opus, size)) return 0;
    mqtt->received_sequence = sequence;
    return size;
}
