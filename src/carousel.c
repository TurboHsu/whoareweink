#include "carousel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_random.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "calendar.h"
#include "frame.h"
#include "power.h"
#include "store.h"

static const char *TAG = "carousel";

#define NVS_NS    "moink"
#define MODE_SEQ  0
#define MODE_RAND 1

static struct {
    uint8_t on;
    uint8_t mode;
    uint8_t n;
    uint8_t cur;
    uint8_t slot[STORE_SLOT_MAX];
    uint32_t wseq;
    uint32_t int_s;
} s_car;

RTC_DATA_ATTR static uint32_t s_beat_at_s;

static nvs_handle_t s_nvs;
static bool s_nvs_ok;

static void persist_cur(void)
{
    if (!s_nvs_ok) return;
    nvs_set_u8(s_nvs, "car_cur", s_car.cur);
    nvs_commit(s_nvs);
}

static void persist_list(void)
{
    if (!s_nvs_ok) return;
    nvs_set_u8(s_nvs, "car_n", s_car.n);
    nvs_set_blob(s_nvs, "car_slot", s_car.slot, s_car.n);
    nvs_set_u8(s_nvs, "car_cur", s_car.cur);
    nvs_set_u32(s_nvs, "car_wseq", s_car.wseq);
    nvs_commit(s_nvs);
}

static void persist_cfg(void)
{
    if (!s_nvs_ok) return;
    nvs_set_u8(s_nvs, "car_on", s_car.on);
    nvs_set_u8(s_nvs, "car_mode", s_car.mode);
    nvs_set_u32(s_nvs, "car_int_s", s_car.int_s);
    nvs_commit(s_nvs);
}

void carousel_init(void)
{
    memset(&s_car, 0, sizeof(s_car));

    if (nvs_open(NVS_NS, NVS_READWRITE, &s_nvs) != ESP_OK) {
        ESP_LOGW(TAG, "nvs open failed; carousel disabled");
        return;
    }
    s_nvs_ok = true;

    uint8_t u8;
    if (nvs_get_u8(s_nvs, "car_on", &u8) == ESP_OK) s_car.on = u8 ? 1 : 0;
    if (nvs_get_u8(s_nvs, "car_mode", &u8) == ESP_OK && u8 <= MODE_RAND)
        s_car.mode = u8;
    nvs_get_u32(s_nvs, "car_wseq", &s_car.wseq);
    nvs_get_u32(s_nvs, "car_int_s", &s_car.int_s);
    if (nvs_get_u8(s_nvs, "car_cur", &u8) == ESP_OK) s_car.cur = u8;

    if (s_car.int_s != 0 && s_car.int_s < CAR_INT_MIN_S) {
        s_car.int_s = CAR_INT_MIN_S;
        persist_cfg();
    }

    int slots = store_slots();
    uint8_t raw[STORE_SLOT_MAX];
    size_t blen = sizeof(raw);
    if (slots > 0 && nvs_get_blob(s_nvs, "car_slot", raw, &blen) == ESP_OK && blen > 0) {
        if (blen > STORE_SLOT_MAX) blen = STORE_SLOT_MAX;
        int cnt = 0;
        bool dropped = false;
        for (size_t i = 0; i < blen; i++) {
            if ((int)raw[i] >= slots) { dropped = true; continue; }
            bool dup = false;
            for (int k = 0; k < cnt; k++)
                if (raw[k] == raw[i]) { dup = true; break; }
            if (dup) { dropped = true; continue; }
            raw[cnt++] = raw[i];
        }
        memcpy(s_car.slot, raw, (size_t)cnt);
        s_car.n = (uint8_t)cnt;
        if (dropped) {
            if (s_car.n == 0) s_car.cur = 0;
            else if (s_car.cur >= s_car.n) s_car.cur = (uint8_t)(s_car.cur % s_car.n);
            persist_list();
        }
    }

    if (s_car.n == 0) s_car.cur = 0;
    else if (s_car.cur >= s_car.n) s_car.cur = (uint8_t)(s_car.cur % s_car.n);
}

int carousel_enabled(void) { return s_car.on && s_car.n > 0 && store_slots() > 0; }
int carousel_switch_on(void) { return s_car.on; }

