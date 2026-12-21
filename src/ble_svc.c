#include "ble_svc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_att.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "carousel.h"
#include "frame.h"
#include "ota_web.h"
#include "power.h"
#include "settings.h"
#include "store.h"

static const char *TAG = "ble_svc";

/* Packet types on CTRL characteristic */
#define PKT_REQ_START   0x01
#define PKT_REQ_ABORT   0x03
#define PKT_PING        0x04

#define PKT_RESP_START  0x81
#define PKT_RESP_END    0x82
#define PKT_UPLOAD_ACK  0x83

/* Upload flow-control window (bytes) — matches OTA flash sector size */
#define UPLOAD_WINDOW   4096u

/* Max small request/response buffer */
#define SMALL_RX_MAX    2048
#define SMALL_TX_MAX    2048

/* Built-in TX/RX activity LED: ESP32-C3 SuperMini onboard blue LED (GPIO8, active-low) */
#ifndef BLE_LED_GPIO
#if defined(CONFIG_IDF_TARGET_ESP32C3)
#define BLE_LED_GPIO        8
#define BLE_LED_ACTIVE_LOW  1
#else
#define BLE_LED_GPIO        -1
#define BLE_LED_ACTIVE_LOW  0
#endif
#endif

#define BLE_LED_ON_LEVEL    (BLE_LED_ACTIVE_LOW ? 0 : 1)
#define BLE_LED_OFF_LEVEL   (BLE_LED_ACTIVE_LOW ? 1 : 0)
#define BLE_LED_ON_US       (30 * 1000)
#define BLE_LED_OFF_US      (40 * 1000)

/*
 * 128-bit UUIDs (little-endian for BLE_UUID128_INIT):
 *   SVC : 4d6f496e-6b00-4000-8000-000000000001
 *   CTRL: 4d6f496e-6b00-4000-8000-000000000002
 *   DATA: 4d6f496e-6b00-4000-8000-000000000003
 */
static const ble_uuid128_t UUID_SVC = BLE_UUID128_INIT(
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80,
    0x00, 0x40, 0x00, 0x6b, 0x6e, 0x49, 0x6f, 0x4d);

static const ble_uuid128_t UUID_CTRL = BLE_UUID128_INIT(
    0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80,
    0x00, 0x40, 0x00, 0x6b, 0x6e, 0x49, 0x6f, 0x4d);

static const ble_uuid128_t UUID_DATA = BLE_UUID128_INIT(
    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80,
    0x00, 0x40, 0x00, 0x6b, 0x6e, 0x49, 0x6f, 0x4d);

static uint16_t s_ctrl_val_handle;
static uint16_t s_data_val_handle;

static volatile uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static volatile uint16_t s_mtu = 23;
static volatile bool s_ctrl_sub = false;
static volatile bool s_data_sub = false;
static volatile bool s_started = false;
static volatile bool s_slow_adv = false;
static uint8_t s_own_addr_type;
static char s_dev_name[SETT_SSID_MAX] = "MoInk";

static ble_api_handler_t s_api_handler = NULL;

/* ---------------- Request session state ---------------- */

typedef enum {
    STREAM_NONE = 0,
    STREAM_SMALL,
    STREAM_FRAME,
    STREAM_CAROUSEL_ADD,
    STREAM_OTA,
} stream_mode_t;

typedef enum {
    WORK_NONE = 0,
    WORK_RUN_API,
    WORK_FINISH_FRAME,
    WORK_FINISH_CAROUSEL_ADD,
    WORK_OTA_FLUSH,
    WORK_OTA_FINISH,
    WORK_SEND_CAROUSEL_FRAME,
} work_kind_t;

static struct {
    bool active;
    uint8_t req_id;
    uint8_t method;
    char path[96];
    uint32_t body_len;
    uint32_t rx_len;
    stream_mode_t mode;
    bool failed;
    char err_msg[64];
} s_req;

