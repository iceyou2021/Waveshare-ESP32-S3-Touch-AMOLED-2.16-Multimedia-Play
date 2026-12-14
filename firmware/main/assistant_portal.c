#include "assistant_portal.h"
#include "assistant_wifi.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"

extern const char setup_html[] asm("_binary_wifi_setup_html_start");

enum { MAX_VISIBLE_NETWORKS = 12, BODY_BYTES = 640 };
typedef struct {
    bool scan;
    char ssid[33];
    char password[65];
} request_t;

typedef struct {
    assistant_portal_state_t state;
    unsigned count;
    char names[MAX_VISIBLE_NETWORKS][33];
} portal_status_t;

static httpd_handle_t server;
static int dns_socket = -1;
static QueueHandle_t requests;
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
static portal_status_t current;
static char hotspot[24], password[13];
static atomic_bool browser_opened;
static bool initial_scan, submitted;
static int64_t close_at;

static bool ap_socket_address(const struct sockaddr_storage *address)
{
    const uint32_t ap_ip = inet_addr(ASSISTANT_AP_IP);
    if (address->ss_family == AF_INET) {
        const struct sockaddr_in *ipv4 = (const struct sockaddr_in *)address;
        return ipv4->sin_addr.s_addr == ap_ip;
    }
#if CONFIG_LWIP_IPV6
    if (address->ss_family == AF_INET6) {
        const struct sockaddr_in6 *ipv6 = (const struct sockaddr_in6 *)address;
        return IN6_IS_ADDR_V4MAPPED(&ipv6->sin6_addr) &&
               !memcmp(&ipv6->sin6_addr.s6_addr[12], &ap_ip, sizeof(ap_ip));
    }
#endif
    return false;
}

static bool from_hotspot(httpd_req_t *req)
{
    struct sockaddr_storage local = {0};
    socklen_t size = sizeof(local);
    if (getsockname(httpd_req_to_sockfd(req), (struct sockaddr *)&local, &size) == 0 &&
        ap_socket_address(&local)) {
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return true;
    }
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_sendstr(req, "Connect to the device hotspot first.");
    return false;
}

static bool portal_host(httpd_req_t *req)
{
    char host[24];
    return httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK &&
           (!strcmp(host, ASSISTANT_AP_IP) || !strcmp(host, ASSISTANT_AP_IP ":80"));
}

static esp_err_t redirect_to_setup(httpd_req_t *req)
{
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", ASSISTANT_PORTAL_URL "/");
    return httpd_resp_sendstr(req, "Open the AMOLED setup page.");
}

static esp_err_t missing_route(httpd_req_t *req, httpd_err_code_t error)
{
    if (!from_hotspot(req)) return ESP_OK;
    return redirect_to_setup(req);
}

static esp_err_t page_handler(httpd_req_t *req)
{
    if (!from_hotspot(req)) return ESP_OK;
    if (!portal_host(req)) return redirect_to_setup(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(req, setup_html);
    struct sockaddr_storage peer = {0};
    socklen_t size = sizeof(peer);
    if (err == ESP_OK && getpeername(httpd_req_to_sockfd(req), (struct sockaddr *)&peer, &size) == 0 &&
        !ap_socket_address(&peer) && !atomic_exchange(&browser_opened, true))
        ESP_LOGI("assistant_portal", "Phone opened setup page");
    return err;
}

static portal_status_t read_status(void)
{
    portENTER_CRITICAL(&status_lock);
    portal_status_t status = current;
    portEXIT_CRITICAL(&status_lock);
    return status;
}

static esp_err_t status_handler(httpd_req_t *req)
{
    if (!from_hotspot(req)) return ESP_OK;
    if (!portal_host(req)) return redirect_to_setup(req);
    portal_status_t status = read_status();
    const char *const names[] = {"ready", "scanning", "connecting", "failed", "connected", "connected"};
    cJSON *json = cJSON_CreateObject();
    cJSON *networks = json ? cJSON_AddArrayToObject(json, "networks") : NULL;
    bool valid = networks && cJSON_AddStringToObject(json, "state", names[status.state]);
    for (unsigned i = 0; valid && i < status.count; ++i) {
        cJSON *name = cJSON_CreateString(status.names[i]);
        valid = name && cJSON_AddItemToArray(networks, name);
        if (!valid) cJSON_Delete(name);
    }
    char *body = valid ? cJSON_PrintUnformatted(json) : NULL;
    cJSON_Delete(json);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static esp_err_t submit(httpd_req_t *req, const request_t *request)
{
    assistant_portal_state_t state = read_status().state;
    if ((state != ASSISTANT_PORTAL_READY && state != ASSISTANT_PORTAL_FAILED) ||
        xQueueSend(requests, request, 0) != pdTRUE) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "Busy");
    }
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_sendstr(req, "Accepted");
}

