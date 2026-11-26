#include "frame.h"
#include "epd_drv.h"
#include "power.h"
#include "store.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "frame";

static uint8_t *s_fb = NULL;
static size_t s_fb_len = 0;
static SemaphoreHandle_t s_fb_mutex = NULL;
static SemaphoreHandle_t s_frame_ready = NULL;

static volatile int s_pending_slot = -1;
static portMUX_TYPE s_pending_mux = portMUX_INITIALIZER_UNLOCKED;

static uint16_t s_fw = EPD_A1_W, s_fh = EPD_A1_H;

/* Streaming RX state (protected by s_fb_mutex while active) */
static struct {
    bool locked;
    size_t total_len;
    uint8_t hdr[FRAME_HDR_LEN];
    size_t hdr_got;
    uint16_t w, h;
    uint32_t plen;
    uint16_t crc_hdr;
    size_t pay_got;
    uint16_t crc;
} s_rx;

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

#define FB_LEN_SEQ552 (EPD_A1_W / 4 * EPD_A1_H)

void frame_init(void)
{
    size_t want = epd_profile()->buf_len;
    if (want > STORE_FRAME_MAX) want = STORE_FRAME_MAX;

    s_fb = malloc(want);
    if (!s_fb && want > FB_LEN_SEQ552) {
        s_fb = malloc(FB_LEN_SEQ552);
        if (s_fb) {
            want = FB_LEN_SEQ552;
            epd_set_a1_mode(EPD_A1_MODE_SEQ552);
            ESP_LOGE(TAG, "800x600 buffer unavailable, A1 drive mode forced to seq552");
        }
    }

    s_fb_mutex = xSemaphoreCreateBinary();
    xSemaphoreGive(s_fb_mutex);
    s_frame_ready = xSemaphoreCreateBinary();
    if (!s_fb) {
        ESP_LOGE(TAG, "frame buffer unavailable (%u B), display disabled", (unsigned)want);
        return;
    }
    s_fb_len = want;
    s_fw = epd_profile()->w;
    s_fh = epd_profile()->h;
    ESP_LOGE(TAG, "boot stat: fb %u bytes, free heap %u, largest block %u",
             (unsigned)s_fb_len,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

size_t frame_buf_len(void) { return s_fb_len; }
void frame_wait(void) { xSemaphoreTake(s_frame_ready, portMAX_DELAY); }
void frame_unlock(void) { xSemaphoreGive(s_fb_mutex); }
uint8_t *frame_buf(void) { return s_fb; }

static int frame_display_now(void)
{
    if (!s_fb) return -1;
    if (xSemaphoreTake(s_fb_mutex, portMAX_DELAY) != pdTRUE) return -1;
    int r = epd_display_2bpp_wh(s_fb, s_fw, s_fh);
    xSemaphoreGive(s_fb_mutex);
    if (r == 0) epd_panel_deep_sleep();
    return r;
}

int frame_clear_cycles(int cycles)
{
    if (xSemaphoreTake(s_fb_mutex, portMAX_DELAY) != pdTRUE) return -1;
    int r = epd_clear_cycles(cycles);
    xSemaphoreGive(s_fb_mutex);
    if (r == 0) power_activity();
    return r;
}

/* ---------------- Streaming RX ---------------- */

static void set_err(char *err_msg, size_t err_cap, const char *s)
{
    if (err_msg && err_cap > 0) snprintf(err_msg, err_cap, "%s", s);
}

int frame_rx_begin(size_t total_len, char *err_msg, size_t err_cap)
{
    if (!s_fb) {
        set_err(err_msg, err_cap, "no frame buffer");
        return -1;
    }
    if (total_len < FRAME_HDR_LEN + 1 || total_len > FRAME_HDR_LEN + s_fb_len) {
        set_err(err_msg, err_cap, "size mismatch");
        return -1;
    }
    if (xSemaphoreTake(s_fb_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        set_err(err_msg, err_cap, "busy");
        return -1;
    }
    memset(&s_rx, 0, sizeof(s_rx));
    s_rx.locked = true;
    s_rx.total_len = total_len;
    s_rx.crc = 0xFFFF;
    return 0;
}

int frame_rx_feed(const uint8_t *data, size_t len, char *err_msg, size_t err_cap)
{
    if (!s_rx.locked) {
        set_err(err_msg, err_cap, "not started");
        return -1;
    }

    size_t off = 0;
    if (s_rx.hdr_got < FRAME_HDR_LEN) {
        size_t need = FRAME_HDR_LEN - s_rx.hdr_got;
        size_t take = (len < need) ? len : need;
        memcpy(s_rx.hdr + s_rx.hdr_got, data, take);
        s_rx.hdr_got += take;
        off += take;

        if (s_rx.hdr_got == FRAME_HDR_LEN) {
            if (s_rx.hdr[0] != FRAME_MAGIC0 || s_rx.hdr[1] != FRAME_MAGIC1) {
                set_err(err_msg, err_cap, "bad magic");
                return -1;
            }
            if (s_rx.hdr[2] != FRAME_FMT_VERSION && s_rx.hdr[2] != FRAME_FMT_VERSION_NATIVE) {
                set_err(err_msg, err_cap, "bad version");
                return -1;
            }
            s_rx.w = (uint16_t)((s_rx.hdr[4] << 8) | s_rx.hdr[5]);
            s_rx.h = (uint16_t)((s_rx.hdr[6] << 8) | s_rx.hdr[7]);
            s_rx.plen = ((uint32_t)s_rx.hdr[8] << 24) | ((uint32_t)s_rx.hdr[9] << 16) |
                        ((uint32_t)s_rx.hdr[10] << 8) | s_rx.hdr[11];
            s_rx.crc_hdr = (uint16_t)((s_rx.hdr[12] << 8) | s_rx.hdr[13]);

            if ((s_rx.w & 3) || s_rx.plen != (uint32_t)(s_rx.w / 4) * (uint32_t)s_rx.h) {
                set_err(err_msg, err_cap, "len mismatch");
                return -1;
            }
            if (!epd_frame_geom_ok(s_rx.w, s_rx.h, s_rx.plen)) {
                set_err(err_msg, err_cap, "unsupported geometry");
                return -1;
            }
            if (s_rx.total_len != FRAME_HDR_LEN + s_rx.plen) {
                set_err(err_msg, err_cap, "size mismatch");
                return -1;
            }
        }
    }

    if (off < len) {
        size_t rem = len - off;
        if (s_rx.pay_got + rem > s_rx.plen || s_rx.pay_got + rem > s_fb_len) {
            set_err(err_msg, err_cap, "body overflow");
            return -1;
        }
        memcpy(s_fb + s_rx.pay_got, data + off, rem);
        s_rx.crc = crc16_update(s_rx.crc, s_fb + s_rx.pay_got, rem);
        s_rx.pay_got += rem;
    }
    return 0;
}

int frame_rx_finish_locked(uint16_t *w, uint16_t *h, uint32_t *len, char *err_msg, size_t err_cap)
{
    if (!s_rx.locked) {
        set_err(err_msg, err_cap, "not started");
        return -1;
    }
    if (s_rx.hdr_got < FRAME_HDR_LEN || s_rx.pay_got != s_rx.plen) {
        frame_rx_abort();
        set_err(err_msg, err_cap, "body truncated");
        return -1;
    }
    if (s_rx.crc != s_rx.crc_hdr) {
        frame_rx_abort();
        set_err(err_msg, err_cap, "CRC mismatch");
        return -1;
    }
    if (w) *w = s_rx.w;
    if (h) *h = s_rx.h;
    if (len) *len = s_rx.plen;
    s_rx.locked = false; /* ownership of s_fb_mutex transferred to caller */
    return 0;
}

int frame_rx_finish_display(char *err_msg, size_t err_cap)
{
    uint16_t w, h;
    uint32_t plen;
    if (frame_rx_finish_locked(&w, &h, &plen, err_msg, err_cap) != 0) return -1;

    s_fw = w;
    s_fh = h;
    frame_unlock();

    ESP_LOGI(TAG, "frame accepted: %ux%u (%lu bytes), CRC ok", w, h, (unsigned long)plen);
    xSemaphoreGive(s_frame_ready);
    return 0;
}

void frame_rx_abort(void)
{
    if (s_rx.locked) {
        s_rx.locked = false;
        xSemaphoreGive(s_fb_mutex);
    }
}

/* ---------------- Carousel / Render ---------------- */

int frame_show_slot(uint8_t slot)
{
    if (!s_fb) return -1;
    if (xSemaphoreTake(s_fb_mutex, portMAX_DELAY) != pdTRUE) return -1;

    store_meta_t m;
    int r = store_slot_read(slot, s_fb, s_fb_len, &m);
    if (r == 0) {
        s_fw = m.w;
        s_fh = m.h;
        r = epd_display_2bpp_wh(s_fb, s_fw, s_fh);
    }
    xSemaphoreGive(s_fb_mutex);

    if (r == 0) {
        epd_panel_deep_sleep();
        ESP_LOGI(TAG, "slot %u displayed: %ux%u", slot, m.w, m.h);
    } else {
        ESP_LOGW(TAG, "slot %u display failed", slot);
    }
    return r;
}

void frame_queue_slot(uint8_t slot)
{
    portENTER_CRITICAL(&s_pending_mux);
    s_pending_slot = slot;
    portEXIT_CRITICAL(&s_pending_mux);
    xSemaphoreGive(s_frame_ready);
}

int frame_display_pending(void)
{
    portENTER_CRITICAL(&s_pending_mux);
    int slot = s_pending_slot;
    s_pending_slot = -1;
    portEXIT_CRITICAL(&s_pending_mux);

    if (slot >= 0) return frame_show_slot((uint8_t)slot);
    return frame_display_now();
}

int frame_pending_display(void)
{
    if (s_pending_slot >= 0) return 1;
    return s_frame_ready != NULL && uxSemaphoreGetCount(s_frame_ready) > 0;
}

static int render_once(uint16_t w, uint16_t h, frame_draw_fn draw, void *user, int async)
{
    uint32_t len = (uint32_t)(w / 4) * (uint32_t)h;
    if (!s_fb || len > s_fb_len || (w & 3) || !epd_frame_geom_ok(w, h, len)) {
        return -1;
    }
    if (xSemaphoreTake(s_fb_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return -1;
    }
    int r = draw(s_fb, user);
    if (r == 0) {
        s_fw = w;
        s_fh = h;
        if (async) {
            frame_unlock();
            xSemaphoreGive(s_frame_ready);
            return 0;
        }
        r = epd_display_2bpp_wh(s_fb, w, h);
    }
    frame_unlock();
    if (r == 0) epd_panel_deep_sleep();
    return r;
}

int frame_render_display(uint16_t w, uint16_t h, frame_draw_fn draw, void *user)
{
    return render_once(w, h, draw, user, 0);
}

int frame_render_queue(uint16_t w, uint16_t h, frame_draw_fn draw, void *user)
{
    return render_once(w, h, draw, user, 1);
}
