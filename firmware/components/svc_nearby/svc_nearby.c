#include "svc_nearby.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "s3w_sha256.h"
#include "svc_wifi.h"

static const char *TAG = "svc_nearby";

#define DISCOVERY_GROUP "239.255.53.31"
#define DISCOVERY_PORT 53531
#define BRIDGE_PORT_DEFAULT 53533
#define FRAME_MAX (1024 * 1024)
#define IO_TIMEOUT_MS 250

typedef enum {
    CMD_OFFER_REPLY,
    CMD_SEND_FILE,
} command_kind_t;

typedef struct {
    command_kind_t kind;
    bool accept;
    char path[SVC_NEARBY_MAX_PATH];
    char peer_id[65];
} command_t;

typedef struct {
    portMUX_TYPE lock;
    bool started;
    svc_nearby_status_t status;
    int bridge_sock;
    int discovery_sock;
    char bridge_host[64];
    uint16_t bridge_port;
    char bridge_token[96];
    char pending_offer[65];
    char pending_sha256[65];
    char pending_path[SVC_NEARBY_MAX_PATH];
    uint64_t pending_size;
    QueueHandle_t commands;
    TaskHandle_t task;
} nearby_state_t;

static nearby_state_t s = {
    .lock = portMUX_INITIALIZER_UNLOCKED,
    .bridge_sock = -1,
    .discovery_sock = -1,
};

static void status_error(const char *text)
{
    portENTER_CRITICAL(&s.lock);
    strlcpy(s.status.last_error, text ? text : "Unknown error", sizeof s.status.last_error);
    portEXIT_CRITICAL(&s.lock);
    ESP_LOGW(TAG, "%s", text ? text : "Unknown error");
}

