// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Minimal DHCPv4 server for the USB link (RFC 2131/2132). One host is
// normal; four leases cover a phone and a computer swapping the cable.
// Offers 192.168.7.2-5 with mask /24 and a 60-minute lease, and deliberately
// no router and no DNS server: the host keeps its default route (cellular on
// a phone) and treats the link as local-only, as the W12's USB link does.
#include "dhcpd.h"

#include <stddef.h>
#include <string.h>

#include "hw.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"

#define N_LEASES 4
#define LEASE_S 3600u
#define FIRST_HOST 2

#define BOOTREQUEST 1
#define BOOTREPLY 2
#define DHCP_MAGIC 0x63825363u
enum { DISCOVER = 1, OFFER = 2, REQUEST = 3, DECLINE = 4, ACK = 5, NAK = 6, RELEASE = 7, INFORM = 8 };
enum {
    OPT_PAD = 0,
    OPT_MASK = 1,
    OPT_REQ_IP = 50,
    OPT_LEASE = 51,
    OPT_MSG_TYPE = 53,
    OPT_SERVER_ID = 54,
    OPT_RENEW = 58,
    OPT_REBIND = 59,
    OPT_END = 255,
};

typedef struct {
    uint8_t op, htype, hlen, hops;
    uint32_t xid;
    uint16_t secs, flags;
    uint32_t ciaddr, yiaddr, siaddr, giaddr;
    uint8_t chaddr[16];
    uint8_t sname[64];
    uint8_t file[128];
    uint32_t magic;
    uint8_t options[312];
} __attribute__((packed)) dhcp_msg_t;

typedef struct {
    uint8_t mac[6];
    bool used;
    uint32_t last_ms;
} lease_t;

static struct udp_pcb *s_pcb;
static struct netif *s_netif;
static lease_t s_leases[N_LEASES];

static uint32_t host_ip(int idx) // network byte order
{
    ip4_addr_t a;
    IP4_ADDR(&a, 192, 168, 7, FIRST_HOST + idx);
    return a.addr;
}

static int lease_for(const uint8_t mac[6], bool create)
{
    for (int i = 0; i < N_LEASES; ++i) {
        if (s_leases[i].used && !memcmp(s_leases[i].mac, mac, 6)) {
            return i;
        }
    }
    if (!create) {
        return -1;
    }
    int pick = -1;
    for (int i = 0; i < N_LEASES; ++i) {
        if (!s_leases[i].used) {
            pick = i;
            break;
        }
    }
    if (pick < 0) { // all taken: reuse the least recently seen
        pick = 0;
        for (int i = 1; i < N_LEASES; ++i) {
            if (hw_ms() - s_leases[i].last_ms > hw_ms() - s_leases[pick].last_ms) pick = i;
        }
    }
    memcpy(s_leases[pick].mac, mac, 6);
    s_leases[pick].used = true;
    return pick;
}

static const uint8_t *find_opt(const dhcp_msg_t *m, size_t optlen, uint8_t code, uint8_t *len)
{
    const uint8_t *p = m->options, *end = m->options + optlen;
    while (p < end) {
        const uint8_t c = *p++;
        if (c == OPT_PAD) continue;
        if (c == OPT_END || p >= end) break;
        const uint8_t l = *p++;
        if (p + l > end) break;
        if (c == code) {
            *len = l;
            return p;
        }
        p += l;
    }
    return NULL;
}

static uint8_t *put_opt(uint8_t *p, uint8_t code, uint8_t len, const void *data)
{
    *p++ = code;
    *p++ = len;
    memcpy(p, data, len);
    return p + len;
}

static uint8_t *put_u32(uint8_t *p, uint8_t code, uint32_t v)
{
    const uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    return put_opt(p, code, 4, b);
}