static uint8_t s_rx_small[SMALL_RX_MAX + 1];
static char s_tx_small[SMALL_TX_MAX];

/* 4KB OTA staging buffer: NimBLE fills it up to UPLOAD_WINDOW, worker flushes to flash */
static uint8_t s_ota_buf[UPLOAD_WINDOW];
static volatile size_t s_ota_fill = 0;
static volatile uint32_t s_ota_rx_snap = 0;

/* Worker task synchronization */
static SemaphoreHandle_t s_work_sem = NULL;
static volatile work_kind_t s_work_kind = WORK_NONE;
static volatile int s_car_frame_idx = -1;

/* ---------------- TX/RX Activity LED ---------------- */

#if BLE_LED_GPIO >= 0
typedef enum {
    LED_IDLE = 0,
    LED_ON,
    LED_COOLDOWN,
} led_state_t;

static portMUX_TYPE s_led_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t s_led_tmr = NULL;
static led_state_t s_led_state = LED_IDLE;
static bool s_led_pending = false;

static void led_timer_cb(void *arg)
{
    (void)arg;
    int level = -1;
    uint64_t next_us = 0;

    taskENTER_CRITICAL(&s_led_mux);
    if (s_led_state == LED_ON) {
        s_led_state = LED_COOLDOWN;
        level = BLE_LED_OFF_LEVEL;
        next_us = BLE_LED_OFF_US;
    } else if (s_led_state == LED_COOLDOWN) {
        if (s_led_pending) {
            s_led_pending = false;
            s_led_state = LED_ON;
            level = BLE_LED_ON_LEVEL;
            next_us = BLE_LED_ON_US;
        } else {
            s_led_state = LED_IDLE;
        }
    }
    taskEXIT_CRITICAL(&s_led_mux);

    if (level >= 0) {
        gpio_set_level(BLE_LED_GPIO, level);
    }
    if (next_us > 0 && s_led_tmr) {
        esp_timer_start_once(s_led_tmr, next_us);
    }
}

static void ble_led_init(void)
{
    gpio_set_level(BLE_LED_GPIO, BLE_LED_OFF_LEVEL);
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BLE_LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(BLE_LED_GPIO, BLE_LED_OFF_LEVEL);

    if (!s_led_tmr) {
        const esp_timer_create_args_t ta = {
            .callback = led_timer_cb,
            .name = "ble_led",
        };
        if (esp_timer_create(&ta, &s_led_tmr) != ESP_OK) {
            ESP_LOGW(TAG, "ble_led timer create failed");
            s_led_tmr = NULL;
        }
    }
}

static void ble_led_pulse(void)
{
    if (!s_led_tmr) return;

    bool start = false;
    taskENTER_CRITICAL(&s_led_mux);
    if (s_led_state == LED_IDLE) {
        s_led_state = LED_ON;
        s_led_pending = false;
        start = true;
    } else {
        s_led_pending = true;
    }
    taskEXIT_CRITICAL(&s_led_mux);

    if (start) {
        gpio_set_level(BLE_LED_GPIO, BLE_LED_ON_LEVEL);
        esp_timer_start_once(s_led_tmr, BLE_LED_ON_US);
    }
}

static void ble_led_off(void)
{
    if (s_led_tmr) {
        esp_timer_stop(s_led_tmr);
    }
    taskENTER_CRITICAL(&s_led_mux);
    s_led_state = LED_IDLE;
    s_led_pending = false;
    taskEXIT_CRITICAL(&s_led_mux);
    if (s_led_tmr) {
        esp_timer_stop(s_led_tmr);
    }
    gpio_set_level(BLE_LED_GPIO, BLE_LED_OFF_LEVEL);
}
#else
static inline void ble_led_init(void) {}
static inline void ble_led_pulse(void) {}
static inline void ble_led_off(void) {}
#endif

/* ---------------- Helpers ---------------- */

