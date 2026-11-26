#include "calendar.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "cal_face.h"
#include "carousel.h"
#include "frame.h"
#include "power.h"

static const char *TAG = "calendar";

#define NVS_NS         "moink"
#define SECONDS_OF_DAY 86400

static struct {
    uint8_t  on;
    uint32_t tod_s;
    uint8_t  lang;
    uint8_t  style;
    int32_t  tz_s;
} s_cal;

static int32_t s_shown_day = -1;
static int32_t s_try_day = -1;
static bool s_screen_unknown;
static int s_display_sync;

static nvs_handle_t s_nvs;
static bool s_nvs_ok;

static int calendar_show(int async);

static void persist_cfg(void)
{
    if (!s_nvs_ok) return;
    nvs_set_u8(s_nvs, "cal_on", s_cal.on);
    nvs_set_u32(s_nvs, "cal_tod_s", s_cal.tod_s);
    nvs_set_u8(s_nvs, "cal_lang", s_cal.lang);
    nvs_set_u8(s_nvs, "cal_style", s_cal.style);
    nvs_set_i32(s_nvs, "cal_tz", s_cal.tz_s);
    nvs_commit(s_nvs);
}

static void persist_day(void)
{
    if (!s_nvs_ok) return;
    nvs_set_i32(s_nvs, "cal_day", s_shown_day);
    nvs_commit(s_nvs);
}

void calendar_init(void)
{
    s_cal.on = 0;
    s_cal.tod_s = CAL_TOD_DEFAULT_S;
    s_cal.lang = CAL_LANG_ZH;
    s_cal.style = CAL_STYLE_WARM;
    s_cal.tz_s = CAL_TZ_DEFAULT_S;

    if (nvs_open(NVS_NS, NVS_READWRITE, &s_nvs) != ESP_OK) {
        ESP_LOGW(TAG, "nvs open failed; calendar disabled");
        return;
    }
    s_nvs_ok = true;

    uint8_t u8;
    if (nvs_get_u8(s_nvs, "cal_on", &u8) == ESP_OK) s_cal.on = u8 ? 1 : 0;
    if (nvs_get_u8(s_nvs, "cal_lang", &u8) == ESP_OK)
        s_cal.lang = (u8 == CAL_LANG_EN) ? CAL_LANG_EN : CAL_LANG_ZH;
    if (nvs_get_u8(s_nvs, "cal_style", &u8) == ESP_OK)
        s_cal.style = (u8 < CAL_STYLE_N) ? u8 : CAL_STYLE_WARM;
    uint32_t v;
    if (nvs_get_u32(s_nvs, "cal_tod_s", &v) == ESP_OK && v <= CAL_TOD_MAX_S)
        s_cal.tod_s = v;
    int32_t dv;
    if (nvs_get_i32(s_nvs, "cal_day", &dv) == ESP_OK) s_shown_day = dv;
    int32_t tz;
    if (nvs_get_i32(s_nvs, "cal_tz", &tz) == ESP_OK &&
        tz >= -CAL_TZ_MAX_S && tz <= CAL_TZ_MAX_S)
        s_cal.tz_s = tz;

    if (s_cal.on && carousel_switch_on()) {
        carousel_set_off();
    }
}

static int wall_epoch(int64_t *out)
{
    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0) return 0;
    *out = (int64_t)tv.tv_sec;
    return 1;
}

int calendar_clock_synced(void)
{
    int64_t now;
    if (!wall_epoch(&now)) return 0;
    return (now >= CAL_MIN_EPOCH && now <= CAL_MAX_EPOCH) ? 1 : 0;
}

