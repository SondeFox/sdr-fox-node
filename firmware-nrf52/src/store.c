// SPDX-License-Identifier: MIT OR Apache-2.0
#include "store.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "log.h"
#include "settings_rules.h"

#ifdef HOST_TEST
// host_test/: the page is a RAM array with flash semantics (erase to 0xFF,
// writes can only clear bits).
extern uint8_t host_flash_page[4096];
#define PAGE_ADDR ((uintptr_t)host_flash_page)
#else
#include "nrf.h"
#define PAGE_ADDR 0xEC000u
#endif
#define PAGE_SIZE 4096u
#define REC_MAGIC_V1 0x31584653u // "SFX1": node_settings_t only
#define REC_MAGIC 0x32584653u    // "SFX2": node_settings_t + x1_settings_t

typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint32_t crc;
    uint32_t len;
    node_settings_t s;
} record_v1_t;

typedef struct {
    uint32_t magic;
    uint32_t seq;
    uint32_t crc; // over s and x
    uint32_t len; // sizeof s + sizeof x
    node_settings_t s;
    x1_settings_t x;
} record_t;
_Static_assert(sizeof(record_v1_t) % 4 == 0 && sizeof(record_t) % 4 == 0, "word-sized records");
_Static_assert(offsetof(record_t, x) == offsetof(record_t, s) + sizeof(node_settings_t), "s and x contiguous");
#define N_RECORDS (PAGE_SIZE / sizeof(record_t))

static node_settings_t s_cur, s_boot;
static x1_settings_t s_x;
static uint32_t s_seq;
static int s_next_slot; // -1: page must be erased before the next write