static uint32_t get_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_u16_le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void put_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint16_t crc16_update(uint16_t crc, const uint8_t *d, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)d[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
                                 : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static size_t att_chunk_len(void)
{
    uint16_t m = s_mtu;
    if (m < 23) m = 23;
    size_t c = (size_t)(m - 3);
    if (c > 509) c = 509;
    return c;
}

/* Send a notification with retry on temporary mbuf exhaustion. */
static int notify_send(uint16_t val_handle, const uint8_t *data, size_t len)
{
    uint16_t ch = s_conn_handle;
    if (ch == BLE_HS_CONN_HANDLE_NONE) return -1;

    for (int retry = 0; retry < 80; retry++) {
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) return -1;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
        if (!om) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        int rc = ble_gatts_notify_custom(ch, val_handle, om);
        if (rc == 0) {
            ble_led_pulse();
            return 0;
        }
        if (rc == BLE_HS_ENOMEM || rc == BLE_HS_EBUSY) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        ESP_LOGW(TAG, "notify failed rc=%d", rc);
        return -1;
    }
    ESP_LOGW(TAG, "notify timeout");
    return -1;
}

static void send_upload_ack(uint8_t req_id, uint32_t received)
{
    uint8_t pkt[6];
    pkt[0] = PKT_UPLOAD_ACK;
    pkt[1] = req_id;
    put_u32_le(pkt + 2, received);
    notify_send(s_ctrl_val_handle, pkt, sizeof(pkt));
}

static void send_resp_buf(uint8_t req_id, int status, const uint8_t *body, size_t len)
{
    size_t max_pkt = att_chunk_len();
    if (max_pkt < 20) max_pkt = 20;

    uint8_t pkt[512];
    pkt[0] = PKT_RESP_START;
    pkt[1] = req_id;
    put_u16_le(pkt + 2, (uint16_t)status);
    put_u32_le(pkt + 4, (uint32_t)len);

    size_t inline_cap = max_pkt - 8;
    size_t first = (len < inline_cap) ? len : inline_cap;
    if (first > 0 && body) memcpy(pkt + 8, body, first);

    if (notify_send(s_ctrl_val_handle, pkt, 8 + first) != 0) return;

    if (first < len && body) {
        uint16_t crc = 0xFFFF;
        crc = crc16_update(crc, body, len);
        size_t off = first;
        while (off < len) {
            size_t chunk = len - off;
            if (chunk > max_pkt) chunk = max_pkt;
            if (notify_send(s_data_val_handle, body + off, chunk) != 0) return;
            off += chunk;
        }
        uint8_t end_pkt[4];
        end_pkt[0] = PKT_RESP_END;
        end_pkt[1] = req_id;
        put_u16_le(end_pkt + 2, crc);
        notify_send(s_ctrl_val_handle, end_pkt, sizeof(end_pkt));
    }
}

static void send_resp_str(uint8_t req_id, int status, const char *s)
{
    size_t n = s ? strlen(s) : 0;
    send_resp_buf(req_id, status, (const uint8_t *)s, n);
}

static void abort_active_stream(void)
{
    if (!s_req.active) return;
    if (s_req.mode == STREAM_FRAME || s_req.mode == STREAM_CAROUSEL_ADD) {
        frame_rx_abort();
    } else if (s_req.mode == STREAM_OTA) {
        ota_ble_abort();
    }
    s_req.active = false;
    s_req.mode = STREAM_NONE;
    s_ota_fill = 0;
}

static void trigger_work(work_kind_t kind)
{
    s_work_kind = kind;
    if (s_work_sem) xSemaphoreGive(s_work_sem);
}

/* ---------------- Worker task (flash / EPD / heavy ops) ---------------- */