int calendar_today(int *y, int *mo, int *d, int *hh, int *mm, int *ss, int *wd)
{
    int64_t now;
    if (!wall_epoch(&now) || now < CAL_MIN_EPOCH || now > CAL_MAX_EPOCH) return 0;
    time_t t = (time_t)now;
    struct tm g;
    if (gmtime_r(&t, &g) == NULL) return 0;
    if (y)  *y  = g.tm_year + 1900;
    if (mo) *mo = g.tm_mon + 1;
    if (d)  *d  = g.tm_mday;
    if (hh) *hh = g.tm_hour;
    if (mm) *mm = g.tm_min;
    if (ss) *ss = g.tm_sec;
    if (wd) *wd = g.tm_wday;
    return 1;
}

uint32_t calendar_next_in_s(void)
{
    if (!s_cal.on) return 0;
    int64_t now;
    if (!wall_epoch(&now) || now < CAL_MIN_EPOCH || now > CAL_MAX_EPOCH) return 0;

    int32_t day = (int32_t)(now / SECONDS_OF_DAY);
    int32_t sod = (int32_t)(now % SECONDS_OF_DAY);
    if (day == s_shown_day)
        return (uint32_t)(SECONDS_OF_DAY - sod + (int32_t)s_cal.tod_s);
    if (sod < (int32_t)s_cal.tod_s)
        return (uint32_t)((int32_t)s_cal.tod_s - sod);
    return 1;
}

static int today_num(int32_t *out)
{
    int64_t now;
    if (!wall_epoch(&now) || now < CAL_MIN_EPOCH || now > CAL_MAX_EPOCH) return 0;
    *out = (int32_t)(now / SECONDS_OF_DAY);
    return 1;
}

void calendar_display_sync(int on) { s_display_sync = on ? 1 : 0; }

static void catchup_today(int force)
{
    if (!s_cal.on) return;
    int32_t today;
    if (!today_num(&today)) return;
    if (s_try_day == today) return;
    if (!force && s_shown_day == today) return;
    (void)calendar_show(!s_display_sync);
}

void calendar_boot_catchup(int screen_unknown)
{
    s_screen_unknown = screen_unknown != 0;
    catchup_today(s_screen_unknown);
}

void calendar_awake_tick(void) { catchup_today(0); }
int calendar_on(void) { return s_cal.on; }

int calendar_set_off(void)
{
    if (!s_cal.on) return 0;
    s_cal.on = 0;
    persist_cfg();
    return 1;
}

static int calendar_show(int async)
{
    int y, mo, d, hh, mm, ss, wd;
    if (!calendar_today(&y, &mo, &d, &hh, &mm, &ss, &wd)) return -1;

    int64_t now = 0;
    (void)wall_epoch(&now);
    s_try_day = (int32_t)(now / SECONDS_OF_DAY);

    cal_date_t date = { .year = y, .month = mo, .day = d, .wday = wd,
                        .lang = s_cal.lang, .style = s_cal.style };
    int r = async ? frame_render_queue(EPD_CAL_W, EPD_CAL_H, cal_face_draw, &date)
                  : frame_render_display(EPD_CAL_W, EPD_CAL_H, cal_face_draw, &date);
    if (r == 0) {
        s_shown_day = (int32_t)(now / SECONDS_OF_DAY);
        s_screen_unknown = false;
        persist_day();
    }
    return r;
}

int calendar_boot_tick(void) { return calendar_show(0); }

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

static int kv_ll(const char *qs, const char *key, long long *out)
{
    size_t klen = strlen(key);
    const char *p = qs;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            *out = strtoll(p + klen + 1, NULL, 10);
            return 1;
        }
        p = amp ? amp + 1 : NULL;
    }
    return 0;
}