static uint32_t crc32(const void *data, size_t n)
{
    const uint8_t *p = data;
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

static void defaults(node_settings_t *s)
{
    memset(s, 0, sizeof(*s));
    s->version = SETTINGS_VERSION;
    s->frontend = FRONTEND_LR2021;
    s->listen_mode = LISTEN_FOLLOW;
    s->afc = 1;
    s->noise = 6;
    s->iq_shift = 255;        // automatic digital gain
    s->ap_channel = 6;        // unused (no Wi-Fi), but must pass the shared range check
    s->lr_gain_step = 12;
    s->usb_mode = USB_MODE_NETWORK;
    s->ap_enabled = 0;        // no Wi-Fi on this board: USB is the link
    s->screen_off = 6;
    s->fixed_hz = 403000000u;
}

#ifdef HOST_TEST
static void flash_erase(void)
{
    memset(host_flash_page, 0xFF, PAGE_SIZE);
}

static void flash_write(uintptr_t addr, const void *src, size_t len)
{
    const uint8_t *s = src;
    uint8_t *d = (uint8_t *)addr;
    for (size_t i = 0; i < len; ++i) d[i] &= s[i];
}
#else
static void nvmc_wait(void)
{
    while (!NRF_NVMC->READY) {
    }
}

// The instruction cache is turned off around NVMC writes and back on after
// (it is invalidated when re-enabled).
static void cache_off(void)
{
    NRF_NVMC->ICACHECNF = 0;
}

static void cache_on(void)
{
    NRF_NVMC->ICACHECNF = NVMC_ICACHECNF_CACHEEN_Enabled << NVMC_ICACHECNF_CACHEEN_Pos;
}

static void flash_erase(void)
{
    cache_off();
    NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Een << NVMC_CONFIG_WEN_Pos;
    nvmc_wait();
    NRF_NVMC->ERASEPAGE = PAGE_ADDR;
    nvmc_wait();
    NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Ren << NVMC_CONFIG_WEN_Pos;
    nvmc_wait();
    cache_on();
}

static void flash_write(uintptr_t addr, const void *src, size_t len)
{
    const uint32_t *w = src;
    cache_off();
    NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Wen << NVMC_CONFIG_WEN_Pos;
    nvmc_wait();
    for (size_t i = 0; i < len / 4; ++i) {
        ((volatile uint32_t *)addr)[i] = w[i];
        nvmc_wait();
    }
    NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Ren << NVMC_CONFIG_WEN_Pos;
    nvmc_wait();
    cache_on();
}
#endif

void store_init(void)
{
    defaults(&s_cur);
    memset(&s_x, 0, sizeof(s_x));
    s_next_slot = -1;
    // A page of "SFX1" records (firmware before x1_settings_t) is read with
    // its own stride, and rewritten as "SFX2" on the next save.
    const bool v1 = *(const uint32_t *)PAGE_ADDR == REC_MAGIC_V1;
    const uint32_t magic = v1 ? REC_MAGIC_V1 : REC_MAGIC;
    const size_t stride = v1 ? sizeof(record_v1_t) : sizeof(record_t);
    const int n_rec = (int)(PAGE_SIZE / stride);
    bool found = false;
    int slot = 0;
    for (; slot < n_rec; ++slot) {
        const uint8_t *base = (const uint8_t *)PAGE_ADDR + (size_t)slot * stride;
        const record_t *r = (const record_t *)base; // header and s are common to both
        if (r->magic == 0xFFFFFFFFu) {
            break; // erased: records end here
        }
        if (r->magic != magic) {
            slot = -1; // not our page (e.g. what Meshtastic left): erase on first save
            break;
        }
        const size_t body = v1 ? sizeof(node_settings_t) : sizeof(node_settings_t) + sizeof(x1_settings_t);
        if (r->len == body && r->crc == crc32(&r->s, body)) {
            node_settings_t s = r->s;
            if (settings_migrate(&s, sizeof(s), 6)) {
                s_cur = s;
                if (!v1) s_x = r->x;
                s_seq = r->seq;
                found = true;
            }
        }
    }
    if (!v1 && slot >= 0 && slot < n_rec) {
        // The rest of the page must be erased for appends to work.
        bool clean = true;
        for (const uint32_t *w = (const uint32_t *)(PAGE_ADDR + (size_t)slot * stride);
             w < (const uint32_t *)(PAGE_ADDR + PAGE_SIZE); ++w) {
            if (*w != 0xFFFFFFFFu) {
                clean = false;
                break;
            }
        }
        s_next_slot = clean ? slot : -1;
    }
    if (s_x.gps > 1) s_x.gps = 0;
    memset(s_x.reserved, 0, sizeof(s_x.reserved));
    // Board limits on whatever was stored.
    if (s_cur.frontend != FRONTEND_LR2021 && s_cur.frontend != FRONTEND_TESTGEN_IQ) {
        s_cur.frontend = FRONTEND_LR2021;
    }
    s_cur.ap_enabled = 0;
    s_cur.usb_mode = USB_MODE_NETWORK;
    s_boot = s_cur;
    log_printf("settings: %s (seq %lu%s), gps %s", found ? "loaded" : "defaults", (unsigned long)s_seq,
               v1 && found ? ", old format" : "", s_x.gps ? "on" : "off");
}

void store_get(node_settings_t *out)
{
    *out = s_cur;
}

void store_boot(node_settings_t *out)
{
    *out = s_boot;
}

void store_get_x1(x1_settings_t *out)
{
    *out = s_x;
}

// Appends a record of (s, x); RAM changes only after the write is verified.
static int write_record(const node_settings_t *s, const x1_settings_t *x)
{
    record_t r;
    memset(&r, 0, sizeof(r));
    r.magic = REC_MAGIC;
    r.seq = s_seq + 1;
    r.len = sizeof(node_settings_t) + sizeof(x1_settings_t);
    r.s = *s;
    r.s.version = SETTINGS_VERSION;
    r.x = *x;
    r.crc = crc32(&r.s, r.len);
    if (s_next_slot < 0 || s_next_slot >= (int)N_RECORDS) {
        flash_erase();
        s_next_slot = 0;
    }
    const uintptr_t addr = PAGE_ADDR + (uintptr_t)s_next_slot * sizeof(record_t);
    flash_write(addr, &r, sizeof(r));
    if (memcmp((const void *)addr, &r, sizeof(r))) {
        s_next_slot = -1;
        return 500;
    }
    ++s_next_slot;
    s_seq = r.seq;
    s_cur = r.s;
    s_x = r.x;
    return 0;
}

int store_put_x1(const x1_settings_t *next)
{
    if (next->gps > 1 || next->reserved[0] || next->reserved[1] || next->reserved[2]) {
        return 400;
    }
    if (!memcmp(next, &s_x, sizeof(*next))) {
        return 0;
    }
    return write_record(&s_cur, next);
}

int store_put(const node_settings_t *next)
{
    // This board: LR2021 or the IQ test generator; no Wi-Fi; USB stays a
    // network device (it is the only link).
    if ((next->frontend != FRONTEND_LR2021 && next->frontend != FRONTEND_TESTGEN_IQ) || next->ap_enabled != 0 ||
        next->lr_gain_step > 13 || (next->iq_shift > 12 && next->iq_shift != 255)) {
        return 400;
    }
    switch (settings_validate(next, &s_cur, true, true)) {
    case SETTINGS_OK: break;
    case SETTINGS_NO_LINK: return 409;
    default: return 400;
    }
    if (!memcmp(next, &s_cur, sizeof(*next))) {
        return 0;
    }
    return write_record(next, &s_x);
}