static void stream_carousel_frame_task(uint8_t req_id, int idx)
{
    uint8_t slot = 0;
    store_meta_t m;
    char err[64] = "";
    int st = carousel_get_frame_meta(idx, &slot, &m, err, sizeof(err));
    if (st != 200) {
        send_resp_str(req_id, st, err[0] ? err : "no frame");
        return;
    }

    size_t max_pkt = att_chunk_len();
    if (max_pkt < 20) max_pkt = 20;

    uint8_t hdr[8];
    hdr[0] = PKT_RESP_START;
    hdr[1] = req_id;
    put_u16_le(hdr + 2, 200);
    put_u32_le(hdr + 4, m.len);
    if (notify_send(s_ctrl_val_handle, hdr, sizeof(hdr)) != 0) return;

    static uint8_t chunk[512];
    uint32_t off = 0;
    uint16_t crc = 0xFFFF;
    while (off < m.len) {
        size_t n = m.len - off;
        if (n > max_pkt) n = max_pkt;
        if (n > sizeof(chunk)) n = sizeof(chunk);
        if (store_slot_read_span(slot, off, chunk, (uint32_t)n) != 0) return;
        crc = crc16_update(crc, chunk, n);
        if (notify_send(s_data_val_handle, chunk, n) != 0) return;
        power_activity();
        off += (uint32_t)n;
    }

    uint8_t end_pkt[4];
    end_pkt[0] = PKT_RESP_END;
    end_pkt[1] = req_id;
    put_u16_le(end_pkt + 2, crc);
    notify_send(s_ctrl_val_handle, end_pkt, sizeof(end_pkt));
}

static void ble_worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_work_sem, portMAX_DELAY);
        work_kind_t k = s_work_kind;
        s_work_kind = WORK_NONE;
        if (k == WORK_NONE) continue;

        uint8_t req_id = s_req.req_id;
        power_activity();

        if (k == WORK_RUN_API) {
            size_t rlen = 0;
            int st = 404;
            if (s_api_handler) {
                st = s_api_handler(s_req.method, s_req.path,
                                   s_rx_small, s_req.rx_len,
                                   s_tx_small, sizeof(s_tx_small), &rlen);
            }
            s_req.active = false;
            send_resp_buf(req_id, st, (const uint8_t *)s_tx_small, rlen);

        } else if (k == WORK_SEND_CAROUSEL_FRAME) {
            int idx = s_car_frame_idx;
            s_req.active = false;
            stream_carousel_frame_task(req_id, idx);

        } else if (k == WORK_FINISH_FRAME) {
            char err[64] = "";
            int r = -1;
            if (!s_req.failed) {
                r = frame_rx_finish_display(err, sizeof(err));
            } else {
                frame_rx_abort();
                strlcpy(err, s_req.err_msg, sizeof(err));
            }
            s_req.active = false;
            if (r == 0) {
                send_resp_str(req_id, 200, "OK");
            } else {
                send_resp_str(req_id, 400, err[0] ? err : "frame failed");
            }

        } else if (k == WORK_FINISH_CAROUSEL_ADD) {
            char err[64] = "";
            char out[64] = "";
            int st = 400;
            if (!s_req.failed) {
                uint16_t w = 0, h = 0;
                uint32_t flen = 0;
                if (frame_rx_finish_locked(&w, &h, &flen, err, sizeof(err)) == 0) {
                    st = carousel_commit_locked_frame(w, h, flen, out, sizeof(out), err, sizeof(err));
                }
            } else {
                frame_rx_abort();
                strlcpy(err, s_req.err_msg, sizeof(err));
            }
            s_req.active = false;
            if (st == 200) {
                send_resp_str(req_id, 200, out);
            } else {
                send_resp_str(req_id, st, err[0] ? err : "add failed");
            }

        } else if (k == WORK_OTA_FLUSH) {
            size_t n = s_ota_fill;
            uint32_t snap = s_ota_rx_snap;
            char err[64] = "";
            if (!s_req.failed && n > 0) {
                if (ota_ble_feed(s_ota_buf, n, err, sizeof(err)) != 0) {
                    s_req.failed = true;
                    strlcpy(s_req.err_msg, err, sizeof(s_req.err_msg));
                }
            }
            s_ota_fill = 0;
            if (s_req.failed) {
                ota_ble_abort();
                s_req.active = false;
                send_resp_str(req_id, 500, s_req.err_msg[0] ? s_req.err_msg : "ota write failed");
            } else {
                send_upload_ack(req_id, snap);
            }

        } else if (k == WORK_OTA_FINISH) {
            size_t n = s_ota_fill;
            char err[64] = "";
            if (!s_req.failed && n > 0) {
                if (ota_ble_feed(s_ota_buf, n, err, sizeof(err)) != 0) {
                    s_req.failed = true;
                    strlcpy(s_req.err_msg, err, sizeof(s_req.err_msg));
                }
            }
            s_ota_fill = 0;
            if (!s_req.failed) {
                if (ota_ble_finish(err, sizeof(err)) == 0) {
                    s_req.active = false;
                    send_resp_str(req_id, 200, "OK firmware, rebooting");
                    vTaskDelay(pdMS_TO_TICKS(800));
                    esp_restart();
                } else {
                    s_req.failed = true;
                    strlcpy(s_req.err_msg, err, sizeof(s_req.err_msg));
                }
            }
            if (s_req.failed) {
                ota_ble_abort();
                s_req.active = false;
                send_resp_str(req_id, 400, s_req.err_msg[0] ? s_req.err_msg : "ota failed");
            }
        }
    }
}

