#include "file_server.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "assistant_wifi.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

static const char *TAG = "file_server";

// Unpacked from file_server.html by the component build (EMBED_TXTFILES).
extern const char file_server_html_start[] asm("_binary_file_server_html_start");
extern const char file_server_html_end[] asm("_binary_file_server_html_end");

#define MOUNT "/sdcard"
// The deepest path anyone keeps on a card this size; the same figure bounds
// what the page may send, so a long name cannot overflow a stack buffer.
enum { PATH_LEN = 320, IO_CHUNK = 2048, LIST_LIMIT = 4000 };

static httpd_handle_t server;
static char hotspot[40];
static char password[16];
static char url[56];
static volatile unsigned long moved_bytes;
static char activity[72];

// --- helpers ---------------------------------------------------------------

// Everything the page sends is echoed straight back into the file system, so
// the check lives here and not in the page: no walking above the card root and
// no traversal segments.
static bool safe_path(const char *path)
{
    return path && strncmp(path, MOUNT, strlen(MOUNT)) == 0 && !strstr(path, "..");
}

static void url_decode(char *out, size_t size, const char *in)
{
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 1 < size; ++i) {
        if (in[i] == '%' && isxdigit((unsigned char)in[i + 1]) && isxdigit((unsigned char)in[i + 2])) {
            char hex[3] = {in[i + 1], in[i + 2], 0};
            out[o++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else if (in[i] == '+') {
            out[o++] = ' ';
        } else {
            out[o++] = in[i];
        }
    }
    out[o] = 0;
}

static bool query_value(httpd_req_t *req, const char *key, char *out, size_t size)
{
    char query[PATH_LEN * 2 + 64];
    char raw[PATH_LEN];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) return false;
    if (httpd_query_key_value(query, key, raw, sizeof(raw)) != ESP_OK) return false;
    url_decode(out, size, raw);
    return true;
}

static void note(const char *verb, const char *name)
{
    // The name is bounded explicitly: a 255-byte one would be truncated by
    // snprintf anyway, and the compiler rightly refuses to let that happen
    // silently.
    snprintf(activity, sizeof(activity), "%s %.48s", verb, name ? name : "");
}

// A file name is arbitrary bytes, so it cannot be pasted between two quotes
// without escaping: one stray quote would end the string and break the parse in
// the browser.
static void json_escape(char *out, size_t size, const char *in)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 7 < size; ++p) {
        if (*p == '"' || *p == '\\') {
            out[o++] = '\\';
            out[o++] = (char)*p;
        } else if (*p < 0x20) {
            o += (size_t)snprintf(out + o, size - o, "\\u%04x", *p);
        } else {
            out[o++] = (char)*p;
        }
    }
    out[o] = 0;
}

// Every refusal names what was refused: a browser tab left open on an old page
// is otherwise invisible, and a bare 400 tells nobody which request caused it.
static esp_err_t refuse(httpd_req_t *req, const char *why, const char *path, const char *name)
{
    ESP_LOGW(TAG, "refused %s (%.96s%s%.64s)", why, path ? path : "",
             name ? " / " : "", name ? name : "");
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, why);
}

// --- routes ----------------------------------------------------------------

static esp_err_t page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    // The page is a single file that changes with every firmware build, and the
    // phone would happily keep a stale copy of an older one.
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, file_server_html_start,
                           file_server_html_end - file_server_html_start);
}

