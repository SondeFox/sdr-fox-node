// SPDX-License-Identifier: Apache-2.0
//
// The SondeHub record (sondehub_record.h).
//
// Three owners:
//  - the uploader task feeds the record's queue (offer, tick), splits each
//    bundle into entries and appends them to the sondes' stages in PSRAM;
//  - the "shrec" task owns the flash: it mounts the file system, writes the
//    stages out, reads records back for the web server, deletes. Its stack is
//    in internal RAM, as flash access requires (the uploader's is in PSRAM);
//  - the web server's task reads the table and asks the "shrec" task for
//    work.
// The table and the settings are under g_mu; flash is touched only by the
// "shrec" task, without g_mu held (a write can take a while).
#include "sondehub_record.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <new>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

namespace foxnode_record {

namespace {

const char *TAG = "sh_record";

constexpr const char *kBase = "/rec";
constexpr const char *kLabel = "sondelog";
constexpr const char *kPlaceholderCallsign = "N0CALL";
constexpr uint32_t kCfgVersion = 1;
constexpr size_t kQueueCap = 256;
constexpr size_t kBundleCap = kQueueCap * 1024 + 16; // as the uploader's bundle
constexpr int kMaxSondes = 32;
constexpr size_t kKeyMax = 25;            // file names: "/" + key + ".ndj" within SPIFFS's 32
constexpr size_t kStageCap = 160 * 1024;  // per sonde, PSRAM: several minutes of one sonde
constexpr size_t kStageSaveAt = 128 * 1024; // a stage this full is written out at once
constexpr int64_t kQuietUs = 30ll * 1000000; // a sonde not heard for this long is written out
constexpr int64_t kFlushMs = sh::kBatchWindowMs;
constexpr uint32_t kStack = 6144; // mount and scan left 1.3 KB of 4 KB
constexpr int kFlashFullPct = 90; // a write that would fill the partition beyond this is refused

using Queue = sh::StaticUploadSync<kQueueCap>;

struct Settings {
    uint32_t version = kCfgVersion;
    uint8_t enabled = 0;
    uint8_t pad[3] = {};
    uint32_t max_kb = 1536; // per sonde: about 50 minutes of an RS41
    uint32_t save_s = 300; // flash write interval: each write costs the LR2021 about one FIFO overflow
};

struct Sonde {
    bool used = false;
    bool full = false;        // reached max_kb (or the flash filled): nothing more is added
    char key[kKeyMax] = {0};  // serial, or an amateur payload's callsign; also the file name
    char type[16] = {0};
    char first[32] = {0}, last[32] = {0}; // "datetime" of the first and the last entry
    uint32_t saved_entries = 0, saved_bytes = 0;
    char *stage = nullptr;    // PSRAM, kStageCap, made when first needed
    uint32_t stage_len = 0, stage_entries = 0;
    uint32_t dropped = 0;     // entries lost: the stage was full
    int64_t last_add_us = 0;
};

struct Export {
    const char *key;
    char *buf;
    size_t len;
    esp_err_t err;
    SemaphoreHandle_t done;
};

SemaphoreHandle_t g_mu;
Settings g_cfg;
Sonde *g_sondes; // kMaxSondes, in PSRAM
// Range-for over the table.
struct Table {
    Sonde *begin() const { return g_sondes; }
    Sonde *end() const { return g_sondes + kMaxSondes; }
};
TaskHandle_t g_task;
sh::Identity g_id;
bool g_id_placeholder;
sh::QueueConfig g_qc;

// Flash state (written by the shrec task under g_mu).
bool g_mounted;
char g_fs_err[48];
size_t g_fs_total, g_fs_used;

// Requests to the shrec task (g_mu).
bool g_req_save, g_req_clear;
char g_req_delete[kKeyMax];
Export *g_req_export;

// Counters (g_mu).
struct Stats {
    uint32_t offered = 0, admitted = 0, batches = 0, entries = 0;
    const char *last_skip = nullptr;
    uint32_t saves = 0, save_ms_last = 0, save_ms_max = 0, write_errors = 0;
    uint32_t saved_bytes_last = 0;
    uint32_t stack_free = 0;
    bool callsign_placeholder = false;
} g_st;

// Owned by the uploader task.
Queue *g_queue;
char *g_bundle;
int64_t g_next_flush;
bool g_was_enabled;

void lock() { xSemaphoreTake(g_mu, portMAX_DELAY); }
void unlock() { xSemaphoreGive(g_mu); }

void load_settings()
{
    nvs_handle_t h;
    if (nvs_open("foxnode", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    Settings tmp;
    size_t len = sizeof(tmp);
    if (nvs_get_blob(h, "shrec", &tmp, &len) == ESP_OK && len == sizeof(tmp) && tmp.version == kCfgVersion) {
        g_cfg = tmp;
    }
    nvs_close(h);
}

esp_err_t save_settings(const Settings &c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("foxnode", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, "shrec", &c, sizeof(c));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

// ------------------------------------------------------------ entries

// The text value of "name" at the top level of one entry (the library writes
// `"name":"v"` or, for amateur entries, `"name": "v"`). False: not there.
bool field(const char *e, size_t n, const char *name, char *out, size_t cap)
{
    char pat[24];
    const int pl = snprintf(pat, sizeof(pat), "\"%s\"", name);
    for (size_t i = 0; i + (size_t)pl < n; ++i) {
        if (memcmp(e + i, pat, (size_t)pl)) {
            continue;
        }
        size_t j = i + (size_t)pl;
        while (j < n && e[j] == ' ') {
            ++j;
        }
        if (j >= n || e[j] != ':') {
            continue; // a value that happens to read "name"
        }
        ++j;
        while (j < n && e[j] == ' ') {
            ++j;
        }
        if (j >= n || e[j] != '"') {
            return false;
        }
        ++j;
        size_t k = 0;
        while (j < n && e[j] != '"' && e[j] != '\\' && k + 1 < cap) {
            out[k++] = e[j++];
        }
        out[k] = 0;
        return k > 0;
    }
    return false;
}

// The file name for a sonde: its key with anything but letters, digits, '-'
// and '_' made '_'.
void key_of(const char *id, char *key)
{
    size_t k = 0;
    for (; id[k] && k + 1 < kKeyMax; ++k) {
        const char c = id[k];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
                        c == '_';
        key[k] = ok ? c : '_';
    }
    key[k] = 0;
}

Sonde *find(const char *key)
{
    for (Sonde &s : Table{}) {
        if (s.used && !strcmp(s.key, key)) {
            return &s;
        }
    }
    return nullptr;
}

Sonde *find_or_add(const char *key)
{
    if (Sonde *s = find(key)) {
        return s;
    }
    for (Sonde &s : Table{}) {
        if (!s.used) {
            s = Sonde{};
            s.used = true;
            snprintf(s.key, sizeof(s.key), "%s", key);
            return &s;
        }
    }
    return nullptr;
}

// One entry of a bundle into its sonde's stage (g_mu held).
void add_entry(const char *e, size_t n)
{
    char id[40], key[kKeyMax];
    if (!field(e, n, "serial", id, sizeof(id)) && !field(e, n, "payload_callsign", id, sizeof(id))) {
        snprintf(id, sizeof(id), "unknown");
    }
    key_of(id, key);
    Sonde *s = find_or_add(key);
    if (!s) {
        g_st.last_skip = "too_many_sondes";
        return;
    }
    if (!s->type[0] && !field(e, n, "type", s->type, sizeof(s->type))) {
        snprintf(s->type, sizeof(s->type), "amateur");
    }
    if (s->full) {
        return;
    }
    if ((size_t)s->saved_bytes + s->stage_len + n + 1 > (size_t)g_cfg.max_kb * 1024) {
        s->full = true;
        return;
    }
    if (!s->stage) {
        s->stage = static_cast<char *>(heap_caps_malloc(kStageCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (!s->stage || s->stage_len + n + 1 > kStageCap) {
        ++s->dropped;
        return;
    }
    memcpy(s->stage + s->stage_len, e, n);
    s->stage[s->stage_len + n] = '\n'; // one entry per line: the library writes none inside one
    s->stage_len += (uint32_t)n + 1;
    ++s->stage_entries;
    ++g_st.entries;
    s->last_add_us = esp_timer_get_time();
    char dt[32];
    if (field(e, n, "datetime", dt, sizeof(dt))) {
        if (!s->first[0]) {
            snprintf(s->first, sizeof(s->first), "%s", dt);
        }
        snprintf(s->last, sizeof(s->last), "%s", dt);
    }
}

// "[{...},{...}]" into its entries (g_mu held). The library's JSON is
// well-formed; strings are skipped so that braces in them do not count.
void split(const char *b, size_t n)
{
    int depth = 0;
    bool str = false, esc = false;
    size_t start = 0;
    for (size_t i = 0; i < n; ++i) {
        const char c = b[i];
        if (str) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == '"') {
                str = false;
            }
            continue;
        }
        if (c == '"') {
            str = true;
        } else if (c == '{' || c == '[') {
            if (c == '{' && depth == 1) {
                start = i;
            }
            ++depth;
        } else if (c == '}' || c == ']') {
            --depth;
            if (c == '}' && depth == 1) {
                add_entry(b + start, i + 1 - start);
            }
        }
    }
}

sh::Station record_station(const sh::Station &st)
{
    sh::Station s = st;
    const bool placeholder = !sh::callsign_valid(s.callsign);
    if (placeholder) {
        sh::set_text(s.callsign, kPlaceholderCallsign);
    }
    g_st.callsign_placeholder = placeholder; // a flag: torn reads do no harm
    s.upload_enabled = true;
    return s;
}

// ------------------------------------------------------------ flash

void path_of(const char *key, char *out, size_t cap) { snprintf(out, cap, "%s/%s.ndj", kBase, key); }

void fs_info()
{
    size_t total = 0, used = 0;
    if (esp_spiffs_info(kLabel, &total, &used) == ESP_OK) {
        lock();
        g_fs_total = total;
        g_fs_used = used;
        unlock();
    }
}

// What is on flash already, into the table.
void scan()
{
    DIR *d = opendir(kBase);
    if (!d) {
        return;
    }
    char *line = static_cast<char *>(heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    struct dirent *de;
    while (line && (de = readdir(d)) != nullptr) {
        const char *name = de->d_name;
        const size_t nl = strlen(name);
        if (nl < 5 || nl - 4 >= kKeyMax || strcmp(name + nl - 4, ".ndj")) {
            continue;
        }
        char key[kKeyMax], path[48];
        memcpy(key, name, nl - 4);
        key[nl - 4] = 0;
        path_of(key, path, sizeof(path));
        FILE *f = fopen(path, "r");
        if (!f) {
            continue;
        }
        Sonde info;
        uint32_t entries = 0, bytes = 0;
        while (fgets(line, 4096, f)) {
            const size_t n = strlen(line);
            bytes += (uint32_t)n;
            if (n && line[n - 1] == '\n') {
                ++entries;
                char dt[32];
                if (entries == 1 && !field(line, n, "type", info.type, sizeof(info.type))) {
                    snprintf(info.type, sizeof(info.type), "amateur");
                }
                if (field(line, n, "datetime", dt, sizeof(dt))) {
                    if (!info.first[0]) {
                        snprintf(info.first, sizeof(info.first), "%s", dt);
                    }
                    snprintf(info.last, sizeof(info.last), "%s", dt);
                }
            }
        }
        fclose(f);
        lock();
        if (Sonde *s = find_or_add(key)) {
            s->saved_entries = entries;
            s->saved_bytes = bytes;
            snprintf(s->type, sizeof(s->type), "%s", info.type);
            snprintf(s->first, sizeof(s->first), "%s", info.first);
            snprintf(s->last, sizeof(s->last), "%s", info.last);
            s->full = (size_t)bytes >= (size_t)g_cfg.max_kb * 1024;
        }
        unlock();
    }
    heap_caps_free(line);
    closedir(d);
}

bool mount()
{
    esp_vfs_spiffs_conf_t c = {};
    c.base_path = kBase;
    c.partition_label = kLabel;
    c.max_files = 3;
    c.format_if_mount_failed = true; // the first start after the partition was added
    const int64_t t0 = esp_timer_get_time();
    const esp_err_t err = esp_vfs_spiffs_register(&c);
    lock();
    g_mounted = err == ESP_OK;
    snprintf(g_fs_err, sizeof(g_fs_err), "%s",
             err == ESP_OK ? "" : err == ESP_ERR_NOT_FOUND ? "no sondelog partition" : esp_err_to_name(err));
    unlock();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "flash record not available: %s", esp_err_to_name(err));
        return false;
    }
    fs_info();
    scan();
    ESP_LOGI(TAG, "flash record mounted in %lld ms: %u of %u bytes used", (esp_timer_get_time() - t0) / 1000,
             (unsigned)g_fs_used, (unsigned)g_fs_total);
    return true;
}

// Every stage with something in it, appended to its file. The stage is
// copied out under g_mu and written without it.
void save_all(char *buf)
{
    const int64_t t0 = esp_timer_get_time();
    uint32_t bytes = 0;
    bool any = false;
    for (int i = 0; i < kMaxSondes; ++i) {
        lock();
        Sonde &s = g_sondes[i];
        if (!s.used || !s.stage_len) {
            unlock();
            continue;
        }
        char key[kKeyMax];
        snprintf(key, sizeof(key), "%s", s.key);
        const uint32_t n = s.stage_len, entries = s.stage_entries;
        const bool room = g_fs_total && (g_fs_used + n) * 100 <= g_fs_total * (size_t)kFlashFullPct;
        if (!room) {
            // The flash is (nearly) full: this sonde's record ends here. What
            // was staged stays readable until the next restart.
            s.full = true;
            unlock();
            continue;
        }
        memcpy(buf, s.stage, n);
        s.stage_len = 0;
        s.stage_entries = 0;
        unlock();
        char path[48];
        path_of(key, path, sizeof(path));
        any = true;
        const int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        const ssize_t w = fd >= 0 ? write(fd, buf, n) : -1;
        if (fd >= 0) {
            close(fd);
        }
        lock();
        if (Sonde *s2 = find(key)) {
            if (w == (ssize_t)n) {
                s2->saved_bytes += n;
                s2->saved_entries += entries;
            } else {
                ++g_st.write_errors;
                s2->dropped += entries;
            }
        }
        unlock();
        if (w != (ssize_t)n) {
            ESP_LOGE(TAG, "%s: written %d of %u bytes (errno %d)", path, (int)w, (unsigned)n, errno);
        }
        bytes += n;
        fs_info();
    }
    if (any) {
        const uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
        lock();
        ++g_st.saves;
        g_st.save_ms_last = ms;
        g_st.saved_bytes_last = bytes;
        if (ms > g_st.save_ms_max) {
            g_st.save_ms_max = ms;
        }
        unlock();
    }
}

// A record as a JSON array: the file, then what is still staged.
void do_export(Export *x)
{
    char path[48];
    path_of(x->key, path, sizeof(path));
    lock();
    Sonde *s = find(x->key);
    const size_t saved = s ? s->saved_bytes : 0, entries = s ? s->saved_entries + s->stage_entries : 0;
    const size_t staged = s ? s->stage_len : 0;
    unlock();
    if (!s) {
        x->err = ESP_ERR_NOT_FOUND;
        return;
    }
    // Raw lines first, then the array written over them from the back half.
    const size_t raw_cap = saved + staged + 1, out_cap = raw_cap + entries + 8;
    char *raw = static_cast<char *>(heap_caps_malloc(raw_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    char *out = static_cast<char *>(heap_caps_malloc(out_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!raw || !out) {
        heap_caps_free(raw);
        heap_caps_free(out);
        x->err = ESP_ERR_NO_MEM;
        return;
    }
    size_t got = 0;
    if (saved) {
        const int fd = open(path, O_RDONLY);
        if (fd >= 0) {
            ssize_t r;
            while (got < saved && (r = read(fd, raw + got, saved - got)) > 0) {
                got += (size_t)r;
            }
            close(fd);
        }
    }
    lock();
    // Only this task empties a stage, and only this task is here: what was
    // staged is still there, perhaps with more added since.
    if ((s = find(x->key)) != nullptr) {
        const size_t n = s->stage_len < raw_cap - got ? s->stage_len : raw_cap - got;
        memcpy(raw + got, s->stage, n);
        got += n;
    }
    unlock();
    size_t o = 0;
    out[o++] = '[';
    bool first = true;
    for (size_t i = 0; i < got;) {
        const char *nl = static_cast<const char *>(memchr(raw + i, '\n', got - i));
        const size_t n = (nl ? (size_t)(nl - raw) : got) - i;
        if (n && o + n + 3 < out_cap) {
            if (!first) {
                out[o++] = ',';
            }
            out[o++] = '\n';
            memcpy(out + o, raw + i, n);
            o += n;
            first = false;
        }
        i += n + 1;
    }
    out[o++] = '\n';
    out[o++] = ']';
    out[o++] = '\n';
    heap_caps_free(raw);
    x->buf = out;
    x->len = o;
    x->err = ESP_OK;
}

void remove_files(const char *only)
{
    char path[48];
    if (only) {
        path_of(only, path, sizeof(path));
        unlink(path);
    } else {
        // One name at a time, the directory closed before each unlink: the
        // listing is not to change under readdir.
        for (int guard = 0; guard < 256; ++guard) {
            DIR *d = opendir(kBase);
            struct dirent *de = d ? readdir(d) : nullptr;
            if (de) {
                snprintf(path, sizeof(path), "%s/%.*s", kBase, (int)(sizeof(path) - 6), de->d_name);
            }
            if (d) {
                closedir(d);
            }
            if (!de || unlink(path) != 0) {
                break;
            }
        }
    }
    lock();
    for (Sonde &s : Table{}) {
        if (s.used && (!only || !strcmp(s.key, only))) {
            heap_caps_free(s.stage);
            s = Sonde{};
        }
    }
    unlock();
    fs_info();
}

void flash_task(void *arg)
{
    (void)arg;
    char *buf = static_cast<char *>(heap_caps_malloc(kStageCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    mount();
    int64_t last_save = esp_timer_get_time();
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        lock();
        const bool clear = g_req_clear;
        char del[kKeyMax];
        snprintf(del, sizeof(del), "%s", g_req_delete);
        Export *x = g_req_export;
        g_req_clear = false;
        g_req_delete[0] = 0;
        g_req_export = nullptr;
        // Is a write due? On request, on the interval, when a stage is
        // getting full, or when a sonde has gone quiet.
        const int64_t now = esp_timer_get_time();
        bool due = g_req_save;
        bool staged = false;
        for (const Sonde &s : Table{}) {
            if (s.used && s.stage_len) {
                staged = true;
                due = due || s.stage_len >= kStageSaveAt || now - s.last_add_us >= kQuietUs;
            }
        }
        due = staged && (due || now - last_save >= (int64_t)g_cfg.save_s * 1000000);
        g_req_save = false;
        const bool mounted = g_mounted;
        unlock();

        if (!mounted) {
            if (x) {
                x->err = ESP_ERR_INVALID_STATE;
                xSemaphoreGive(x->done);
            }
            continue;
        }
        if (clear) {
            remove_files(nullptr);
        } else if (del[0]) {
            remove_files(del);
        }
        if (due && buf) {
            save_all(buf);
            last_save = esp_timer_get_time();
        }
        if (x) {
            do_export(x);
            xSemaphoreGive(x->done);
        }
        lock();
        g_st.stack_free = (uint32_t)uxTaskGetStackHighWaterMark(nullptr);
        unlock();
    }
}

void notify()
{
    if (g_task) {
        xTaskNotifyGive(g_task);
    }
}

// Appending printf that never overruns and keeps the string terminated.
struct Out {
    char *p;
    size_t cap;
    size_t len;
    void add(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        if (len + 1 >= cap) {
            return;
        }
        va_list ap;
        va_start(ap, fmt);
        const int n = vsnprintf(p + len, cap - len, fmt, ap);
        va_end(ap);
        if (n > 0) {
            len += (size_t)n < cap - len ? (size_t)n : cap - len - 1;
        }
    }
};

} // namespace

esp_err_t init(const sh::Identity &id, bool id_placeholder, const sh::QueueConfig &qc, int core)
{
    // g_mu is set last: everything else here looks at it to see whether
    // the record is running.
    SemaphoreHandle_t mu = xSemaphoreCreateMutex();
    void *t = heap_caps_calloc(kMaxSondes, sizeof(Sonde), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!mu || !t) {
        if (mu) {
            vSemaphoreDelete(mu);
        }
        heap_caps_free(t);
        return ESP_ERR_NO_MEM;
    }
    g_sondes = static_cast<Sonde *>(t);
    for (Sonde &s : Table{}) {
        new (&s) Sonde();
    }
    g_id = id;
    g_id_placeholder = id_placeholder;
    g_qc = qc;
    load_settings();
    g_mu = mu;
    if (xTaskCreatePinnedToCore(flash_task, "shrec", kStack, nullptr, 1, &g_task, core) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the flash task: the record is not kept");
        g_cfg.enabled = 0;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "recording %s, as %s %s%s", g_cfg.enabled ? "on" : "off", g_id.software_name,
             g_id.software_version, id_placeholder ? " (placeholder identity)" : "");
    return ESP_OK;
}

void offer(const sh::Station &st, const sh::Frame &f, int64_t now_ms)
{
    if (!g_mu || !g_cfg.enabled || !g_queue || now_ms <= 0) {
        return;
    }
    const sh::Station rs = record_station(st);
    const sh::Decision d = g_queue->on_telemetry(rs, f, now_ms);
    lock();
    ++g_st.offered;
    if (d.reason) {
        g_st.last_skip = d.reason;
    } else {
        ++g_st.admitted;
    }
    unlock();
}

void tick(const sh::Station &st, const sh::ReceiverFix *fix, int64_t now_ms)
{
    if (!g_mu) {
        return;
    }
    const bool on = g_cfg.enabled;
    if (on && !g_queue) {
        // Made the first time recording is on: the W12 has PSRAM to spare,
        // but not for a queue nobody uses.
        void *p = heap_caps_calloc(1, sizeof(Queue), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        g_bundle = static_cast<char *>(heap_caps_malloc(kBundleCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!p || !g_bundle) {
            heap_caps_free(p);
            heap_caps_free(g_bundle);
            g_bundle = nullptr;
            ESP_LOGE(TAG, "no PSRAM for the record");
            lock();
            g_cfg.enabled = 0;
            unlock();
            return;
        }
        g_queue = new (p) Queue(g_qc);
    }
    if (!g_queue) {
        return;
    }
    if (!on) {
        if (g_was_enabled) {
            g_queue->clear(); // switched off: what was waiting is not recorded
            g_next_flush = 0;
        }
        g_was_enabled = false;
        return;
    }
    g_was_enabled = true;
    if (now_ms <= 0) {
        return;
    }
    if (g_next_flush == 0 || g_next_flush > now_ms + kFlushMs) {
        g_next_flush = now_ms + kFlushMs;
    }
    if (now_ms < g_next_flush) {
        return;
    }
    g_next_flush += kFlushMs;
    if (g_next_flush <= now_ms) {
        g_next_flush = now_ms + kFlushMs;
    }
    if (g_queue->begin_flush(now_ms) == 0) {
        return;
    }
    const sh::Station rs = record_station(st);
    bool save_soon = false;
    for (int i = 0; g_queue->inflight_count() > 0 && i < 2; ++i) {
        sh::BufferSink out(g_bundle, kBundleCap);
        const size_t entries = g_queue->write_batch(g_id, rs, fix, now_ms, out);
        // As if the server took them: the record keeps what would have gone.
        g_queue->complete(entries ? sh::outcome_success((int64_t)entries) : sh::outcome_skipped(), now_ms);
        if (!entries || out.overflow()) {
            continue;
        }
        lock();
        ++g_st.batches;
        split(g_bundle, out.size());
        for (const Sonde &s : Table{}) {
            save_soon = save_soon || (s.used && s.stage_len >= kStageSaveAt);
        }
        unlock();
    }
    if (save_soon) {
        notify();
    }
}

} // namespace foxnode_record

using namespace foxnode_record;

extern "C" size_t sondehub_record_json(char *out, size_t cap)
{
    if (!g_mu) {
        return (size_t)snprintf(out, cap, "{\"built\":true,\"running\":false}");
    }
    Out o{out, cap, 0};
    lock();
    o.add("{\"built\":true,\"running\":true,\"enabled\":%s,\"max_kb\":%lu,\"save_s\":%lu,",
          g_cfg.enabled ? "true" : "false", (unsigned long)g_cfg.max_kb, (unsigned long)g_cfg.save_s);
    o.add("\"software_name\":\"%s\",\"software_version\":\"%s\",\"identity_placeholder\":%s,"
          "\"callsign_placeholder\":%s,",
          g_id.software_name, g_id.software_version, g_id_placeholder ? "true" : "false",
          g_st.callsign_placeholder ? "true" : "false");
    o.add("\"flash\":{\"mounted\":%s,\"error\":\"%s\",\"total\":%u,\"used\":%u},", g_mounted ? "true" : "false",
          g_fs_err, (unsigned)g_fs_total, (unsigned)g_fs_used);
    o.add("\"stats\":{\"offered\":%lu,\"admitted\":%lu,\"bundles\":%lu,\"entries\":%lu,\"last_skip\":%s%s%s,"
          "\"saves\":%lu,\"save_ms_last\":%lu,\"save_ms_max\":%lu,\"saved_bytes_last\":%lu,\"write_errors\":%lu,"
          "\"stack_free\":%lu},",
          (unsigned long)g_st.offered, (unsigned long)g_st.admitted, (unsigned long)g_st.batches,
          (unsigned long)g_st.entries, g_st.last_skip ? "\"" : "", g_st.last_skip ? g_st.last_skip : "null",
          g_st.last_skip ? "\"" : "", (unsigned long)g_st.saves, (unsigned long)g_st.save_ms_last,
          (unsigned long)g_st.save_ms_max, (unsigned long)g_st.saved_bytes_last, (unsigned long)g_st.write_errors,
          (unsigned long)g_st.stack_free);
    o.add("\"sondes\":[");
    bool first = true;
    for (const Sonde &s : Table{}) {
        if (!s.used) {
            continue;
        }
        o.add("%s{\"key\":\"%s\",\"type\":\"%s\",\"entries\":%lu,\"bytes\":%lu,\"unsaved\":%lu,\"first\":\"%s\","
              "\"last\":\"%s\",\"full\":%s,\"dropped\":%lu}",
              first ? "" : ",", s.key, s.type, (unsigned long)(s.saved_entries + s.stage_entries),
              (unsigned long)(s.saved_bytes + s.stage_len), (unsigned long)s.stage_entries, s.first, s.last,
              s.full ? "true" : "false", (unsigned long)s.dropped);
        first = false;
    }
    o.add("]}");
    unlock();
    return o.len;
}

extern "C" esp_err_t sondehub_record_set(const char *key, const char *value)
{
    if (!g_mu) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    char *end = nullptr;
    const long v = strtol(value, &end, 10);
    const bool num = end && end != value && !*end;
    if (!strcmp(key, "save") || !strcmp(key, "clear")) {
        if (!num || v != 1) {
            return ESP_ERR_INVALID_ARG;
        }
        lock();
        (key[0] == 's' ? g_req_save : g_req_clear) = true;
        unlock();
        notify();
        return ESP_OK;
    }
    if (!strcmp(key, "delete")) {
        char k[kKeyMax];
        if (strlen(value) >= kKeyMax) {
            return ESP_ERR_INVALID_ARG;
        }
        key_of(value, k);
        lock();
        const bool found = find(k) != nullptr;
        if (found) {
            snprintf(g_req_delete, sizeof(g_req_delete), "%s", k);
        }
        unlock();
        if (!found) {
            return ESP_ERR_NOT_FOUND;
        }
        notify();
        return ESP_OK;
    }
    Settings c;
    lock();
    c = g_cfg;
    unlock();
    if (!strcmp(key, "enabled") && num && (v == 0 || v == 1)) {
        c.enabled = (uint8_t)v;
    } else if (!strcmp(key, "max_kb") && num && v >= 8 && v <= 16384) {
        c.max_kb = (uint32_t)v;
    } else if (!strcmp(key, "save_s") && num && v >= 5 && v <= 3600) {
        c.save_s = (uint32_t)v;
    } else {
        return ESP_ERR_INVALID_ARG;
    }
    lock();
    const bool more_room = c.max_kb > g_cfg.max_kb;
    g_cfg = c;
    if (more_room) {
        for (Sonde &s : Table{}) {
            s.full = s.full && (size_t)s.saved_bytes + s.stage_len >= (size_t)c.max_kb * 1024;
        }
    }
    unlock();
    if (!c.enabled) {
        lock();
        g_req_save = true; // what is staged goes to flash now
        unlock();
        notify();
    }
    return save_settings(c);
}

extern "C" esp_err_t sondehub_record_export(const char *key, char **out, size_t *len)
{
    *out = nullptr;
    *len = 0;
    if (!g_mu) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    char k[kKeyMax];
    if (strlen(key) >= kKeyMax) {
        return ESP_ERR_NOT_FOUND;
    }
    key_of(key, k);
    Export x = {k, nullptr, 0, ESP_FAIL, xSemaphoreCreateBinary()};
    if (!x.done) {
        return ESP_ERR_NO_MEM;
    }
    lock();
    const bool busy = g_req_export != nullptr;
    if (!busy) {
        g_req_export = &x;
    }
    unlock();
    if (busy) {
        vSemaphoreDelete(x.done);
        return ESP_ERR_INVALID_STATE;
    }
    notify();
    if (xSemaphoreTake(x.done, pdMS_TO_TICKS(20000)) != pdTRUE) {
        // The flash task is stuck (it would still write into x): take the
        // request back if it was not picked up; otherwise wait it out.
        lock();
        const bool mine = g_req_export == &x;
        if (mine) {
            g_req_export = nullptr;
        }
        unlock();
        if (!mine) {
            xSemaphoreTake(x.done, portMAX_DELAY);
            heap_caps_free(x.buf);
        }
        vSemaphoreDelete(x.done);
        return ESP_ERR_TIMEOUT;
    }
    vSemaphoreDelete(x.done);
    *out = x.buf;
    *len = x.len;
    return x.err;
}