/* ---------------- Incoming DATA chunk handler ---------------- */

static void handle_body_bytes(const uint8_t *data, size_t len)
{
    if (!s_req.active || len == 0) return;

    uint32_t remain = (s_req.body_len > s_req.rx_len) ? (s_req.body_len - s_req.rx_len) : 0;
    if (len > remain) len = remain;
    if (len == 0) return;

    uint32_t prev = s_req.rx_len;
    s_req.rx_len += (uint32_t)len;
    power_activity();

    if (s_req.mode == STREAM_SMALL) {
        if (prev + len <= SMALL_RX_MAX) {
            memcpy(s_rx_small + prev, data, len);
            s_rx_small[s_req.rx_len] = '\0';
        } else {
            s_req.failed = true;
            strlcpy(s_req.err_msg, "body too large", sizeof(s_req.err_msg));
        }
        if (s_req.rx_len >= s_req.body_len) {
            if (s_req.failed) {
                uint8_t rid = s_req.req_id;
                s_req.active = false;
                send_resp_str(rid, 400, s_req.err_msg);
            } else {
                trigger_work(WORK_RUN_API);
            }
        }
        return;
    }

    if (s_req.mode == STREAM_FRAME || s_req.mode == STREAM_CAROUSEL_ADD) {
        if (!s_req.failed) {
            if (frame_rx_feed(data, len, s_req.err_msg, sizeof(s_req.err_msg)) != 0) {
                s_req.failed = true;
            }
        }
        if (s_req.rx_len >= s_req.body_len) {
            trigger_work(s_req.mode == STREAM_FRAME ? WORK_FINISH_FRAME : WORK_FINISH_CAROUSEL_ADD);
        } else if ((s_req.rx_len / UPLOAD_WINDOW) > (prev / UPLOAD_WINDOW)) {
            if (s_req.failed) {
                uint8_t rid = s_req.req_id;
                char emsg[64];
                strlcpy(emsg, s_req.err_msg, sizeof(emsg));
                abort_active_stream();
                send_resp_str(rid, 400, emsg[0] ? emsg : "frame error");
            } else {
                send_upload_ack(s_req.req_id, s_req.rx_len);
            }
        }
        return;
    }

    if (s_req.mode == STREAM_OTA) {
        if (!s_req.failed) {
            if (s_ota_fill + len <= sizeof(s_ota_buf)) {
                memcpy(s_ota_buf + s_ota_fill, data, len);
                s_ota_fill += len;
            } else {
                s_req.failed = true;
                strlcpy(s_req.err_msg, "ota buffer overflow", sizeof(s_req.err_msg));
            }
        }
        if (s_req.rx_len >= s_req.body_len) {
            trigger_work(WORK_OTA_FINISH);
        } else if (s_ota_fill >= UPLOAD_WINDOW) {
            s_ota_rx_snap = s_req.rx_len;
            trigger_work(WORK_OTA_FLUSH);
        }
    }
}