int carousel_set_off(void)
{
    if (!s_car.on) return 0;
    s_car.on = 0;
    persist_cfg();
    return 1;
}

esp_err_t carousel_set_int(uint32_t v)
{
    if (v != 0 && (v < CAR_INT_MIN_S || v > CAR_INT_MAX_S))
        return ESP_ERR_INVALID_ARG;
    s_car.int_s = v;
    s_beat_at_s = power_mono_s();
    persist_cfg();
    return ESP_OK;
}

uint32_t carousel_next_in_s(void)
{
    if (s_car.int_s == 0 || !carousel_enabled()) return 0;
    uint32_t el = power_mono_s() - s_beat_at_s;
    return (el >= s_car.int_s) ? 1 : (s_car.int_s - el);
}

static int next_index_from(int base)
{
    int n = s_car.n;
    if (n <= 0) return -1;
    if (n == 1) return 0;
    if (s_car.mode == MODE_RAND) {
        int j;
        do { j = (int)(esp_random() % (uint32_t)n); } while (j == base);
        return j;
    }
    return (base + 1) % n;
}

static int alloc_slot(void)
{
    int slots = store_slots();
    for (int k = 0; k < slots; k++) {
        uint8_t p = (uint8_t)((s_car.wseq + (uint32_t)k) % (uint32_t)slots);
        bool used = false;
        for (int j = 0; j < s_car.n; j++) {
            if (s_car.slot[j] == p) { used = true; break; }
        }
        if (!used) return p;
    }
    return -1;
}

int carousel_boot_tick(void)
{
    if (!carousel_enabled()) return -1;
    s_beat_at_s = power_mono_s();

    int base = s_car.cur;
    for (int k = 0; k < s_car.n; k++) {
        int j = next_index_from(base);
        if (j < 0) return -1;
        if (frame_show_slot(s_car.slot[j]) == 0) {
            s_car.cur = (uint8_t)j;
            persist_cur();
            return 0;
        }
        base = j;
    }
    return -1;
}

bool carousel_awake_tick(void)
{
    if (carousel_next_in_s() != 1) return false;
    return carousel_boot_tick() == 0;
}

void carousel_factory_wipe(void)
{
    store_wipe_all();
    memset(&s_car, 0, sizeof(s_car));
}

static int kv_int(const char *qs, const char *key, int *out)
{
    size_t klen = strlen(key);
    const char *p = qs;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            *out = atoi(p + klen + 1);
            return 1;
        }
        p = amp ? amp + 1 : NULL;
    }
    return 0;
}

int carousel_json_list(char *out, size_t outcap)
{
    int n = snprintf(out, outcap,
        "{\"on\":%u,\"mode\":%u,\"n\":%u,\"cur\":%u,\"slots\":%d,"
        "\"int_s\":%lu,\"next_in_s\":%lu,\"items\":[",
        s_car.on, s_car.mode, s_car.n, s_car.cur, store_slots(),
        (unsigned long)s_car.int_s, (unsigned long)carousel_next_in_s());
    for (int k = 0; k < s_car.n && n < (int)outcap - 64; k++) {
        store_meta_t m;
        if (store_slot_peek(s_car.slot[k], &m) == 0) {
            n += snprintf(out + n, outcap - (size_t)n,
                "%s{\"i\":%d,\"slot\":%u,\"ok\":true,\"w\":%u,\"h\":%u,\"len\":%lu}",
                k ? "," : "", k, (unsigned)s_car.slot[k], m.w, m.h,
                (unsigned long)m.len);
        } else {
            n += snprintf(out + n, outcap - (size_t)n,
                "%s{\"i\":%d,\"slot\":%u,\"ok\":false}",
                k ? "," : "", k, (unsigned)s_car.slot[k]);
        }
    }
    n += snprintf(out + n, outcap - (size_t)n, "]}");
    return 200;
}

int carousel_get_frame_meta(int idx, uint8_t *slot_out, store_meta_t *meta_out, char *err_msg, size_t err_cap)
{
    if (idx < 0 || idx >= (int)s_car.n) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "bad index");
        return 400;
    }
    uint8_t slot = s_car.slot[idx];
    if (store_slot_verify(slot, meta_out) != 0) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "no frame");
        return 404;
    }
    if (slot_out) *slot_out = slot;
    return 200;
}