static esp_err_t scan_handler(httpd_req_t *req)
{
    if (!from_hotspot(req)) return ESP_OK;
    if (!portal_host(req)) return redirect_to_setup(req);
    const request_t request = {.scan = true};
    return submit(req, &request);
}

static esp_err_t connect_handler(httpd_req_t *req)
{
    if (!from_hotspot(req)) return ESP_OK;
    if (!portal_host(req)) return redirect_to_setup(req);
    char body[BODY_BYTES], content_type[40];
    if (!req->content_len || req->content_len >= sizeof(body) ||
        httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type)) != ESP_OK ||
        strncmp(content_type, "application/json", 16) ||
        (content_type[16] && content_type[16] != ';'))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request");
    size_t length = 0;
    while (length < req->content_len) {
        int received = httpd_req_recv(req, body + length, req->content_len - length);
        if (received <= 0) return ESP_FAIL;
        length += received;
    }
    body[length] = '\0';
    cJSON *json = cJSON_ParseWithLengthOpts(body, length + 1, NULL, true);
    memset(body, 0, sizeof(body));
    cJSON *ssid = cJSON_GetObjectItemCaseSensitive(json, "ssid");
    cJSON *pass = cJSON_GetObjectItemCaseSensitive(json, "password");
    size_t ssid_length = cJSON_IsString(ssid) ? strlen(ssid->valuestring) : 0;
    size_t pass_length = cJSON_IsString(pass) ? strlen(pass->valuestring) : 0;
    request_t request = {0};
    bool valid = ssid_length && ssid_length < sizeof(request.ssid) && cJSON_IsString(pass) &&
                 pass_length < sizeof(request.password) && (!pass_length || pass_length >= 8);
    if (valid) {
        memcpy(request.ssid, ssid->valuestring, ssid_length);
        memcpy(request.password, pass->valuestring, pass_length);
    }
    if (cJSON_IsString(pass)) memset(pass->valuestring, 0, pass_length);
    cJSON_Delete(json);
    if (!valid) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid Wi-Fi name or password length");
    esp_err_t err = submit(req, &request);
    memset(&request, 0, sizeof(request));
    return err;
}

static esp_err_t start_dns(void)
{
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(53)};
    local.sin_addr.s_addr = inet_addr(ASSISTANT_AP_IP);
    dns_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (dns_socket < 0) return ESP_FAIL;
    return bind(dns_socket, (struct sockaddr *)&local, sizeof(local)) == 0 ? ESP_OK : ESP_FAIL;
}

static size_t dns_reply(uint8_t *packet, size_t length)
{
    enum { HEADER = 12, A_RECORD = 16 };
    if (length < HEADER + 5 || (packet[2] & 0xf8) || packet[4] != 0 || packet[5] != 1) return 0;
    size_t end = HEADER;
    while (end < length && packet[end]) {
        if (packet[end] > 63) return 0;
        end += packet[end] + 1;
    }
    if (end + 5 > length) return 0;
    bool answer = packet[end + 1] == 0 && packet[end + 2] == 1 &&
                  packet[end + 3] == 0 && packet[end + 4] == 1;
    end += 5;
    packet[2] = 0x80 | (packet[2] & 1);
    packet[3] = 0;
    memset(packet + 6, 0, 6);
    if (!answer) return end;
    packet[7] = 1;
    static const uint8_t record[A_RECORD - 4] = {
        0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4
    };
    const uint32_t ap_ip = inet_addr(ASSISTANT_AP_IP);
    memcpy(packet + end, record, sizeof(record));
    memcpy(packet + end + sizeof(record), &ap_ip, sizeof(ap_ip));
    return end + A_RECORD;
}