/* ---------------- Incoming CTRL packet handler ---------------- */

static int parse_query_int(const char *path, const char *key, int *out)
{
    const char *q = strchr(path, '?');
    if (!q) return 0;
    q++;
    size_t klen = strlen(key);
    while (*q) {
        const char *amp = strchr(q, '&');
        size_t seg = amp ? (size_t)(amp - q) : strlen(q);
        if (seg > klen && strncmp(q, key, klen) == 0 && q[klen] == '=') {
            *out = atoi(q + klen + 1);
            return 1;
        }
        q = amp ? amp + 1 : NULL;
        if (!q) break;
    }
    return 0;
}

static void handle_ctrl_write(const uint8_t *buf, size_t len)
{
    if (len < 2) return;
    uint8_t type = buf[0];
    uint8_t req_id = buf[1];
    power_activity();

    if (type == PKT_PING) {
        return;
    }
    if (type == PKT_REQ_ABORT) {
        abort_active_stream();
        return;
    }
    if (type != PKT_REQ_START) return;

    /* [0x01][req_id][method][body_len:4 LE][path_len:1][path...][inline_body...] */
    if (len < 8) return;
    uint8_t method = buf[2];
    uint32_t body_len = get_u32_le(buf + 3);
    uint8_t path_len = buf[7];
    if (path_len == 0 || path_len >= sizeof(s_req.path) || (size_t)(8 + path_len) > len) {
        send_resp_str(req_id, 400, "bad req header");
        return;
    }

    abort_active_stream();

    memset(&s_req, 0, sizeof(s_req));
    s_req.active = true;
    s_req.req_id = req_id;
    s_req.method = method;
    s_req.body_len = body_len;
    memcpy(s_req.path, buf + 8, path_len);
    s_req.path[path_len] = '\0';

    const uint8_t *inline_body = buf + 8 + path_len;
    size_t inline_len = len - (size_t)(8 + path_len);

    /* Special GET streaming endpoint: /api/carousel/frame?i=k */
    if (method == BLE_METHOD_GET && strncmp(s_req.path, "/api/carousel/frame", 19) == 0) {
        int idx = -1;
        if (!parse_query_int(s_req.path, "i", &idx)) {
            s_req.active = false;
            send_resp_str(req_id, 400, "bad index");
            return;
        }
        s_car_frame_idx = idx;
        trigger_work(WORK_SEND_CAROUSEL_FRAME);
        return;
    }

    /* Streaming POST endpoints */
    if (method == BLE_METHOD_POST && strcmp(s_req.path, "/api/frame") == 0) {
        s_req.mode = STREAM_FRAME;
        if (frame_rx_begin(body_len, s_req.err_msg, sizeof(s_req.err_msg)) != 0) {
            s_req.active = false;
            send_resp_str(req_id, 400, s_req.err_msg);
            return;
        }
    } else if (method == BLE_METHOD_POST && strcmp(s_req.path, "/api/carousel/add") == 0) {
        s_req.mode = STREAM_CAROUSEL_ADD;
        if (store_slots() == 0) {
            s_req.active = false;
            send_resp_str(req_id, 400, "no store partition");
            return;
        }
        if (frame_rx_begin(body_len, s_req.err_msg, sizeof(s_req.err_msg)) != 0) {
            s_req.active = false;
            send_resp_str(req_id, 400, s_req.err_msg);
            return;
        }
    } else if (method == BLE_METHOD_POST && strcmp(s_req.path, "/api/upload") == 0) {
        s_req.mode = STREAM_OTA;
        s_ota_fill = 0;
        if (ota_ble_begin(body_len, s_req.err_msg, sizeof(s_req.err_msg)) != 0) {
            s_req.active = false;
            send_resp_str(req_id, 400, s_req.err_msg);
            return;
        }
    } else {
        s_req.mode = STREAM_SMALL;
        if (body_len > SMALL_RX_MAX) {
            s_req.active = false;
            send_resp_str(req_id, 400, "body too large");
            return;
        }
        s_rx_small[0] = '\0';
    }

    if (body_len == 0) {
        if (s_req.mode == STREAM_SMALL) {
            trigger_work(WORK_RUN_API);
        } else {
            abort_active_stream();
            send_resp_str(req_id, 400, "empty body");
        }
        return;
    }

    if (inline_len > 0) {
        handle_body_bytes(inline_body, inline_len);
    }
}