static bool send_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len) {
        const ssize_t n = send(fd, p, len, 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool recv_all(int fd, void *data, size_t len)
{
    uint8_t *p = data;
    while (len) {
        const ssize_t n = recv(fd, p, len, 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool send_json(int fd, cJSON *root)
{
    char *text = cJSON_PrintUnformatted(root);
    if (!text) {
        return false;
    }
    const size_t len = strlen(text);
    const uint32_t be = htonl((uint32_t)len);
    const bool ok = len <= FRAME_MAX && send_all(fd, &be, sizeof be) && send_all(fd, text, len);
    cJSON_free(text);
    return ok;
}

static cJSON *recv_json(int fd)
{
    uint32_t be = 0;
    if (!recv_all(fd, &be, sizeof be)) {
        return NULL;
    }
    const uint32_t len = ntohl(be);
    if (len == 0 || len > FRAME_MAX) {
        return NULL;
    }
    char *text = malloc((size_t)len + 1);
    if (!text || !recv_all(fd, text, len)) {
        free(text);
        return NULL;
    }
    text[len] = '\0';
    cJSON *root = cJSON_ParseWithLength(text, len);
    free(text);
    return root;
}

static bool send_bytes(int fd, FILE *file, uint64_t size)
{
    uint8_t buf[4096];
    while (size) {
        const size_t want = size > sizeof buf ? sizeof buf : (size_t)size;
        const size_t got = fread(buf, 1, want, file);
        if (got != want || !send_all(fd, buf, got)) {
            return false;
        }
        size -= got;
    }
    return true;
}

static bool recv_bytes(int fd, FILE *file, uint64_t size)
{
    uint8_t buf[4096];
    while (size) {
        const size_t want = size > sizeof buf ? sizeof buf : (size_t)size;
        if (!recv_all(fd, buf, want) || fwrite(buf, 1, want, file) != want) {
            return false;
        }
        size -= want;
    }
    return true;
}

static int connect_host(const char *host, uint16_t port)
{
    char port_text[8];
    snprintf(port_text, sizeof port_text, "%u", (unsigned)port);
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM, .ai_family = AF_INET};
    struct addrinfo *result = NULL;
    if (getaddrinfo(host, port_text, &hints, &result) != 0 || !result) {
        return -1;
    }
    int fd = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (fd >= 0 && connect(fd, result->ai_addr, result->ai_addrlen) != 0) {
        close(fd);
        fd = -1;
    }
    freeaddrinfo(result);
    return fd;
}

static void close_bridge(void)
{
    if (s.bridge_sock >= 0) {
        close(s.bridge_sock);
        s.bridge_sock = -1;
    }
    portENTER_CRITICAL(&s.lock);
    s.status.connected = false;
    portEXIT_CRITICAL(&s.lock);
}

static void update_bridge_from_packet(const char *text, const char *host)
{
    cJSON *root = cJSON_Parse(text);
    if (!root || !cJSON_IsNumber(cJSON_GetObjectItem(root, "tailswatch-bridge"))) {
        cJSON_Delete(root);
        return;
    }
    const cJSON *port = cJSON_GetObjectItem(root, "port");
    const cJSON *name = cJSON_GetObjectItem(root, "name");
    const cJSON *token = cJSON_GetObjectItem(root, "token");
    if (!cJSON_IsNumber(port) || port->valueint <= 0 || port->valueint > 65535) {
        cJSON_Delete(root);
        return;
    }
    portENTER_CRITICAL(&s.lock);
    strlcpy(s.bridge_host, host, sizeof s.bridge_host);
    s.bridge_port = (uint16_t)port->valueint;
    strlcpy(s.bridge_token, cJSON_IsString(token) ? token->valuestring : "", sizeof s.bridge_token);
    s.status.bridge_seen = true;
    strlcpy(s.status.bridge_name, cJSON_IsString(name) ? name->valuestring : "Luma bridge",
            sizeof s.status.bridge_name);
    portEXIT_CRITICAL(&s.lock);
    cJSON_Delete(root);
}

static void parse_peers(cJSON *root)
{
    cJSON *peers = cJSON_GetObjectItemCaseSensitive(root, "peers");
    if (!cJSON_IsArray(peers)) {
        return;
    }
    portENTER_CRITICAL(&s.lock);
    s.status.peer_count = 0;
    cJSON *peer = NULL;
    cJSON_ArrayForEach(peer, peers) {
        if (s.status.peer_count >= SVC_NEARBY_MAX_PEERS || !cJSON_IsObject(peer)) {
            break;
        }
        svc_nearby_peer_t *out = &s.status.peers[s.status.peer_count];
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(peer, "id");
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(peer, "name");
        if (!cJSON_IsString(id) || !cJSON_IsString(name)) {
            continue;
        }
        strlcpy(out->id, id->valuestring, sizeof out->id);
        strlcpy(out->name, name->valuestring, sizeof out->name);
        s.status.peer_count++;
    }
    portEXIT_CRITICAL(&s.lock);
}

static bool make_dirs(void)
{
    mkdir("/flash/Nearby", 0755);
    mkdir("/sd/Nearby", 0755);
    return true;
}

static void handle_incoming(cJSON *root)
{
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "t");
    if (!cJSON_IsString(type)) {
        return;
    }
    if (strcmp(type->valuestring, "peers") == 0) {
        parse_peers(root);
        return;
    }
    if (strcmp(type->valuestring, "offer") == 0) {
        const cJSON *offer = cJSON_GetObjectItemCaseSensitive(root, "offer");
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(root, "name");
        const cJSON *size = cJSON_GetObjectItemCaseSensitive(root, "size");
        const cJSON *sha = cJSON_GetObjectItemCaseSensitive(root, "sha256");
        if (!cJSON_IsString(offer) || !cJSON_IsString(name) || !cJSON_IsNumber(size) || !cJSON_IsString(sha)) {
            status_error("Nearby bridge sent an invalid offer");
            return;
        }
        portENTER_CRITICAL(&s.lock);
        strlcpy(s.pending_offer, offer->valuestring, sizeof s.pending_offer);
        strlcpy(s.pending_sha256, sha->valuestring, sizeof s.pending_sha256);
        strlcpy(s.status.pending_name, name->valuestring, sizeof s.status.pending_name);
        s.pending_size = (uint64_t)size->valuedouble;
        s.status.pending_size = s.pending_size;
        s.status.receiving = false;
        portEXIT_CRITICAL(&s.lock);
        ESP_LOGI(TAG, "incoming offer: %s (%llu bytes)", name->valuestring,
                 (unsigned long long)size->valuedouble);
        return;
    }
    if (strcmp(type->valuestring, "error") == 0) {
        const cJSON *message = cJSON_GetObjectItemCaseSensitive(root, "message");
        status_error(cJSON_IsString(message) ? message->valuestring : "Nearby bridge error");
    }
}

static bool start_discovery_socket(void)
{
    if (s.discovery_sock >= 0) {
        return true;
    }
    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        return false;
    }
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    struct sockaddr_in bind_addr = {.sin_family = AF_INET, .sin_port = htons(DISCOVERY_PORT),
                                    .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(fd, (struct sockaddr *)&bind_addr, sizeof bind_addr) < 0) {
        close(fd);
        return false;
    }
    struct ip_mreq group = {.imr_multiaddr.s_addr = inet_addr(DISCOVERY_GROUP),
                            .imr_interface.s_addr = htonl(INADDR_ANY)};
    if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof group) < 0) {
        close(fd);
        return false;
    }
    s.discovery_sock = fd;
    return true;
}