static void poll_dns(void)
{
    if (dns_socket < 0) return;
    uint8_t packet[512 + 16];
    for (unsigned i = 0; i < 4; ++i) {
        struct sockaddr_in peer;
        socklen_t size = sizeof(peer);
        int length = recvfrom(dns_socket, packet, 512, MSG_DONTWAIT, (struct sockaddr *)&peer, &size);
        if (length <= 0) break;
        size_t reply = dns_reply(packet, length);
        if (reply) sendto(dns_socket, packet, reply, MSG_DONTWAIT, (struct sockaddr *)&peer, size);
    }
}

esp_err_t assistant_portal_open(void)
{
    uint8_t mac[6];
    if (server) return ESP_ERR_INVALID_STATE;
    esp_err_t err = assistant_wifi_open();
    if (err != ESP_OK) return err;
    err = esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    if (err != ESP_OK) return err;
    snprintf(hotspot, sizeof(hotspot), "AMOLED-%02X%02X-%04lX", mac[4], mac[5],
             (unsigned long)(esp_random() & 0xffff));
    snprintf(password, sizeof(password), "%08lX%04lX", (unsigned long)esp_random(),
             (unsigned long)(esp_random() & 0xffff));
    requests = xQueueCreate(1, sizeof(request_t));
    if (!requests) return ESP_ERR_NO_MEM;
    initial_scan = true;
    submitted = false;
    close_at = 0;
    current = (portal_status_t){0};
    atomic_store(&browser_opened, false);
    err = assistant_wifi_start_ap(hotspot, password);
    if (err == ESP_OK) {
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.lru_purge_enable = true;
        config.max_open_sockets = 4;
        config.recv_wait_timeout = config.send_wait_timeout = 2;
        err = httpd_start(&server, &config);
    }
    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_handler},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status_handler},
        {.uri = "/api/scan", .method = HTTP_POST, .handler = scan_handler},
        {.uri = "/api/connect", .method = HTTP_POST, .handler = connect_handler},
    };
    for (unsigned i = 0; err == ESP_OK && i < sizeof(routes) / sizeof(routes[0]); ++i)
        err = httpd_register_uri_handler(server, &routes[i]);
    if (err == ESP_OK) err = httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, missing_route);
    if (err == ESP_OK && start_dns() != ESP_OK) {
        ESP_LOGW("assistant_portal", "Automatic portal DNS unavailable; use the numeric URL");
        if (dns_socket >= 0) close(dns_socket);
        dns_socket = -1;
    }
    if (err != ESP_OK) assistant_portal_close();
    return err;
}

void assistant_portal_close(void)
{
    if (server) httpd_stop(server);
    server = NULL;
    if (dns_socket >= 0) close(dns_socket);
    dns_socket = -1;
    if (requests) {
        request_t blank = {0};
        xQueueOverwrite(requests, &blank);
        vQueueDelete(requests);
        requests = NULL;
    }
    assistant_wifi_stop_ap();
    memset(password, 0, sizeof(password));
}