/* ---------------- GATT Server callbacks ---------------- */

static int gatt_chr_access(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    uint16_t om_len = OS_MBUF_PKTLEN(ctxt->om);
    if (om_len == 0 || om_len > 512) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    static uint8_t flat[512];
    uint16_t copied = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, flat, om_len, &copied) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    if (attr_handle == s_ctrl_val_handle) {
        ble_led_pulse();
        handle_ctrl_write(flat, copied);
    } else if (attr_handle == s_data_val_handle) {
        ble_led_pulse();
        handle_body_bytes(flat, copied);
    }
    return 0;
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &UUID_SVC.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &UUID_CTRL.u,
                .access_cb = gatt_chr_access,
                .val_handle = &s_ctrl_val_handle,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = &UUID_DATA.u,
                .access_cb = gatt_chr_access,
                .val_handle = &s_data_val_handle,
                .flags = BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY,
            },
            { 0 },
        },
    },
    { 0 },
};

/* ---------------- Advertising & GAP ---------------- */

static void build_dev_name(void)
{
    const moink_settings_t *s = settings_get();
    if (s->ap_ssid[0]) {
        strlcpy(s_dev_name, s->ap_ssid, sizeof(s_dev_name));
    } else {
        uint8_t mac[6] = { 0 };
        esp_read_mac(mac, ESP_MAC_BT);
        snprintf(s_dev_name, sizeof(s_dev_name), "MoInk-%02X%02X", mac[4], mac[5]);
    }
    /* Advertising scan response name max ~29 bytes */
    if (strlen(s_dev_name) > 26) s_dev_name[26] = '\0';
}

static int gap_event_cb(struct ble_gap_event *event, void *arg);