static void reply(const dhcp_msg_t *req, uint8_t type, uint32_t yiaddr)
{
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, sizeof(dhcp_msg_t), PBUF_RAM);
    if (!p) return;
    dhcp_msg_t *r = p->payload;
    memset(r, 0, sizeof(*r));
    r->op = BOOTREPLY;
    r->htype = 1;
    r->hlen = 6;
    r->xid = req->xid;
    r->flags = req->flags;
    r->yiaddr = yiaddr;
    r->siaddr = 0;
    memcpy(r->chaddr, req->chaddr, 16);
    r->magic = PP_HTONL(DHCP_MAGIC);
    uint8_t *o = r->options;
    o = put_opt(o, OPT_MSG_TYPE, 1, &type);
    const uint32_t sid = netif_ip4_addr(s_netif)->addr;
    o = put_opt(o, OPT_SERVER_ID, 4, &sid);
    if (type != NAK) {
        if (type != ACK || yiaddr) {
            o = put_u32(o, OPT_LEASE, LEASE_S);
            o = put_u32(o, OPT_RENEW, LEASE_S / 2);
            o = put_u32(o, OPT_REBIND, LEASE_S * 7 / 8);
        }
        const uint32_t mask = netif_ip4_netmask(s_netif)->addr;
        o = put_opt(o, OPT_MASK, 4, &mask);
        // No OPT_ROUTER (3) and no OPT_DNS (6), on purpose.
    }
    *o++ = OPT_END;
    // BOOTP minimum of 300 octets (RFC 1542 2.1); the zeros after END are pad.
    size_t len = (size_t)(o - (uint8_t *)r);
    if (len < 300) len = 300;
    pbuf_realloc(p, (u16_t)len);
    // The client has no address yet: broadcast (RFC 2131 4.1).
    udp_sendto_if(s_pcb, p, IP4_ADDR_BROADCAST, 68, s_netif);
    pbuf_free(p);
}

static void on_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    (void)arg;
    (void)pcb;
    (void)addr;
    (void)port;
    static dhcp_msg_t m;
    memset(&m, 0, sizeof(m));
    const u16_t n = pbuf_copy_partial(p, &m, sizeof(m), 0);
    pbuf_free(p);
    const size_t fixed = offsetof(dhcp_msg_t, options);
    if (n < fixed || m.op != BOOTREQUEST || m.hlen != 6 || m.magic != PP_HTONL(DHCP_MAGIC)) {
        return;
    }
    const size_t optlen = n - fixed;
    uint8_t l = 0;
    const uint8_t *t = find_opt(&m, optlen, OPT_MSG_TYPE, &l);
    if (!t || l != 1) {
        return;
    }
    switch (*t) {
    case DISCOVER: {
        const int i = lease_for(m.chaddr, true);
        s_leases[i].last_ms = hw_ms();
        reply(&m, OFFER, host_ip(i));
        break;
    }
    case REQUEST: {
        // Selecting/init-reboot carry option 50; renewing carries ciaddr.
        uint32_t want = m.ciaddr;
        const uint8_t *rq = find_opt(&m, optlen, OPT_REQ_IP, &l);
        if (rq && l == 4) memcpy(&want, rq, 4);
        const uint8_t *sid = find_opt(&m, optlen, OPT_SERVER_ID, &l);
        if (sid && l == 4 && memcmp(sid, &netif_ip4_addr(s_netif)->addr, 4)) {
            return; // the client chose another server
        }
        const int i = lease_for(m.chaddr, true);
        s_leases[i].last_ms = hw_ms();
        if (want == host_ip(i)) {
            reply(&m, ACK, want);
        } else {
            reply(&m, NAK, 0); // makes the client start over with DISCOVER
        }
        break;
    }
    case INFORM:
        reply(&m, ACK, 0);
        break;
    case RELEASE:
    case DECLINE: {
        const int i = lease_for(m.chaddr, false);
        if (i >= 0) s_leases[i].used = false;
        break;
    }
    default:
        break;
    }
}

void dhcpd_init(struct netif *netif)
{
    s_netif = netif;
    s_pcb = udp_new();
    if (!s_pcb) return;
    ip_set_option(s_pcb, SOF_BROADCAST);
    udp_bind(s_pcb, IP4_ADDR_ANY, 67);
    udp_recv(s_pcb, on_recv, NULL);
}

uint32_t dhcpd_leases(void)
{
    uint32_t n = 0;
    for (int i = 0; i < N_LEASES; ++i) n += s_leases[i].used;
    return n;
}