// The list is streamed, not built in memory. A folder can hold thousands of
// files, and the JSON for them would be hundreds of kilobytes of internally
// allocated heap - which is exactly what is not left once the radio is up.
static esp_err_t list_handler(httpd_req_t *req)
{
    char path[PATH_LEN];
    if (!query_value(req, "path", path, sizeof(path))) snprintf(path, sizeof(path), "%s", MOUNT);
    if (!safe_path(path)) return refuse(req, "bad path", path, NULL);

    DIR *dir = opendir(path);
    if (!dir) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "cannot open folder");

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    char buffer[640], escaped[384];
    json_escape(escaped, sizeof(escaped), path);
    int n = snprintf(buffer, sizeof(buffer), "{\"path\":\"%s\",\"items\":[", escaped);
    if (httpd_resp_send_chunk(req, buffer, n) != ESP_OK) {
        closedir(dir);
        return ESP_FAIL;
    }

    struct dirent *entry;
    bool first = true;
    int listed = 0;
    while ((entry = readdir(dir)) && listed < LIST_LIMIT) {
        // Dotfiles are the wallpaper and the player's own cache, not the user's
        // content, and the page has no way to act on them usefully.
        if (entry->d_name[0] == '.') continue;
        char full[PATH_LEN];
        if (snprintf(full, sizeof(full), "%s/%s", path, entry->d_name) >= (int)sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0) continue;
        json_escape(escaped, sizeof(escaped), entry->d_name);
        n = snprintf(buffer, sizeof(buffer),
                     "%s{\"name\":\"%s\",\"dir\":%s,\"size\":%ld,\"mtime\":%ld}",
                     first ? "" : ",", escaped, S_ISDIR(st.st_mode) ? "true" : "false",
                     (long)st.st_size, (long)st.st_mtime);
        if (n < 0 || n >= (int)sizeof(buffer)) continue;
        if (httpd_resp_send_chunk(req, buffer, n) != ESP_OK) {
            closedir(dir);
            return ESP_FAIL;
        }
        first = false;
        ++listed;
    }
    closedir(dir);
    if (httpd_resp_send_chunk(req, "]}", 2) != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t download_handler(httpd_req_t *req)
{
    char path[PATH_LEN] = {0};
    if (!query_value(req, "path", path, sizeof(path)) || !safe_path(path))
        return refuse(req, "bad path", path, NULL);

    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode))
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no such file");

    FILE *file = fopen(path, "rb");
    if (!file) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "cannot read file");

    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    char header[PATH_LEN + 40];
    snprintf(header, sizeof(header), "attachment; filename=\"%s\"", name);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", header);
    note("下载", name);

    char buffer[IO_CHUNK];
    size_t got;
    esp_err_t err = ESP_OK;
    while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) {
        if (httpd_resp_send_chunk(req, buffer, got) != ESP_OK) {
            err = ESP_FAIL;
            break;
        }
        moved_bytes += got;
    }
    fclose(file);
    // A failed chunk already closed the response; sending the terminator then
    // would append to a socket the server has given up on.
    if (err == ESP_OK) httpd_resp_send_chunk(req, NULL, 0);
    return err;
}

