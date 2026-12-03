// SPDX-License-Identifier: MIT OR Apache-2.0
//
// rtl_tcp server: one client at a time (like rtl_tcp). A sender task streams
// engine blocks; a reader task parses 5-byte commands and posts them to the
// engine. Both run on core 0 next to Wi-Fi and lwIP.
#include "rtltcp_server.h"

#include "net.h"

#include <string.h>

#include "engine.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "fox/rtltcp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "rtl_tcp";

static uint16_t s_port;
static volatile int s_client = -1;
static volatile uint8_t s_link;
// Guards s_client/s_link against rtltcp_server_kick(): the descriptor must
// not be closed (and reused by the next accept) between its check and
// shutdown().
static SemaphoreHandle_t s_sock_mu;
static volatile bool s_reader_alive;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static rtltcp_stats_t s_stats;

void rtltcp_server_stats(rtltcp_stats_t *out)
{
    taskENTER_CRITICAL(&s_mux);
    *out = s_stats;
    taskEXIT_CRITICAL(&s_mux);
}

static void on_cmd(const fox_rtltcp_cmd_t *cmd, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "cmd %s %ld", fox_rtltcp_cmd_name(cmd->id), (long)(int32_t)cmd->param);
    engine_rtltcp_command(cmd->id, cmd->param);
    taskENTER_CRITICAL(&s_mux);
    s_stats.commands++;
    taskEXIT_CRITICAL(&s_mux);
}

static void reader_task(void *arg)
{
    const int sock = (int)(intptr_t)arg;
    fox_rtltcp_parser_t p;
    fox_rtltcp_parser_reset(&p);
    uint8_t buf[64];
    for (;;) {
        int r = recv(sock, buf, sizeof(buf), 0);
        if (r <= 0) {
            if (r < 0) {
                ESP_LOGI(TAG, "recv: errno %d", errno);
            }
            break;
        }
        fox_rtltcp_feed(&p, buf, (size_t)r, on_cmd, NULL);
    }
    // No shutdown(SHUT_RDWR) here: it would queue a FIN behind up to 32 KB of
    // unsent samples and hand the connection to lwIP, so the abortive close
    // in listen_task could no longer free it (a client with a zero receive
    // window then kept it, and its internal RAM, indefinitely). The sender
    // sees s_reader_alive within its 1 s send timeout.
    s_reader_alive = false;
    vTaskDelete(NULL);
}

// A client that has read nothing for this long is gone or hung: drop it, so
// it neither holds the single client slot nor a full send queue forever.
#define STALL_LIMIT_US 15000000

static bool send_all(int sock, const uint8_t *data, size_t len)
{
    int64_t stuck_since = 0;
    while (len) {
        int w = send(sock, data, len, 0);
        if (w < 0) {
            if ((errno == EAGAIN || errno == EWOULDBLOCK) && s_reader_alive) {
                // SO_SNDTIMEO expired: keep trying while the client is there
                const int64_t now = esp_timer_get_time();
                if (!stuck_since) {
                    stuck_since = now;
                } else if (now - stuck_since > STALL_LIMIT_US) {
                    ESP_LOGW(TAG, "client has not read anything for 15 s: dropping it");
                    return false;
                }
                continue;
            }
            return false;
        }
        stuck_since = 0;
        data += w;
        len -= (size_t)w;
        if (!s_reader_alive) {
            return false;
        }
    }
    return true;
}