assistant_portal_state_t assistant_portal_poll(void)
{
    poll_dns();
    request_t request;
    assistant_wifi_state_t wifi = assistant_wifi_state();
    if (xQueueReceive(requests, &request, 0) == pdTRUE) {
        initial_scan = false;
        if (request.scan) assistant_wifi_scan();
        else submitted = assistant_wifi_connect(request.ssid, request.password) == ESP_OK ||
                         assistant_wifi_state() == ASSISTANT_WIFI_FAILED;
        memset(&request, 0, sizeof(request));
    } else if (initial_scan && wifi != ASSISTANT_WIFI_CONNECTING && wifi != ASSISTANT_WIFI_SCANNING) {
        initial_scan = false;
        assistant_wifi_scan();
    }
    portal_status_t next = {0};
    wifi = assistant_wifi_state();
    if (wifi == ASSISTANT_WIFI_SCANNING) next.state = ASSISTANT_PORTAL_SCANNING;
    else if (wifi == ASSISTANT_WIFI_CONNECTING) next.state = ASSISTANT_PORTAL_CONNECTING;
    else if (submitted && wifi == ASSISTANT_WIFI_FAILED) next.state = ASSISTANT_PORTAL_FAILED;
    else if (submitted && wifi == ASSISTANT_WIFI_CONNECTED) {
        int64_t now = esp_timer_get_time();
        if (!close_at) close_at = now + 2500000;
        next.state = now >= close_at ? ASSISTANT_PORTAL_DONE : ASSISTANT_PORTAL_CONNECTED;
    }
    next.count = assistant_wifi_network_count();
    if (next.count > MAX_VISIBLE_NETWORKS) next.count = MAX_VISIBLE_NETWORKS;
    for (unsigned i = 0; i < next.count; ++i)
        memcpy(next.names[i], assistant_wifi_network(i), sizeof(next.names[i]));
    portENTER_CRITICAL(&status_lock);
    current = next;
    portEXIT_CRITICAL(&status_lock);
    return next.state;
}

const char *assistant_portal_ssid(void) { return hotspot; }
const char *assistant_portal_password(void) { return password; }
bool assistant_portal_browser_opened(void) { return atomic_load(&browser_opened); }

void assistant_portal_check_http(void)
{
    if (!server) return;
    if (dns_socket >= 0) {
        const uint8_t question[] = {0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                                    5, 's', 'e', 't', 'u', 'p', 0, 0, 1, 0, 1};
        struct sockaddr_in dns = {.sin_family = AF_INET, .sin_port = htons(53)};
        const uint32_t ip = inet_addr(ASSISTANT_AP_IP);
        dns.sin_addr.s_addr = ip;
        int client = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        bool ok = false;
        if (client >= 0) {
            sendto(client, question, sizeof(question), 0, (struct sockaddr *)&dns, sizeof(dns));
            for (unsigned i = 0; i < 25; ++i) {
                poll_dns();
                uint8_t reply[64];
                int length = recv(client, reply, sizeof(reply), MSG_DONTWAIT);
                if (length > 0) {
                    ok = length == sizeof(question) + 16 && reply[7] == 1 &&
                         !memcmp(reply + length - sizeof(ip), &ip, sizeof(ip));
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            close(client);
        }
        ESP_LOGI("assistant_portal", "DNS check result=%s", ok ? "OK" : "failed");
    }
    const char *const urls[] = {ASSISTANT_PORTAL_URL "/", ASSISTANT_PORTAL_URL "/api/status",
                                ASSISTANT_PORTAL_URL "/api/connect", ASSISTANT_PORTAL_URL "/generate_204"};
    for (unsigned i = 0; i < sizeof(urls) / sizeof(urls[0]); ++i) {
        esp_http_client_config_t config = {.url = urls[i], .timeout_ms = 2000, .disable_auto_redirect = true};
        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) continue;
        if (i == 2) {
            esp_http_client_set_method(client, HTTP_METHOD_POST);
            esp_http_client_set_header(client, "Content-Type", "application/json");
            esp_http_client_set_post_field(client, "{}", 2);
        }
        esp_err_t err = esp_http_client_perform(client);
        ESP_LOGI("assistant_portal", "HTTP check %u status=%d result=%s", i,
                 esp_http_client_get_status_code(client), esp_err_to_name(err));
        esp_http_client_cleanup(client);
    }
}