static esp_err_t upload_handler(httpd_req_t *req)
{
    char dir[PATH_LEN] = {0}, name[256] = {0};
    if (!query_value(req, "path", dir, sizeof(dir)) ||
        !query_value(req, "name", name, sizeof(name)))
        return refuse(req, "path and name required", dir, name);
    // A name with a separator would escape the folder the browser is looking at.
    if (!safe_path(dir) || !name[0] || strchr(name, '/'))
        return refuse(req, "bad target", dir, name);

    char full[PATH_LEN];
    if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full))
        return refuse(req, "path too long", dir, name);

    char temporary[PATH_LEN];
    if (snprintf(temporary, sizeof(temporary), "%s/.upload-%08lx.tmp", dir,
                 (unsigned long)esp_random()) >= (int)sizeof(temporary))
        return refuse(req, "path too long", dir, name);

    FILE *file = fopen(temporary, "wb");
    if (!file) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "cannot create file");
    note("上传", name);

    char buffer[IO_CHUNK];
    int remaining = req->content_len;
    unsigned timeouts = 0;
    while (remaining > 0) {
        int want = remaining < (int)sizeof(buffer) ? remaining : (int)sizeof(buffer);
        int got = httpd_req_recv(req, buffer, want);
        if (got == HTTPD_SOCK_ERR_TIMEOUT) {
            // Three consecutive silent seconds means the phone walked away;
            // retrying forever would pin the only upload slot.
            if (++timeouts > 3) break;
            continue;
        }
        if (got <= 0) break;
        timeouts = 0;
        if (fwrite(buffer, 1, got, file) != (size_t)got) {
            ESP_LOGE(TAG, "card write failed for %s", temporary);
            got = -1;
            break;
        }
        remaining -= got;
        moved_bytes += got;
    }
    bool complete = remaining == 0 && fflush(file) == 0;
    if (fclose(file) != 0) complete = false;
    if (!complete) {
        // Keep any previous complete file intact if the transfer is interrupted.
        remove(temporary);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "transfer interrupted");
    }
    // Rename only after the complete upload has been flushed and closed.
    if (rename(temporary, full) != 0) {
        remove(temporary);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "cannot commit upload");
    }
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t delete_handler(httpd_req_t *req)
{
    char path[PATH_LEN] = {0};
    if (!query_value(req, "path", path, sizeof(path)) || !safe_path(path))
        return refuse(req, "bad path", path, NULL);
    // The mount point itself must never be removable from the browser.
    if (strlen(path) <= strlen(MOUNT))
        return refuse(req, "bad path", path, NULL);

    struct stat st;
    if (stat(path, &st) != 0) return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
    int rc = S_ISDIR(st.st_mode) ? rmdir(path) : remove(path);
    if (rc != 0) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "delete failed");
    const char *slash = strrchr(path, '/');
    note("删除", slash ? slash + 1 : path);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t mkdir_handler(httpd_req_t *req)
{
    char dir[PATH_LEN] = {0}, name[256] = {0};
    if (!query_value(req, "path", dir, sizeof(dir)) ||
        !query_value(req, "name", name, sizeof(name)))
        return refuse(req, "path and name required", dir, name);
    if (!safe_path(dir) || !name[0] || strchr(name, '/'))
        return refuse(req, "bad name", dir, name);

    char full[PATH_LEN];
    if (snprintf(full, sizeof(full), "%s/%s", dir, name) >= (int)sizeof(full))
        return refuse(req, "path too long", dir, name);
    if (mkdir(full, 0777) != 0)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "mkdir failed");
    note("新建", name);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t rename_handler(httpd_req_t *req)
{
    char path[PATH_LEN] = {0}, name[256] = {0};
    if (!query_value(req, "path", path, sizeof(path)) ||
        !query_value(req, "name", name, sizeof(name)))
        return refuse(req, "path and name required", path, name);
    if (!safe_path(path) || !name[0] || strchr(name, '/'))
        return refuse(req, "bad name", path, name);
    if (strlen(path) <= strlen(MOUNT))
        return refuse(req, "bad path", path, name);

    // Rename within the same folder only, so the destination cannot be aimed at
    // a directory outside the card.
    const char *slash = strrchr(path, '/');
    size_t dir_len = slash ? (size_t)(slash - path) : 0;
    char target[PATH_LEN];
    if (snprintf(target, sizeof(target), "%.*s/%s", (int)dir_len, path, name) >= (int)sizeof(target))
        return refuse(req, "path too long", path, name);
    if (rename(path, target) != 0)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "rename failed");
    note("改名", name);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t missing_handler(httpd_req_t *req, httpd_err_code_t error)
{
    (void)error;
    // A missing API route is a bug in the page and has to stay a visible 404,
    // not a redirect: the self test reads those codes.
    if (strncmp(req->uri, "/api/", 5) != 0) {
        // Everything else is a phone announcing itself. Before a phone shows
        // the "log in to this network" banner it asks a fixed address whether
        // the network works; that request lands here, and a redirect is what
        // makes the browser open on its own.
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", url);
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        return httpd_resp_sendstr(req, "<meta http-equiv=\"refresh\" content=\"0;url=/\">");
    }
    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "not found");
}

// --- automatic page opening ------------------------------------------------
//
// The code on the transfer page is a join-this-network code, so the phone never
// types the password. Joining alone is not enough though: it lands on a network
// with no internet and stays there until something opens the page. That is what
// the DNS answer below is for - every name resolves to the device, so the
// connectivity probe reaches `missing_handler` and the browser follows it.

static int dns_socket = -1;
static TaskHandle_t dns_task_handle;
static volatile bool dns_running;

// Rewrites a DNS query into an answer that points at the device. Returns the
// reply length, or 0 for anything that is not a plain A query.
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
    static const uint8_t record[A_RECORD - 4] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4};
    const uint32_t ap_ip = inet_addr(ASSISTANT_AP_IP);
    memcpy(packet + end, record, sizeof(record));
    memcpy(packet + end + sizeof(record), &ap_ip, sizeof(ap_ip));
    return end + A_RECORD;
}