int carousel_commit_locked_frame(uint16_t w, uint16_t h, uint32_t len, char *out, size_t outcap, char *err_msg, size_t err_cap)
{
    int cap = store_slots();
    if (cap == 0) {
        frame_unlock();
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "no store partition");
        return 400;
    }
    if (s_car.n >= cap) {
        frame_unlock();
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "carousel full");
        return 400;
    }

    int slot = alloc_slot();
    int r = (slot < 0) ? -1 : store_slot_write((uint8_t)slot, frame_buf(), w, h, len);
    frame_unlock();
    if (r != 0) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "slot write failed");
        return 500;
    }

    if (s_car.n == 0) s_car.cur = 0;
    s_car.slot[s_car.n++] = (uint8_t)slot;
    s_car.wseq = ((uint32_t)slot + 1) % (uint32_t)cap;
    persist_list();

    snprintf(out, outcap, "{\"n\":%u,\"slot\":%d}", (unsigned)s_car.n, slot);
    return 200;
}

int carousel_del(const char *body, char *out, size_t outcap, char *err_msg, size_t err_cap)
{
    int i = -1;
    if (!kv_int(body, "i", &i) || i < 0 || i >= (int)s_car.n) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "bad index");
        return 400;
    }
    for (int k = i; k < s_car.n - 1; k++) s_car.slot[k] = s_car.slot[k + 1];
    s_car.n--;
    if (s_car.n == 0) s_car.cur = 0;
    else if (i < s_car.cur) s_car.cur--;
    else if (i == s_car.cur) s_car.cur = (uint8_t)((i + s_car.n - 1) % s_car.n);
    persist_list();

    snprintf(out, outcap, "{\"n\":%u,\"cur\":%u}", (unsigned)s_car.n, s_car.cur);
    return 200;
}

int carousel_advance(char *out, size_t outcap, char *err_msg, size_t err_cap)
{
    if (s_car.n == 0) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "empty");
        return 400;
    }
    int base = s_car.cur;
    for (int k = 0; k < s_car.n; k++) {
        int j = next_index_from(base);
        if (j < 0) break;
        store_meta_t m;
        if (store_slot_peek(s_car.slot[j], &m) == 0) {
            s_car.cur = (uint8_t)j;
            s_beat_at_s = power_mono_s();
            persist_cur();
            frame_queue_slot(s_car.slot[j]);
            snprintf(out, outcap, "{\"cur\":%d}", j);
            return 200;
        }
        base = j;
    }
    if (err_msg && err_cap) snprintf(err_msg, err_cap, "no readable frame");
    return 500;
}

int carousel_cfg(const char *body, char *out, size_t outcap, char *err_msg, size_t err_cap)
{
    int v, changed = 0;
    if (kv_int(body, "on", &v)) {
        int nv = v ? 1 : 0;
        if (nv != s_car.on) { s_car.on = (uint8_t)nv; changed = 1; }
    }
    if (kv_int(body, "mode", &v)) {
        if (v != MODE_SEQ && v != MODE_RAND) {
            if (err_msg && err_cap) snprintf(err_msg, err_cap, "bad mode");
            return 400;
        }
        if (v != s_car.mode) { s_car.mode = (uint8_t)v; changed = 1; }
    }
    if (kv_int(body, "int_s", &v)) {
        uint32_t want = (v < 0) ? 0 : (uint32_t)v;
        if (want != s_car.int_s) {
            if (carousel_set_int(want) != ESP_OK) {
                if (err_msg && err_cap) snprintf(err_msg, err_cap, "bad int_s");
                return 400;
            }
            changed = 1;
        }
    }
    int cal_off = 0;
    if (s_car.on) cal_off = calendar_set_off();
    if (cal_off) changed = 1;

    if (!changed) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "no changes");
        return 400;
    }
    persist_cfg();

    snprintf(out, outcap,
             "{\"on\":%u,\"mode\":%u,\"int_s\":%lu,\"next_in_s\":%lu,\"cal_off\":%d}",
             s_car.on, s_car.mode, (unsigned long)s_car.int_s,
             (unsigned long)carousel_next_in_s(), cal_off);
    return 200;
}