static void serve_client(int sock, const char *peer, uint8_t link)
{
    const frontend_t *fe = engine_frontend();
    uint8_t greet[FOX_RTLTCP_GREETING_LEN];
    // Honest tuner id: this is not an R820T, so report "unknown" with the
    // front end's own gain ladder size.
    fox_rtltcp_greeting(greet, FOX_RTLTCP_TUNER_UNKNOWN, fe->gain_count);
    // send_all() stops when the client is no longer alive, so mark it alive
    // before the greeting (the reader task does not exist yet).
    s_reader_alive = true;
    if (!send_all(sock, greet, sizeof(greet))) {
        s_reader_alive = false;
        ESP_LOGW(TAG, "greeting send failed: errno %d", errno);
        return;
    }

    if (xTaskCreatePinnedToCore(reader_task, "rtltcp_rx", 3072, (void *)(intptr_t)sock, 6, NULL, 0) != pdPASS) {
        return;
    }
    engine_set_client(true);
    taskENTER_CRITICAL(&s_mux);
    s_stats.connected = true;
    strncpy(s_stats.peer, peer, sizeof(s_stats.peer) - 1);
    s_stats.link = link;
    s_stats.sessions++;
    taskEXIT_CRITICAL(&s_mux);

    int64_t t0 = esp_timer_get_time();
    uint64_t window_bytes = 0;
    while (s_reader_alive) {
        engine_block_t *b = engine_take_block(pdMS_TO_TICKS(200));
        if (!b) {
            continue;
        }
        bool ok = send_all(sock, b->data, b->len);
        window_bytes += b->len;
        engine_return_block(b);
        if (!ok) {
            if (s_reader_alive) {
                ESP_LOGI(TAG, "send failed: errno %d", errno);
            }
            break;
        }
        int64_t now = esp_timer_get_time();
        if (now - t0 >= 1000000) {
            taskENTER_CRITICAL(&s_mux);
            s_stats.bytes_sent += window_bytes;
            s_stats.mbit_s = (float)(window_bytes * 8.0 / (double)(now - t0));
            taskEXIT_CRITICAL(&s_mux);
            window_bytes = 0;
            t0 = now;
        }
    }
    engine_set_client(false);
    taskENTER_CRITICAL(&s_mux);
    s_stats.connected = false;
    s_stats.mbit_s = 0;
    s_stats.link = RTLTCP_LINK_NONE;
    taskEXIT_CRITICAL(&s_mux);
    // Wake the reader (receive side only: the connection stays ours, so the
    // abortive close can free it) and wait for it to exit before the socket
    // is closed under it.
    shutdown(sock, SHUT_RD);
    for (int i = 0; i < 50 && s_reader_alive; ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void listen_task(void *arg)
{
    (void)arg;
    int ls = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(s_port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(ls, 1) != 0) {
        ESP_LOGE(TAG, "bind/listen on %u failed: errno %d", s_port, errno);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "listening on port %u", s_port);
    for (;;) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int sock = accept(ls, (struct sockaddr *)&peer, &plen);
        if (sock < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        char ip[24];
        inet_ntoa_r(peer.sin_addr, ip, sizeof(ip));
        // The local address says which interface the client came in on: the
        // USB network device is 192.168.7.0/24, everything else is the AP.
        struct sockaddr_in local;
        socklen_t llen = sizeof(local);
        uint8_t link = RTLTCP_LINK_WIFI;
        const bool have_local = getsockname(sock, (struct sockaddr *)&local, &llen) == 0;
        if (have_local && (ntohl(local.sin_addr.s_addr) & 0xFFFFFF00u) == 0xC0A80700u) {
            link = RTLTCP_LINK_USB;
        }
        // The stream is for the node's own networks (its access point and
        // USB), not for whoever shares the uplink's network.
        if (net_uplink_active() && !(have_local && net_local_is_own(ntohl(local.sin_addr.s_addr)))) {
            ESP_LOGW(TAG, "client %s refused: it came in over the uplink", ip);
            close(sock);
            continue;
        }
        ESP_LOGI(TAG, "client %s connected over %s", ip, link == RTLTCP_LINK_USB ? "USB" : "Wi-Fi");
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int keep = 1;
        setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &keep, sizeof(keep));
        xSemaphoreTake(s_sock_mu, portMAX_DELAY);
        s_link = link;
        s_client = sock;
        xSemaphoreGive(s_sock_mu);
        serve_client(sock, ip, link);
        xSemaphoreTake(s_sock_mu, portMAX_DELAY);
        s_client = -1;
        s_link = RTLTCP_LINK_NONE;
        // Abortive close: samples still queued for a client that has gone are
        // worthless, and a graceful close would keep up to TCP_SND_BUF (32 KB)
        // of internal RAM per closed connection until lwIP gives up on it. A
        // client that reconnects a few times at a rate the link cannot carry
        // ran the internal heap down to 5 KB that way.
        struct linger lg = {.l_onoff = 1, .l_linger = 0};
        setsockopt(sock, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
        close(sock);
        xSemaphoreGive(s_sock_mu);
        ESP_LOGI(TAG, "client %s gone", ip);
    }
}

void rtltcp_server_kick(uint8_t link)
{
    if (!s_sock_mu) {
        return;
    }
    bool kicked = false;
    xSemaphoreTake(s_sock_mu, portMAX_DELAY);
    if (s_client >= 0 && s_link == link) {
        shutdown(s_client, SHUT_RD); // wakes the reader; the sender follows within 1 s and the close aborts
        kicked = true;
    }
    xSemaphoreGive(s_sock_mu);
    if (kicked) {
        ESP_LOGI(TAG, "dropped the %s client: link going down", link == RTLTCP_LINK_USB ? "USB" : "Wi-Fi");
    }
}

esp_err_t rtltcp_server_start(uint16_t port)
{
    s_port = port;
    s_sock_mu = xSemaphoreCreateMutex();
    if (!s_sock_mu) {
        return ESP_ERR_NO_MEM;
    }
    return xTaskCreatePinnedToCore(listen_task, "rtltcp", 4096, NULL, 7, NULL, 0) == pdPASS
               ? ESP_OK
               : ESP_ERR_NO_MEM;
}