static void dns_task(void *argument)
{
    (void)argument;
    // The buffer sits in BSS rather than on this stack: 512 bytes plus the lwIP
    // call depth is a real slice of the internal RAM left once the radio is up.
    static uint8_t packet[512];
    while (dns_running) {
        struct sockaddr_in peer;
        socklen_t size = sizeof(peer);
        int length = recvfrom(dns_socket, packet, sizeof(packet), 0, (struct sockaddr *)&peer, &size);
        if (length <= 0) continue;
        size_t reply = dns_reply(packet, length);
        if (reply) sendto(dns_socket, packet, reply, 0, (struct sockaddr *)&peer, size);
    }
    dns_task_handle = NULL;
    vTaskDelete(NULL);
}

static void dns_stop(void)
{
    if (!dns_running && dns_socket < 0) return;
    dns_running = false;
    if (dns_socket >= 0) {
        close(dns_socket);   // wakes the blocked recvfrom
        dns_socket = -1;
    }
    // Let the task notice and delete itself before the socket number is handed
    // out again by the next session.
    for (unsigned i = 0; i < 25 && dns_task_handle; ++i) vTaskDelay(pdMS_TO_TICKS(10));
}

static void dns_start(void)
{
    if (dns_socket >= 0) return;
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(53)};
    local.sin_addr.s_addr = inet_addr(ASSISTANT_AP_IP);
    dns_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (dns_socket < 0) {
        ESP_LOGW(TAG, "dns socket failed (%d)", errno);
        return;
    }
    if (bind(dns_socket, (struct sockaddr *)&local, sizeof(local)) != 0) {
        ESP_LOGW(TAG, "dns bind failed; open the page by hand");
        close(dns_socket);
        dns_socket = -1;
        return;
    }
    dns_running = true;
    if (xTaskCreate(dns_task, "filedns", 3072, NULL, 4, &dns_task_handle) != pdPASS) {
        ESP_LOGW(TAG, "dns task failed");
        dns_running = false;
        close(dns_socket);
        dns_socket = -1;
    } else {
        ESP_LOGI(TAG, "portal dns on %s:53", ASSISTANT_AP_IP);
    }
}

// --- lifecycle -------------------------------------------------------------

esp_err_t file_server_open(void)
{
    if (server) return ESP_ERR_INVALID_STATE;

    uint8_t mac[6];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    if (err != ESP_OK) return err;
    // A fresh random suffix and password per session: the hotspot is a file
    // system with no other authentication, so it must not be guessable.
    snprintf(hotspot, sizeof(hotspot), "AMOLED-FILE-%02X%02X", mac[4], mac[5]);
    snprintf(password, sizeof(password), "%08lX", (unsigned long)esp_random());
    snprintf(url, sizeof(url), "http://%s", ASSISTANT_AP_IP);

    err = assistant_wifi_start_ap(hotspot, password);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "hotspot failed: %s", esp_err_to_name(err));
        return err;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;
    config.max_open_sockets = 4;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;
    // Two 2 KB transfer buffers plus the request plumbing live on this stack
    // while a file is moving. It is internal RAM, which is the scarce kind once
    // the radio is running.
    config.stack_size = 8192;
    err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd failed: %s", esp_err_to_name(err));
        assistant_wifi_stop_ap();
        return err;
    }

    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_handler},
        {.uri = "/api/list", .method = HTTP_GET, .handler = list_handler},
        {.uri = "/api/file", .method = HTTP_GET, .handler = download_handler},
        {.uri = "/api/upload", .method = HTTP_POST, .handler = upload_handler},
        {.uri = "/api/delete", .method = HTTP_POST, .handler = delete_handler},
        {.uri = "/api/mkdir", .method = HTTP_POST, .handler = mkdir_handler},
        {.uri = "/api/rename", .method = HTTP_POST, .handler = rename_handler},
    };
    for (unsigned i = 0; err == ESP_OK && i < sizeof(routes) / sizeof(routes[0]); ++i)
        err = httpd_register_uri_handler(server, &routes[i]);
    if (err == ESP_OK) err = httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, missing_handler);
    if (err != ESP_OK) {
        file_server_close();
        return err;
    }

    moved_bytes = 0;
    activity[0] = 0;
    dns_start();
    ESP_LOGI(TAG, "ready ssid=%s pass=%s url=%s", hotspot, password, url);
    return ESP_OK;
}

void file_server_close(void)
{
    // DNS first: it is the only thing that answers after httpd goes away, and a
    // name resolving to a closed port is worse than no answer at all.
    dns_stop();
    if (server) httpd_stop(server);
    server = NULL;
    assistant_wifi_stop_ap();
    activity[0] = 0;
    moved_bytes = 0;
    ESP_LOGI(TAG, "closed");
}