static void discover(void)
{
    if (!start_discovery_socket()) {
        return;
    }
    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(s.discovery_sock, &read_set);
    struct timeval timeout = {.tv_sec = 0, .tv_usec = 0};
    if (select(s.discovery_sock + 1, &read_set, NULL, NULL, &timeout) <= 0) {
        return;
    }
    char buf[512];
    struct sockaddr_in from = {0};
    socklen_t from_len = sizeof from;
    const ssize_t got = recvfrom(s.discovery_sock, buf, sizeof buf - 1, 0,
                                 (struct sockaddr *)&from, &from_len);
    if (got <= 0) {
        return;
    }
    buf[got] = '\0';
    char host[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, &from.sin_addr, host, sizeof host);
    update_bridge_from_packet(buf, host);
}

static bool connect_bridge(void)
{
    char host[64];
    uint16_t port;
    char token[96];
    portENTER_CRITICAL(&s.lock);
    strlcpy(host, s.bridge_host, sizeof host);
    port = s.bridge_port ? s.bridge_port : BRIDGE_PORT_DEFAULT;
    strlcpy(token, s.bridge_token, sizeof token);
    portEXIT_CRITICAL(&s.lock);
    if (!host[0]) {
        return false;
    }
    const int fd = connect_host(host, port);
    if (fd < 0) {
        return false;
    }
    struct timeval timeout = {.tv_sec = 0, .tv_usec = IO_TIMEOUT_MS * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    cJSON *hello = cJSON_CreateObject();
    cJSON_AddStringToObject(hello, "t", "hello");
    cJSON_AddNumberToObject(hello, "v", 1);
    cJSON_AddStringToObject(hello, "name", "TailsWatch+");
    cJSON_AddStringToObject(hello, "kind", "watch");
    cJSON_AddStringToObject(hello, "token", token);
    const bool ok = send_json(fd, hello);
    cJSON_Delete(hello);
    if (!ok) {
        close(fd);
        return false;
    }
    s.bridge_sock = fd;
    portENTER_CRITICAL(&s.lock);
    s.status.connected = true;
    portEXIT_CRITICAL(&s.lock);
    ESP_LOGI(TAG, "connected to Luma bridge %s:%u", host, (unsigned)port);
    return true;
}

static bool send_reply(bool accept)
{
    cJSON *reply = cJSON_CreateObject();
    cJSON_AddStringToObject(reply, "t", "answer");
    cJSON_AddStringToObject(reply, "offer", s.pending_offer);
    cJSON_AddStringToObject(reply, "decision", accept ? "accept" : "decline");
    const bool ok = send_json(s.bridge_sock, reply);
    cJSON_Delete(reply);
    return ok;
}

static bool receive_offer_data(void)
{
    make_dirs();
    char name[SVC_NEARBY_MAX_NAME];
    char expected[65];
    char path[SVC_NEARBY_MAX_PATH];
    uint64_t size;
    portENTER_CRITICAL(&s.lock);
    strlcpy(name, s.status.pending_name, sizeof name);
    strlcpy(expected, s.pending_sha256, sizeof expected);
    size = s.pending_size;
    snprintf(path, sizeof path, "/flash/Nearby/%s", name);
    strlcpy(s.pending_path, path, sizeof s.pending_path);
    s.status.receiving = true;
    portEXIT_CRITICAL(&s.lock);
    if (strstr(name, "..") || strchr(name, '/') || strchr(name, '\\') || strchr(name, ':')) {
        status_error("Rejected unsafe Nearby filename");
        return false;
    }
    FILE *file = fopen(path, "wb");
    cJSON *item = recv_json(s.bridge_sock);
    const cJSON *item_size = item ? cJSON_GetObjectItemCaseSensitive(item, "size") : NULL;
    const cJSON *item_name = item ? cJSON_GetObjectItemCaseSensitive(item, "name") : NULL;
    const cJSON *item_sha = item ? cJSON_GetObjectItemCaseSensitive(item, "sha256") : NULL;
    const bool valid_item = item && cJSON_IsNumber(item_size) && cJSON_IsString(item_name) &&
                            cJSON_IsString(item_sha) && (uint64_t)item_size->valuedouble == size &&
                            strcmp(item_sha->valuestring, expected) == 0;
    if (!file || !valid_item || !recv_bytes(s.bridge_sock, file, size)) {
        cJSON_Delete(item);
        if (file) fclose(file);
        status_error("Nearby download failed");
        return false;
    }
    cJSON_Delete(item);
    fclose(file);
    FILE *check = fopen(path, "rb");
    if (!check) {
        status_error("Nearby file could not be verified");
        return false;
    }
    s3w_sha256_t hash;
    s3w_sha256_init(&hash);
    uint8_t buf[4096];
    size_t got;
    while ((got = fread(buf, 1, sizeof buf, check)) > 0) s3w_sha256_update(&hash, buf, got);
    fclose(check);
    uint8_t digest[S3W_SHA256_LEN];
    s3w_sha256_final(&hash, digest);
    char hex[65];
    for (size_t i = 0; i < sizeof digest; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    if (strcmp(hex, expected) != 0) {
        unlink(path);
        status_error("Nearby file integrity check failed");
        return false;
    }
    cJSON *receipt = cJSON_CreateObject();
    cJSON_AddStringToObject(receipt, "t", "receipt");
    cJSON_AddStringToObject(receipt, "offer", s.pending_offer);
    cJSON_AddStringToObject(receipt, "status", "saved");
    cJSON_AddStringToObject(receipt, "path", path);
    const bool ok = send_json(s.bridge_sock, receipt);
    cJSON_Delete(receipt);
    portENTER_CRITICAL(&s.lock);
    s.status.receiving = false;
    s.status.pending_name[0] = '\0';
    s.status.received_files++;
    portEXIT_CRITICAL(&s.lock);
    return ok;
}

static bool send_file(const command_t *command)
{
    FILE *file = fopen(command->path, "rb");
    if (!file) {
        status_error("Nearby file could not be opened");
        return false;
    }
    struct stat st;
    if (fstat(fileno(file), &st) != 0 || st.st_size < 0) {
        fclose(file);
        status_error("Nearby file size could not be read");
        return false;
    }
    s3w_sha256_t hash;
    s3w_sha256_init(&hash);
    uint8_t buf[4096];
    size_t got;
    while ((got = fread(buf, 1, sizeof buf, file)) > 0) s3w_sha256_update(&hash, buf, got);
    uint8_t digest[S3W_SHA256_LEN];
    s3w_sha256_final(&hash, digest);
    char hex[65];
    for (size_t i = 0; i < sizeof digest; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    const char *name = strrchr(command->path, '/');
    name = name ? name + 1 : command->path;
    cJSON *send = cJSON_CreateObject();
    cJSON_AddStringToObject(send, "t", "send");
    cJSON_AddStringToObject(send, "peer", command->peer_id);
    cJSON_AddStringToObject(send, "name", name);
    cJSON_AddNumberToObject(send, "size", (double)st.st_size);
    cJSON_AddStringToObject(send, "sha256", hex);
    if (!send_json(s.bridge_sock, send)) {
        cJSON_Delete(send); fclose(file); return false;
    }
    cJSON_Delete(send);
    cJSON *ready = recv_json(s.bridge_sock);
    const bool allowed = ready && cJSON_IsString(cJSON_GetObjectItem(ready, "t")) &&
                         strcmp(cJSON_GetObjectItem(ready, "t")->valuestring, "send-ready") == 0;
    cJSON_Delete(ready);
    if (!allowed) {
        fclose(file);
        status_error("Nearby bridge did not accept the transfer");
        return false;
    }
    rewind(file);
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "t", "item");
    cJSON_AddStringToObject(item, "name", name);
    cJSON_AddNumberToObject(item, "size", (double)st.st_size);
    cJSON_AddStringToObject(item, "sha256", hex);
    const bool ok = send_json(s.bridge_sock, item) && send_bytes(s.bridge_sock, file, st.st_size);
    cJSON_Delete(item);
    fclose(file);
    if (!ok) {
        status_error("Nearby upload failed");
        return false;
    }
    cJSON *receipt = recv_json(s.bridge_sock);
    const bool saved = receipt && cJSON_IsString(cJSON_GetObjectItem(receipt, "status")) &&
                       strcmp(cJSON_GetObjectItem(receipt, "status")->valuestring, "saved") == 0;
    cJSON_Delete(receipt);
    portENTER_CRITICAL(&s.lock);
    s.status.sending = false;
    if (saved) s.status.sent_files++;
    portEXIT_CRITICAL(&s.lock);
    if (!saved) status_error("Nearby recipient did not save the file");
    return saved;
}

static void nearby_task(void *arg)
{
    (void)arg;
    TickType_t next_discovery = 0;
    for (;;) {
        svc_wifi_status_t wifi;
        svc_wifi_get(&wifi);
        if (wifi.state != SVC_WIFI_CONNECTED) {
            close_bridge();
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (xTaskGetTickCount() >= next_discovery) {
            discover();
            next_discovery = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
        }
        if (s.bridge_sock < 0 && s.bridge_host[0]) {
            connect_bridge();
        }
        command_t command;
        while (s.bridge_sock >= 0 && xQueueReceive(s.commands, &command, 0) == pdTRUE) {
            if (command.kind == CMD_OFFER_REPLY) {
                if (!send_reply(command.accept)) close_bridge();
                if (command.accept) receive_offer_data();
                else {
                    portENTER_CRITICAL(&s.lock);
                    s.status.pending_name[0] = '\0';
                    portEXIT_CRITICAL(&s.lock);
                }
            } else if (command.kind == CMD_SEND_FILE) {
                portENTER_CRITICAL(&s.lock);
                s.status.sending = true;
                portEXIT_CRITICAL(&s.lock);
                send_file(&command);
            }
        }
        if (s.bridge_sock >= 0) {
            fd_set set;
            FD_ZERO(&set); FD_SET(s.bridge_sock, &set);
            struct timeval tv = {.tv_sec = 0, .tv_usec = 1000};
            if (select(s.bridge_sock + 1, &set, NULL, NULL, &tv) > 0) {
                cJSON *root = recv_json(s.bridge_sock);
                if (!root) close_bridge();
                else { handle_incoming(root); cJSON_Delete(root); }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

esp_err_t svc_nearby_start(void)
{
    if (s.started) return ESP_OK;
    s.commands = xQueueCreate(4, sizeof(command_t));
    if (!s.commands) return ESP_ERR_NO_MEM;
    s.started = true;
    xTaskCreate(nearby_task, "svc_nearby", 8192, NULL, 4, &s.task);
    return s.task ? ESP_OK : ESP_ERR_NO_MEM;
}

void svc_nearby_get(svc_nearby_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s.lock);
    *out = s.status;
    portEXIT_CRITICAL(&s.lock);
}

esp_err_t svc_nearby_offer_reply(bool accept)
{
    if (!s.started || !s.commands) return ESP_ERR_INVALID_STATE;
    command_t command = {.kind = CMD_OFFER_REPLY, .accept = accept};
    return xQueueSend(s.commands, &command, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t svc_nearby_send_file(const char *path, const char *peer_id)
{
    if (!path || !peer_id || !path[0] || !peer_id[0]) return ESP_ERR_INVALID_ARG;
    if (strncmp(path, "/flash/Nearby/", 13) != 0 && strncmp(path, "/sd/Nearby/", 11) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    command_t command = {.kind = CMD_SEND_FILE};
    strlcpy(command.path, path, sizeof command.path);
    strlcpy(command.peer_id, peer_id, sizeof command.peer_id);
    return xQueueSend(s.commands, &command, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}
