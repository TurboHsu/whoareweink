/*
 * 墨印 · MoInk — 固件主装配（ESP32-C3 BLE WebBluetooth 版）
 *
 * 控制通道全部走 BLE GATT（NimBLE），无需 SoftAP / WiFi / 内嵌网页。
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "ble_svc.h"
#include "calendar.h"
#include "carousel.h"
#include "epd_drv.h"
#include "frame.h"
#include "ota_web.h"
#include "power.h"
#include "settings.h"
#include "store.h"
#include "todo.h"
#include "version.h"

static const char *TAG = "main";

#define HOLD_RESET_S 5
#define SWAP_QUIET_S 15
#define BOOT_IDLE_S  60

/* ---------------- URL / KV 小工具 ---------------- */

static void url_decode(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (*r == '+') { *w++ = ' '; r++; }
        else if (*r == '%' && r[1] && r[2]) {
            char h = r[1], l = r[2];
            int hi = (h <= '9') ? h - '0' : ((h | 0x20) - 'a' + 10);
            int lo = (l <= '9') ? l - '0' : ((l | 0x20) - 'a' + 10);
            *w++ = (char)((hi << 4) | lo);
            r += 3;
        } else { *w++ = *r++; }
    }
    *w = '\0';
}

static int kv_get(const char *qs, const char *key, char *out, size_t outlen)
{
    size_t klen = strlen(key);
    const char *p = qs;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t vlen = seg - klen - 1;
            if (vlen >= outlen) vlen = outlen - 1;
            memcpy(out, p + klen + 1, vlen);
            out[vlen] = '\0';
            url_decode(out);
            return 1;
        }
        p = amp ? amp + 1 : NULL;
    }
    return 0;
}

static int path_is(const char *path, const char *exact)
{
    size_t n = strlen(exact);
    return strncmp(path, exact, n) == 0 && (path[n] == '\0' || path[n] == '?');
}

/* ---------------- BLE API 路由器 ---------------- */

static int reply_str(char *resp_buf, size_t resp_cap, size_t *resp_len, int status, const char *s)
{
    int n = snprintf(resp_buf, resp_cap, "%s", s ? s : "");
    if (n < 0) n = 0;
    if ((size_t)n >= resp_cap) n = (int)(resp_cap - 1);
    *resp_len = (size_t)n;
    return status;
}