bool file_server_active(void) { return server != NULL; }
const char *file_server_ssid(void) { return hotspot; }
const char *file_server_password(void) { return password; }
const char *file_server_url(void) { return url; }
const char *file_server_wifi_qr(void)
{
    // Neither field can contain the characters the format escapes: the name is
    // built from a MAC address and the password is eight hex digits.
    static char code[96];
    snprintf(code, sizeof(code), "WIFI:T:WPA;S:%s;P:%s;;", hotspot, password);
    return code;
}
unsigned file_server_clients(void) { return assistant_wifi_ap_clients(); }
unsigned long file_server_bytes(void) { return moved_bytes; }
const char *file_server_activity(void) { return activity; }

// --- self test -------------------------------------------------------------
// A bench run has no second device, so the device talks to itself: with
// CONFIG_LWIP_NETIF_LOOPBACK a request aimed at its own hotspot address is
// delivered straight back to the httpd running above. Every route the page uses
// is exercised once, plus the requests that must be refused.

static int selftest_failures;

static void selftest_report(const char *name, bool ok, const char *detail)
{
    if (!ok) ++selftest_failures;
    ESP_LOGI(TAG, "SELFTEST %-24s %s%s%s", name, ok ? "PASS" : "FAIL",
             detail && detail[0] ? " " : "", detail ? detail : "");
}

// The join code is only half of "it just works": the phone also has to be sent
// to the page once it is on the network. Both halves are checked here, because
// neither is visible from a screenshot and a phone is not always at hand.
static bool selftest_dns(void)
{
    const uint8_t query[] = {0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                             4, 't', 'e', 's', 't', 0, 0, 1, 0, 1};
    struct sockaddr_in dns = {.sin_family = AF_INET, .sin_port = htons(53)};
    dns.sin_addr.s_addr = inet_addr(ASSISTANT_AP_IP);
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) return false;
    struct timeval timeout = {.tv_sec = 1, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    bool ok = false;
    if (sendto(sock, query, sizeof(query), 0, (struct sockaddr *)&dns, sizeof(dns)) == sizeof(query)) {
        uint8_t reply[96];
        int length = recv(sock, reply, sizeof(reply), 0);
        const uint32_t ap_ip = inet_addr(ASSISTANT_AP_IP);
        ok = length >= 16 && reply[7] == 1 && !memcmp(reply + length - sizeof(ap_ip), &ap_ip, sizeof(ap_ip));
    }
    close(sock);
    return ok;
}

// perform() throws the body away, so the page is collected on the way in.
typedef struct {
    char *body;
    size_t size;
    size_t used;
} portal_sink_t;

static esp_err_t portal_on_data(esp_http_client_event_t *event)
{
    portal_sink_t *sink = event->user_data;
    if (event->event_id != HTTP_EVENT_ON_DATA || !sink || !sink->body || !sink->size) return ESP_OK;
    size_t copy = (size_t)event->data_len;
    if (copy > sink->size - 1 - sink->used) copy = sink->size - 1 - sink->used;
    memcpy(sink->body + sink->used, event->data, copy);
    sink->used += copy;
    sink->body[sink->used] = 0;
    return ESP_OK;
}

// A probe address every phone asks for when it joins a network. Redirects are
// followed here on purpose: what matters is that the probe ends up on the file
// page, which is exactly the path a phone takes. perform() is the call that
// follows them; a manual open() would stop at the 302.
static int selftest_portal(char *body, size_t size)
{
    char target[64];
    snprintf(target, sizeof(target), "http://%s/generate_204", ASSISTANT_AP_IP);
    portal_sink_t sink = {.body = body, .size = size, .used = 0};
    if (body && size) body[0] = 0;
    esp_http_client_config_t config = {.url = target, .timeout_ms = 6000,
                                       .event_handler = portal_on_data, .user_data = &sink};
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return -1;
    int status = -1;
    if (esp_http_client_perform(client) == ESP_OK) status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    return status;
}

