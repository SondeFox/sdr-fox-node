// SPDX-License-Identifier: MIT OR Apache-2.0
//
// rtl_tcp server on lwIP's raw API, same behaviour as the ESP32 build
// (firmware/main/rtltcp_server.c): one client at a time (another is refused
// while one streams), greeting "RTL0" + tuner unknown + gain count, 5-byte
// commands to the engine, cu8 from the engine's ring, a client that reads
// nothing for 15 s is dropped, and every close is abortive (RST: samples
// queued for a client that left are worthless, and a graceful close keeps
// them in RAM until lwIP gives up).
#include "rtltcp_srv.h"

#include <string.h>

#include "fox/rtltcp.h"
#include "hw.h"
#include "iqengine.h"
#include "log.h"
#include "lwip/tcp.h"

#define STALL_LIMIT_MS 15000u
#define MIN_WRITE 1024u

static struct tcp_pcb *s_listen;
static struct tcp_pcb *s_client;
static fox_rtltcp_parser_t s_parser;
static uint32_t s_progress_ms; // last time the client acknowledged data
static char s_peer[16];
static uint64_t s_sent;
static uint32_t s_clients;
static uint32_t s_write_fail;

static void emit(const fox_rtltcp_cmd_t *cmd, void *ctx)
{
    (void)ctx;
    log_printf("rtl_tcp: %s %ld", fox_rtltcp_cmd_name(cmd->id), (long)(int32_t)cmd->param);
    iqengine_command(cmd->id, cmd->param);
}

static void client_gone(const char *why)
{
    if (s_client) {
        char n64[21];
        log_printf("rtl_tcp: client %s %s after %s bytes", s_peer, why, u64s(s_sent, n64));
    }
    s_client = NULL;
    iqengine_client(false);
}

static void drop_client(const char *why)
{
    if (!s_client) {
        return;
    }
    struct tcp_pcb *pcb = s_client;
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_sent(pcb, NULL);
    tcp_err(pcb, NULL);
    tcp_poll(pcb, NULL, 0);
    client_gone(why);
    tcp_abort(pcb); // RST, frees the queue at once
}

static void on_err(void *arg, err_t err)
{
    (void)arg;
    (void)err;
    client_gone("reset"); // the pcb is already freed
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err)
{
    (void)arg;
    (void)err;
    if (!p) {
        drop_client("closed");
        return ERR_ABRT;
    }
    for (struct pbuf *q = p; q; q = q->next) {
        fox_rtltcp_feed(&s_parser, q->payload, q->len, emit, NULL);
    }
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static err_t on_sent(void *arg, struct tcp_pcb *pcb, u16_t len)
{
    (void)arg;
    (void)pcb;
    s_sent += len;
    s_progress_ms = hw_ms();
    return ERR_OK;
}

static err_t on_poll(void *arg, struct tcp_pcb *pcb)
{
    (void)arg;
    if (tcp_sndbuf(pcb) >= TCP_SND_BUF) {
        s_progress_ms = hw_ms(); // nothing outstanding: the client is not behind
    }
    if (s_client && hw_ms() - s_progress_ms > STALL_LIMIT_MS) {
        log_printf("rtl_tcp: client has not read anything for 15 s: dropping it");
        drop_client("dropped");
        return ERR_ABRT;
    }
    return ERR_OK;
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err)
{
    (void)arg;
    if (err != ERR_OK || !pcb) {
        return ERR_VAL;
    }
    if (s_client) {
        tcp_abort(pcb); // one client at a time
        return ERR_ABRT;
    }
    s_client = pcb;
    ++s_clients;
    s_sent = 0;
    s_progress_ms = hw_ms();
    fox_rtltcp_parser_reset(&s_parser);
    ip4addr_ntoa_r(ip_2_ip4(&pcb->remote_ip), s_peer, sizeof(s_peer));
    tcp_nagle_disable(pcb);
    tcp_setprio(pcb, TCP_PRIO_MAX);
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_err(pcb, on_err);
    tcp_poll(pcb, on_poll, 2); // every second
    uint8_t greet[FOX_RTLTCP_GREETING_LEN];
    fox_rtltcp_greeting(greet, FOX_RTLTCP_TUNER_UNKNOWN, iqengine_gain_count());
    tcp_write(pcb, greet, sizeof(greet), TCP_WRITE_FLAG_COPY);
    tcp_output(pcb);
    log_printf("rtl_tcp: client %s connected over USB", s_peer);
    iqengine_client(true);
    return ERR_OK;
}

void rtltcp_srv_init(void)
{
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (!pcb) return;
    if (tcp_bind(pcb, IP4_ADDR_ANY, FOX_RTLTCP_DEFAULT_PORT) != ERR_OK) {
        tcp_close(pcb);
        return;
    }
    s_listen = tcp_listen_with_backlog(pcb, 1);
    tcp_accept(s_listen, on_accept);
}

bool rtltcp_srv_poll(void)
{
    if (!s_client) {
        return false;
    }
    bool did = false;
    for (;;) {
        const uint8_t *p;
        size_t n = iqengine_peek(&p);
        const size_t room = tcp_sndbuf(s_client);
        if (n == 0 || room < MIN_WRITE || tcp_sndqueuelen(s_client) >= TCP_SND_QUEUELEN - 2) {
            break;
        }
        if (n > room) n = room;
        if (n > TCP_MSS * 4) n = TCP_MSS * 4;
        if (tcp_write(s_client, p, (u16_t)n, TCP_WRITE_FLAG_COPY) != ERR_OK) {
            ++s_write_fail;
            break;
        }
        iqengine_consume(n);
        did = true;
    }
    if (did) {
        tcp_output(s_client);
    }
    return did;
}

bool rtltcp_srv_client(char *peer, size_t cap, uint64_t *sent)
{
    if (s_client && peer) {
        strncpy(peer, s_peer, cap);
        peer[cap - 1] = 0;
    }
    if (sent) *sent = s_sent;
    return s_client != NULL;
}

uint32_t rtltcp_srv_write_failures(void)
{
    return s_write_fail;
}

void rtltcp_srv_kick(void)
{
    drop_client("dropped");
}