static int api_dispatch(uint8_t method,
                        const char *path,
                        const uint8_t *body_bytes, size_t body_len,
                        char *resp_buf, size_t resp_cap,
                        size_t *resp_len)
{
    const char *body = (body_bytes && body_len > 0) ? (const char *)body_bytes : "";
    char err[64] = "";

    /* GET /api/info */
    if (method == BLE_METHOD_GET && path_is(path, "/api/info")) {
        const moink_settings_t *s = settings_get();
        ota_web_status_t ost;
        ota_web_status(&ost);
        int n = snprintf(resp_buf, resp_cap,
            "{\"ver\":\"%s\",\"fw\":\"%s\",\"api\":%d,\"transport\":\"ble\","
            "\"panel\":\"%s\",\"a1_mode\":%u,\"heap\":%lu,\"heap_max\":%lu,\"fb\":%lu,"
            "\"bat_mv\":%d,"
            "\"sleep_s\":%lu,\"wake_s\":%lu,\"next_wake_s\":%lu,\"clients\":%d,"
            "\"ssid\":\"%s\",\"sta_ip\":\"\",\"uptime\":%lld,\"store_slots\":%d,"
            "\"ota_run\":\"%s\",\"ota_state\":\"%s\",\"ota_other\":\"%s\",\"ota_other_state\":\"%s\"}",
            ota_web_page_version(), MOINK_VERSION, MOINK_API_VERSION,
            epd_panel_name((epd_panel_t)s->panel), (unsigned)epd_get_a1_mode(),
            (unsigned long)esp_get_free_heap_size(),
            (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
            (unsigned long)frame_buf_len(), power_battery_mv(),
            (unsigned long)s->sleep_s, (unsigned long)s->wake_s,
            (unsigned long)power_next_wake_s(),
            ble_svc_client_count(), ble_svc_name(),
            (long long)(esp_timer_get_time() / 1000000), store_slots(),
            ost.run, ost.state, ost.other, ost.other_state);
        if (n < 0) n = 0;
        if ((size_t)n >= resp_cap) n = (int)(resp_cap - 1);
        *resp_len = (size_t)n;
        return 200;
    }

    /* GET /api/settings */
    if (method == BLE_METHOD_GET && path_is(path, "/api/settings")) {
        const moink_settings_t *s = settings_get();
        int n = snprintf(resp_buf, resp_cap,
            "{\"panel\":%u,\"hflip\":%u,\"a1_mode\":%u,\"wifi_pwr\":%u,"
            "\"sleep_s\":%lu,\"wake_s\":%lu,\"ssid\":\"%s\",\"pass_set\":false,"
            "\"sta_enable\":0,\"sta_ssid\":\"\",\"sta_pass_set\":false,\"sta_ip\":\"\"}",
            s->panel, s->hflip, s->a1_mode, s->wifi_pwr,
            (unsigned long)s->sleep_s, (unsigned long)s->wake_s,
            s->ap_ssid);
        if (n < 0) n = 0;
        if ((size_t)n >= resp_cap) n = (int)(resp_cap - 1);
        *resp_len = (size_t)n;
        return 200;
    }

    /* POST /api/settings */
    if (method == BLE_METHOD_POST && path_is(path, "/api/settings")) {
        char v[SETT_PASS_MAX];
        bool panel_changed = false, hflip_changed = false, name_changed = false;

        if (kv_get(body, "panel", v, sizeof(v))) {
            settings_set_panel((uint8_t)atoi(v));
            panel_changed = true;
        }
        if (kv_get(body, "hflip", v, sizeof(v))) {
            settings_set_hflip((uint8_t)atoi(v));
            hflip_changed = true;
        }
        if (kv_get(body, "a1_mode", v, sizeof(v))) {
            uint8_t want = (uint8_t)atoi(v);
            if (want == EPD_A1_MODE_NATIVE800 && frame_buf_len() < (EPD_A1N_W / 4) * EPD_A1N_H)
                want = EPD_A1_MODE_SEQ552;
            settings_set_a1_mode(want);
            epd_set_a1_mode(settings_get()->a1_mode);
        }
        if (kv_get(body, "sleep_s", v, sizeof(v))) {
            settings_set_sleep((uint32_t)atoi(v));
        }
        if (kv_get(body, "wake_s", v, sizeof(v))) {
            settings_set_wake((uint32_t)atoi(v));
            power_mark_hotspot_wake();
        }
        char ssid[SETT_SSID_MAX];
        if (kv_get(body, "ssid", ssid, sizeof(ssid))) {
            settings_set_ap(ssid, NULL);
            name_changed = true;
        }

        if (panel_changed) epd_set_panel((epd_panel_t)settings_get()->panel);
        if (hflip_changed) epd_set_hflip(settings_get()->hflip != 0);
        if (name_changed) ble_svc_apply_name();

        return reply_str(resp_buf, resp_cap, resp_len, 200, "OK");
    }

    /* POST /api/clear */
    if (method == BLE_METHOD_POST && path_is(path, "/api/clear")) {
        int cycles = 2;
        char v[16];
        const char *q = strchr(path, '?');
        if (q && kv_get(q + 1, "cycles", v, sizeof(v))) cycles = atoi(v);
        if (cycles < 1) cycles = 1;
        if (cycles > 4) cycles = 4;
        int r = frame_clear_cycles(cycles);
        if (r != 0) return reply_str(resp_buf, resp_cap, resp_len, 500, "clear failed");
        return reply_str(resp_buf, resp_cap, resp_len, 200, "OK");
    }

    /* POST /api/factory */
    if (method == BLE_METHOD_POST && path_is(path, "/api/factory")) {
        settings_factory_reset();
        carousel_factory_wipe();
        /* Return OK first? Note: ble_worker_task sends response right after return,
           so schedule restart on a timer so the BLE notification reaches the client! */
        static esp_timer_handle_t s_rst_tmr = NULL;
        if (!s_rst_tmr) {
            const esp_timer_create_args_t ta = {
                .callback = (esp_timer_cb_t)esp_restart,
                .name = "factory_rst",
            };
            esp_timer_create(&ta, &s_rst_tmr);
        }
        esp_timer_start_once(s_rst_tmr, 600 * 1000);
        return reply_str(resp_buf, resp_cap, resp_len, 200, "OK");
    }

    /* Carousel endpoints */
    if (method == BLE_METHOD_GET && path_is(path, "/api/carousel/list")) {
        int st = carousel_json_list(resp_buf, resp_cap);
        *resp_len = strlen(resp_buf);
        return st;
    }
    if (method == BLE_METHOD_POST && path_is(path, "/api/carousel/del")) {
        int st = carousel_del(body, resp_buf, resp_cap, err, sizeof(err));
        if (st != 200) return reply_str(resp_buf, resp_cap, resp_len, st, err);
        *resp_len = strlen(resp_buf);
        return 200;
    }
    if (method == BLE_METHOD_POST && path_is(path, "/api/carousel/advance")) {
        int st = carousel_advance(resp_buf, resp_cap, err, sizeof(err));
        if (st != 200) return reply_str(resp_buf, resp_cap, resp_len, st, err);
        *resp_len = strlen(resp_buf);
        return 200;
    }
    if (method == BLE_METHOD_POST && path_is(path, "/api/carousel/cfg")) {
        int st = carousel_cfg(body, resp_buf, resp_cap, err, sizeof(err));
        if (st != 200) return reply_str(resp_buf, resp_cap, resp_len, st, err);
        *resp_len = strlen(resp_buf);
        return 200;
    }

    /* Calendar / Time endpoints */
    if (method == BLE_METHOD_GET && path_is(path, "/api/time")) {
        int st = calendar_json_state(resp_buf, resp_cap, 0);
        *resp_len = strlen(resp_buf);
        return st;
    }
    if (method == BLE_METHOD_POST && path_is(path, "/api/time")) {
        int st = calendar_set_time(body, resp_buf, resp_cap, err, sizeof(err));
        if (st != 200) return reply_str(resp_buf, resp_cap, resp_len, st, err);
        *resp_len = strlen(resp_buf);
        return 200;
    }
    if (method == BLE_METHOD_POST && path_is(path, "/api/calendar/cfg")) {
        int st = calendar_cfg(body, resp_buf, resp_cap, err, sizeof(err));
        if (st != 200) return reply_str(resp_buf, resp_cap, resp_len, st, err);
        *resp_len = strlen(resp_buf);
        return 200;
    }
    if (method == BLE_METHOD_POST && path_is(path, "/api/calendar/show")) {
        int st = calendar_show_now(resp_buf, resp_cap, err, sizeof(err));
        if (st != 200) return reply_str(resp_buf, resp_cap, resp_len, st, err);
        *resp_len = strlen(resp_buf);
        return 200;
    }

    /* Todo endpoints */
    if (method == BLE_METHOD_GET && path_is(path, "/api/todo")) {
        return reply_str(resp_buf, resp_cap, resp_len, 200, todo_get_doc());
    }
    if (method == BLE_METHOD_POST && path_is(path, "/api/todo")) {
        int st = todo_set_doc(body, body_len, err, sizeof(err));
        if (st != 200) return reply_str(resp_buf, resp_cap, resp_len, st, err);
        return reply_str(resp_buf, resp_cap, resp_len, 200, todo_get_doc());
    }

    return reply_str(resp_buf, resp_cap, resp_len, 404, "not found");
}

/* ---------------- 后台任务 ---------------- */

static void frame_task(void *arg)
{
    (void)arg;
    for (;;) {
        frame_wait();
        if (frame_display_pending() == 0) {
            power_activity();
        }
    }
}

#define SMART_SLEEP_GRACE_S 60

static void idle_monitor_task(void *arg)
{
    (void)arg;
    uint32_t last_log_s = 0;
    for (;;) {
        /* 智能轻睡态每 5s 醒一次检查日历/轮播，最大化 Light Sleep 占比；活跃态每秒检查 */
        vTaskDelay(pdMS_TO_TICKS(power_is_smart_sleeping() ? 5000 : 1000));
        calendar_awake_tick();
        (void)carousel_awake_tick();

        if (!power_is_smart_sleeping()) {
            if (ble_svc_client_count() == 0 && !frame_pending_display()) {
                uint32_t idle = power_idle_s();
                if (idle >= SMART_SLEEP_GRACE_S) {
                    power_smart_sleep();
                    last_log_s = 0;
                } else if (idle > 0 && (idle % 15 == 0) && idle != last_log_s) {
                    last_log_s = idle;
                    ESP_LOGI(TAG, "[PM] ACTIVE grace countdown: %lus / %ds (no BLE client)",
                             (unsigned long)idle, SMART_SLEEP_GRACE_S);
                }
            } else {
                power_activity();
                last_log_s = 0;
            }
        }
    }
}

/* ---------------- 主入口 ---------------- */

void app_main(void)
{
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    const char *chip_name = "ESP32-C3";
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
    const char *chip_name = "ESP32-S3";
#else
    const char *chip_name = "ESP32";
#endif
    ESP_LOGE(TAG, "=== MoInk %s | %s | BLE WebBluetooth ===", MOINK_VERSION, chip_name);

    uint32_t wake = power_wakeup_causes();
    bool auto_wake = (wake & (1u << ESP_SLEEP_WAKEUP_TIMER)) != 0;
    power_set_auto_wake(auto_wake);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    settings_init();
    power_init();
    store_init();
    carousel_init();
    calendar_init();
    todo_init();

    if (epd_init() != 0) {
        ESP_LOGE(TAG, "EPD init failed");
    }
    epd_set_panel((epd_panel_t)settings_get()->panel);
    epd_set_a1_mode(settings_get()->a1_mode);
    epd_set_hflip(settings_get()->hflip != 0);

    frame_init();
    ota_web_confirm();

    calendar_display_sync(auto_wake);
    calendar_boot_catchup((wake & (1u << ESP_SLEEP_WAKEUP_UNDEFINED)) != 0);

    if (auto_wake) {
        bool ticked = false;
        bool failed = false;
        if (calendar_next_in_s() == 1) {
            if (calendar_boot_tick() == 0) ticked = true;
            else failed = true;
        } else if (carousel_next_in_s() == 1) {
            if (carousel_boot_tick() == 0) ticked = true;
            else failed = true;
        }
        if (ticked && power_hotspot_in_s() != 1) {
            power_enter_deep_sleep();
        }
        if (!ticked && !failed && power_hotspot_in_s() != 1 &&
            !frame_pending_display() && power_next_wake_s() > BOOT_IDLE_S) {
            ESP_LOGE(TAG, "woke early, nothing due for %lus, back to sleep",
                     (unsigned long)power_next_wake_s());
            power_enter_deep_sleep();
        }
    }
    power_mark_hotspot_wake();

    ble_svc_set_handler(api_dispatch);
    ble_svc_init();

    calendar_display_sync(0);
    xTaskCreate(frame_task, "frame", 4096, NULL, 5, NULL);
    xTaskCreate(idle_monitor_task, "idle_mon", 3072, NULL, 4, NULL);
    /* 按键休眠/唤醒已禁用，不创建 button_task */

    ESP_LOGE(TAG, "ready: BLE '%s' (heap %lu)",
             ble_svc_name(), (unsigned long)esp_get_free_heap_size());
}