// One request, one bounded copy of the reply. `out` keeps the first bytes so a
// listing can be searched; `length` and `sum` are taken over the whole body, so
// a download is verified without ever holding it.
static int selftest_request(const char *target, bool post, const char *body, int body_len,
                            int *status, char *out, size_t out_size,
                            size_t *length, unsigned long *sum)
{
    char url[128];
    snprintf(url, sizeof(url), "http://%s%s", ASSISTANT_AP_IP, target);
    esp_http_client_config_t config = {.url = url, .timeout_ms = 15000, .buffer_size = 1024};
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return -1;
    if (post) esp_http_client_set_method(client, HTTP_METHOD_POST);

    esp_err_t err = esp_http_client_open(client, body_len);
    if (err == ESP_OK && body_len > 0 &&
        esp_http_client_write(client, body, body_len) != body_len) err = ESP_FAIL;

    size_t captured = 0, total = 0;
    unsigned long acc = 0;
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(client);
        if (status) *status = esp_http_client_get_status_code(client);
        char chunk[256];
        int got;
        while ((got = esp_http_client_read(client, chunk, sizeof(chunk))) > 0) {
            total += (size_t)got;
            for (int i = 0; i < got; ++i) acc += (unsigned char)chunk[i];
            if (out && captured + 1 < out_size) {
                size_t copy = (size_t)got;
                if (copy > out_size - 1 - captured) copy = out_size - 1 - captured;
                memcpy(out + captured, chunk, copy);
                captured += copy;
            }
        }
        if (out && out_size) out[captured] = 0;
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (length) *length = total;
    if (sum) *sum = acc;
    return err == ESP_OK ? 0 : -1;
}