int calendar_json_state(char *out, size_t outcap, int car_off)
{
    int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0, wd = 0;
    int synced = calendar_today(&y, &mo, &d, &hh, &mm, &ss, &wd);
    int64_t now = 0;
    if (!synced || !wall_epoch(&now)) now = 0;

    snprintf(out, outcap,
        "{\"synced\":%d,\"t\":%lld,\"y\":%d,\"m\":%d,\"d\":%d,"
        "\"hh\":%d,\"mm\":%d,\"ss\":%d,\"wd\":%d,"
        "\"on\":%u,\"tod_s\":%lu,\"lang\":%u,\"style\":%u,"
        "\"shown_day\":%ld,\"next_in_s\":%lu,"
        "\"tz_min\":%ld,\"sntp_at\":0,\"mono\":%lu,"
        "\"ntp_try\":0,\"car_off\":%d}",
        synced ? 1 : 0, (long long)now, y, mo, d, hh, mm, ss, wd,
        (unsigned)s_cal.on, (unsigned long)s_cal.tod_s, (unsigned)s_cal.lang,
        (unsigned)s_cal.style,
        (long)s_shown_day,
        (unsigned long)calendar_next_in_s(),
        (long)(s_cal.tz_s / 60),
        (unsigned long)power_mono_s(), car_off);
    return 200;
}

int calendar_set_time(const char *body, char *out, size_t outcap, char *err_msg, size_t err_cap)
{
    long long t;
    if (!kv_ll(body, "t", &t)) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "missing t");
        return 400;
    }
    if (t < (long long)CAL_MIN_EPOCH || t > (long long)CAL_MAX_EPOCH) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "bad time");
        return 400;
    }

    int tzmin;
    if (kv_int(body, "tz_min", &tzmin)) {
        if (tzmin >= -(CAL_TZ_MAX_S / 60) && tzmin <= CAL_TZ_MAX_S / 60) {
            s_cal.tz_s = (int32_t)tzmin * 60;
            persist_cfg();
        }
    }

    struct timeval tv = { .tv_sec = (time_t)t, .tv_usec = 0 };
    if (settimeofday(&tv, NULL) != 0) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "clock set failed");
        return 500;
    }
    catchup_today(s_screen_unknown);
    return calendar_json_state(out, outcap, 0);
}

int calendar_cfg(const char *body, char *out, size_t outcap, char *err_msg, size_t err_cap)
{
    int v, changed = 0, face_changed = 0;
    int was_on = s_cal.on;
    if (kv_int(body, "on", &v)) {
        uint8_t nv = v ? 1 : 0;
        if (nv != s_cal.on) { s_cal.on = nv; changed = 1; }
    }
    if (kv_int(body, "tod_s", &v)) {
        if (v < 0 || v > CAL_TOD_MAX_S) {
            if (err_msg && err_cap) snprintf(err_msg, err_cap, "bad tod_s");
            return 400;
        }
        if ((uint32_t)v != s_cal.tod_s) { s_cal.tod_s = (uint32_t)v; changed = 1; }
    }
    if (kv_int(body, "lang", &v)) {
        uint8_t nv = (v == CAL_LANG_EN) ? CAL_LANG_EN : CAL_LANG_ZH;
        if (nv != s_cal.lang) { s_cal.lang = nv; changed = 1; face_changed = 1; }
    }
    if (kv_int(body, "style", &v)) {
        uint8_t nv = (v >= 0 && v < CAL_STYLE_N) ? (uint8_t)v : CAL_STYLE_WARM;
        if (nv != s_cal.style) { s_cal.style = nv; changed = 1; face_changed = 1; }
    }
    int car_off = 0;
    if (s_cal.on) car_off = carousel_set_off();
    if (car_off) changed = 1;

    if (!changed) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "no changes");
        return 400;
    }
    persist_cfg();
    int turned_on = s_cal.on && !was_on;
    if ((face_changed || turned_on) && s_cal.on) (void)calendar_show(1);
    else catchup_today(s_screen_unknown);
    return calendar_json_state(out, outcap, car_off);
}

int calendar_show_now(char *out, size_t outcap, char *err_msg, size_t err_cap)
{
    if (!calendar_clock_synced()) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "clock not set");
        return 400;
    }
    if (calendar_show(1) != 0) {
        if (err_msg && err_cap) snprintf(err_msg, err_cap, "draw failed");
        return 500;
    }
    return calendar_json_state(out, outcap, 0);
}