static void start_advertising(void)
{
    struct ble_hs_adv_fields adv = { 0 };
    adv.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    adv.uuids128 = &UUID_SVC;
    adv.num_uuids128 = 1;
    adv.uuids128_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&adv);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv_set_fields failed: %d", rc);
        return;
    }

    struct ble_hs_adv_fields rsp = { 0 };
    rsp.name = (uint8_t *)s_dev_name;
    rsp.name_len = (uint8_t)strlen(s_dev_name);
    rsp.name_is_complete = 1;

    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGE(TAG, "adv_rsp_set_fields failed: %d", rc);
        return;
    }

    struct ble_gap_adv_params params = { 0 };
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    if (s_slow_adv) {
        /* 智能轻睡态：500ms ~ 600ms 慢速广播（单位 0.625ms），间隙自动进入 Light Sleep */
        params.itvl_min = 800;
        params.itvl_max = 960;
    } else {
        /* 活跃态 / 断开 60s 宽限期：30ms ~ 60ms 高速广播，秒连 */
        params.itvl_min = 48;
        params.itvl_max = 96;
    }

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event_cb, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "adv_start failed: %d", rc);
    } else {
        ESP_LOGI(TAG, "[BLE] advertising as '%s' (%s: %ums)",
                 s_dev_name, s_slow_adv ? "SLOW/SMART_SLEEP" : "FAST/ACTIVE",
                 s_slow_adv ? 500 : 30);
    }
}

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            s_mtu = ble_att_mtu(s_conn_handle);
            power_smart_wake("ble_connect");
            ESP_LOGI(TAG, "[BLE] CONNECT handle=%u mtu=%u -> ACTIVE", s_conn_handle, s_mtu);
            /* Request fast connection interval (7.5ms - 15ms) for snappy frame transfer */
            struct ble_gap_upd_params upd = {
                .itvl_min = 6,
                .itvl_max = 12,
                .latency = 0,
                .supervision_timeout = 400,
            };
            ble_gap_update_params(s_conn_handle, &upd);
        } else {
            ESP_LOGW(TAG, "[BLE] connect failed status=%d, restarting adv", event->connect.status);
            start_advertising();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "[BLE] DISCONNECT reason=%d -> ACTIVE 60s grace window (fast adv)", event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_ctrl_sub = false;
        s_data_sub = false;
        s_mtu = 23;
        s_slow_adv = false;
        abort_active_stream();
        power_smart_wake("ble_disconnect");
        start_advertising();
        return 0;

    case BLE_GAP_EVENT_MTU:
        s_mtu = event->mtu.value;
        ESP_LOGI(TAG, "MTU updated: %u", s_mtu);
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_ctrl_val_handle) {
            s_ctrl_sub = event->subscribe.cur_notify != 0;
        } else if (event->subscribe.attr_handle == s_data_val_handle) {
            s_data_sub = event->subscribe.cur_notify != 0;
        }
        ESP_LOGI(TAG, "subscribe attr=%u notify=%u",
                 event->subscribe.attr_handle, event->subscribe.cur_notify);
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) start_advertising();
        return 0;

    default:
        return 0;
    }
}

static void on_ble_reset(int reason)
{
    ESP_LOGE(TAG, "NimBLE reset reason=%d", reason);
}

static void on_ble_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ensure_addr failed: %d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "infer_auto failed: %d", rc);
        return;
    }
    ble_svc_gap_device_name_set(s_dev_name);
    start_advertising();
}

static void nimble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ---------------- Public API ---------------- */

void ble_svc_set_handler(ble_api_handler_t fn)
{
    s_api_handler = fn;
}

void ble_svc_init(void)
{
    if (s_started) return;

    ble_led_init();
    build_dev_name();

    s_work_sem = xSemaphoreCreateBinary();
    xTaskCreate(ble_worker_task, "ble_work", 6144, NULL, 5, NULL);

    ESP_ERROR_CHECK(nimble_port_init());

    ble_hs_cfg.reset_cb = on_ble_reset;
    ble_hs_cfg.sync_cb = on_ble_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    ble_att_set_preferred_mtu(517);

    ble_svc_gap_init();
    ble_svc_gatt_init();

    ESP_ERROR_CHECK(ble_gatts_count_cfg(s_gatt_svcs));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(s_gatt_svcs));
    ESP_ERROR_CHECK(ble_svc_gap_device_name_set(s_dev_name));

    nimble_port_freertos_init(nimble_host_task);
    s_started = true;
    ESP_LOGE(TAG, "BLE started as '%s'", s_dev_name);
}

void ble_svc_set_slow_adv(bool slow)
{
    if (s_slow_adv == slow) return;
    s_slow_adv = slow;
    if (!s_started) return;
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_adv_stop();
        start_advertising();
    }
}

void ble_svc_apply_name(void)
{
    build_dev_name();
    if (!s_started) return;
    ble_svc_gap_device_name_set(s_dev_name);
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_adv_stop();
        start_advertising();
    }
}

void ble_svc_stop(void)
{
    if (!s_started) return;
    s_started = false;
    abort_active_stream();
    ble_gap_adv_stop();
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    nimble_port_stop();
    nimble_port_deinit();
    ble_led_off();
}

int ble_svc_client_count(void)
{
    return (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) ? 1 : 0;
}

const char *ble_svc_name(void)
{
    return s_dev_name;
}