int file_server_selftest(void)
{
    if (!server) {
        ESP_LOGW(TAG, "SELFTEST skipped: open the transfer page first (T)");
        return -1;
    }
    selftest_failures = 0;
    ESP_LOGI(TAG, "SELFTEST begin via %s", ASSISTANT_AP_IP);

    // Everything happens in one throwaway folder, so a failure halfway through
    // cannot leave payloads scattered over the card.

    int status = 0;
    size_t length = 0;
    unsigned long sum = 0;
    char body[512];

    // Leftovers from an interrupted run would make the first mkdir fail.
    selftest_request("/api/delete?path=%2Fsdcard%2Ffstest%2Fpayload.bin", true, "", 0, &status, NULL, 0, NULL, NULL);
    selftest_request("/api/delete?path=%2Fsdcard%2Ffstest%2Fpayload2.bin", true, "", 0, &status, NULL, 0, NULL, NULL);
    selftest_request("/api/delete?path=%2Fsdcard%2Ffstest", true, "", 0, &status, NULL, 0, NULL, NULL);

    // 1. folder creation
    int rc = selftest_request("/api/mkdir?path=%2Fsdcard&name=fstest", true, "", 0,
                              &status, body, sizeof(body), NULL, NULL);
    selftest_report("mkdir", rc == 0 && status == 200 && strcmp(body, "ok") == 0, NULL);

    // 2. the new folder lists as empty
    rc = selftest_request("/api/list?path=%2Fsdcard%2Ffstest", false, NULL, 0,
                          &status, body, sizeof(body), NULL, NULL);
    selftest_report("list empty folder", rc == 0 && status == 200 && strstr(body, "\"items\":[]"),
                    NULL);

    // 3. upload 4 KB of a known pattern
    const int total_bytes = 4096;
    char *payload = malloc(total_bytes);
    unsigned long expected = 0;
    if (!payload) {
        ESP_LOGE(TAG, "SELFTEST out of memory");
        return -1;
    }
    for (int i = 0; i < total_bytes; ++i) {
        payload[i] = (char)((i * 7 + 3) & 0xFF);
        expected += (unsigned char)payload[i];
    }
    rc = selftest_request("/api/upload?path=%2Fsdcard%2Ffstest&name=payload.bin", true,
                          payload, total_bytes, &status, body, sizeof(body), NULL, NULL);
    selftest_report("upload 4 KB", rc == 0 && status == 200 && strcmp(body, "ok") == 0, NULL);

    // 4. it shows up with the right size
    rc = selftest_request("/api/list?path=%2Fsdcard%2Ffstest", false, NULL, 0,
                          &status, body, sizeof(body), NULL, NULL);
    selftest_report("list uploaded file",
                    rc == 0 && status == 200 && strstr(body, "\"name\":\"payload.bin\"") &&
                        strstr(body, "\"size\":4096"), NULL);

    // 5. downloading returns exactly those bytes
    rc = selftest_request("/api/file?path=%2Fsdcard%2Ffstest%2Fpayload.bin", false, NULL, 0,
                          &status, NULL, 0, &length, &sum);
    char detail[64];
    snprintf(detail, sizeof(detail), "%u B sum=%lu/%lu", (unsigned)length, sum, expected);
    selftest_report("download matches",
                    rc == 0 && status == 200 && length == (size_t)total_bytes && sum == expected,
                    detail);

    // 6. rename, then the old name is gone and the new one is intact
    rc = selftest_request("/api/rename?path=%2Fsdcard%2Ffstest%2Fpayload.bin&name=payload2.bin",
                          true, "", 0, &status, body, sizeof(body), NULL, NULL);
    selftest_report("rename", rc == 0 && status == 200, NULL);

    rc = selftest_request("/api/file?path=%2Fsdcard%2Ffstest%2Fpayload.bin", false, NULL, 0,
                          &status, NULL, 0, &length, NULL);
    selftest_report("old name gone", rc == 0 && status == 404, NULL);

    rc = selftest_request("/api/file?path=%2Fsdcard%2Ffstest%2Fpayload2.bin", false, NULL, 0,
                          &status, NULL, 0, &length, &sum);
    selftest_report("renamed file intact",
                    rc == 0 && status == 200 && length == (size_t)total_bytes && sum == expected,
                    NULL);

    // 7. delete the file, then the folder
    rc = selftest_request("/api/delete?path=%2Fsdcard%2Ffstest%2Fpayload2.bin", true, "", 0,
                          &status, body, sizeof(body), NULL, NULL);
    selftest_report("delete file", rc == 0 && status == 200, NULL);

    rc = selftest_request("/api/delete?path=%2Fsdcard%2Ffstest", true, "", 0,
                          &status, body, sizeof(body), NULL, NULL);
    selftest_report("delete folder", rc == 0 && status == 200, NULL);

    rc = selftest_request("/api/list?path=%2Fsdcard%2Ffstest", false, NULL, 0,
                          &status, body, sizeof(body), NULL, NULL);
    selftest_report("folder gone", rc == 0 && status == 404, NULL);

    // 8. the guards: no walking out of the card, no deleting its root
    rc = selftest_request("/api/list?path=%2Fsdcard%2F..%2Fetc", false, NULL, 0,
                          &status, body, sizeof(body), NULL, NULL);
    selftest_report("refuse traversal", rc == 0 && status == 400, NULL);

    rc = selftest_request("/api/file?path=%2Fetc%2Fpasswd", false, NULL, 0,
                          &status, body, sizeof(body), NULL, NULL);
    selftest_report("refuse outside root", rc == 0 && status == 400, NULL);

    rc = selftest_request("/api/delete?path=%2Fsdcard", true, "", 0,
                          &status, body, sizeof(body), NULL, NULL);
    selftest_report("refuse root delete", rc == 0 && status == 400, NULL);

    // 9. the page itself and the card root still answer
    rc = selftest_request("/", false, NULL, 0, &status, body, sizeof(body), &length, NULL);
    selftest_report("serve page", rc == 0 && status == 200 && strstr(body, "<html"), NULL);

    rc = selftest_request("/api/list?path=%2Fsdcard", false, NULL, 0,
                          &status, body, sizeof(body), NULL, NULL);
    selftest_report("list card root", rc == 0 && status == 200 && strstr(body, "\"items\":["), NULL);

    // 10. what happens the moment the phone joins: the name has to resolve to
    // the device and the probe has to be sent to the page, or nothing opens.
    selftest_report("portal dns", selftest_dns(), NULL);
    char portal_body[160] = {0};
    int portal_code = selftest_portal(portal_body, sizeof(portal_body));
    bool portal_page = portal_code == 200 && strstr(portal_body, "<html") != NULL;
    char portal_detail[48];
    snprintf(portal_detail, sizeof(portal_detail), "code=%d page=%d", portal_code, portal_page);
    selftest_report("portal redirect", portal_page, portal_detail);

    free(payload);
    // The checks leave "删除 fstest" in the activity line, which then sits on
    // the page as if a phone had asked for it.
    activity[0] = 0;
    ESP_LOGI(TAG, "SELFTEST done failures=%d", selftest_failures);
    return selftest_failures;
}
