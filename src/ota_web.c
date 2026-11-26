#include "ota_web.h"
#include "version.h"
#include "settings.h"

#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "ota";

#define OTA_CONFIRM_MS 12000

#if defined(CONFIG_IDF_TARGET_ESP32S3)
#define EXPECT_CHIP_ID 0x0009
#elif defined(CONFIG_IDF_TARGET_ESP32C3)
#define EXPECT_CHIP_ID 0x0005
#else
#define EXPECT_CHIP_ID 0x0009
#endif

static struct {
    bool active;
    const esp_partition_t *part;
    size_t total;
    size_t written;
} s_ota;

static void set_err(char *err_msg, size_t err_cap, const char *s)
{
    if (err_msg && err_cap) snprintf(err_msg, err_cap, "%s", s);
}

static int write_sectors(const esp_partition_t *part, size_t off, const uint8_t *p, size_t n)
{
    size_t done = 0;
    while (n > 0) {
        size_t at = off + done;
        if ((at & 0xFFF) == 0) {
            uint32_t elen = 0x1000;
            if (at + elen > part->size) elen = (uint32_t)(part->size - at);
            if (esp_partition_erase_range(part, at, elen) != ESP_OK) return -1;
        }
        uint32_t room = 0x1000 - (uint32_t)(at & 0xFFF);
        uint32_t w = (n < room) ? (uint32_t)n : room;
        if (esp_partition_write(part, at, p, w) != ESP_OK) return -1;
        done += w;
        p += w;
        n -= w;
    }
    return (int)done;
}

int ota_ble_begin(size_t total_len, char *err_msg, size_t err_cap)
{
    if (total_len == 0) {
        set_err(err_msg, err_cap, "empty image");
        return -1;
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        set_err(err_msg, err_cap, "no ota slot");
        return -1;
    }
    if (total_len > part->size) {
        set_err(err_msg, err_cap, "image too large");
        return -1;
    }
    s_ota.active = true;
    s_ota.part = part;
    s_ota.total = total_len;
    s_ota.written = 0;
    ESP_LOGI(TAG, "BLE OTA start: %u bytes -> %s", (unsigned)total_len, part->label);
    return 0;
}

int ota_ble_feed(const uint8_t *data, size_t len, char *err_msg, size_t err_cap)
{
    if (!s_ota.active || !s_ota.part) {
        set_err(err_msg, err_cap, "ota not started");
        return -1;
    }
    if (s_ota.written == 0 && len > 0 && data[0] != 0xE9) {
        set_err(err_msg, err_cap, "not an ESP32 image");
        return -1;
    }
    if (s_ota.written + len > s_ota.total) {
        set_err(err_msg, err_cap, "ota overflow");
        return -1;
    }
    if (write_sectors(s_ota.part, s_ota.written, data, len) < 0) {
        set_err(err_msg, err_cap, "ota write failed");
        return -1;
    }
    s_ota.written += len;
    return 0;
}

int ota_ble_finish(char *err_msg, size_t err_cap)
{
    if (!s_ota.active || !s_ota.part || s_ota.written != s_ota.total) {
        s_ota.active = false;
        set_err(err_msg, err_cap, "ota incomplete");
        return -1;
    }

    uint8_t hdr[64];
    if (esp_partition_read(s_ota.part, 0, hdr, sizeof(hdr)) != ESP_OK || hdr[0] != 0xE9) {
        s_ota.active = false;
        set_err(err_msg, err_cap, "ota verify failed");
        return -1;
    }
    uint16_t chip_id = (uint16_t)(hdr[0x0C] | (hdr[0x0D] << 8));
    if (chip_id != EXPECT_CHIP_ID ||
        hdr[0x20] != 0x32 || hdr[0x21] != 0x54 || hdr[0x22] != 0xCD || hdr[0x23] != 0xAB) {
        s_ota.active = false;
        set_err(err_msg, err_cap, "chip/app header mismatch");
        return -1;
    }

    if (esp_ota_set_boot_partition(s_ota.part) != ESP_OK) {
        s_ota.active = false;
        set_err(err_msg, err_cap, "set boot failed");
        return -1;
    }

    settings_reset_for_upgrade();
    s_ota.active = false;
    ESP_LOGI(TAG, "BLE OTA done, ready to reboot into %s", s_ota.part->label);
    return 0;
}

void ota_ble_abort(void)
{
    s_ota.active = false;
    s_ota.part = NULL;
    s_ota.written = 0;
}

/* ---------------- Rollback confirmation ---------------- */

static bool s_ota_confirmed = false;

void ota_web_confirm_flush(void)
{
    if (s_ota_confirmed) return;
    s_ota_confirmed = true;
    esp_err_t e = esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGE(TAG, "ota confirm -> %s", esp_err_to_name(e));
}

static void confirm_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(OTA_CONFIRM_MS));
    ota_web_confirm_flush();
    vTaskDelete(NULL);
}

void ota_web_confirm(void)
{
    xTaskCreate(confirm_task, "ota_confirm", 2048, NULL, 5, NULL);
}

static const char *state_name(esp_ota_img_states_t st)
{
    switch (st) {
    case ESP_OTA_IMG_NEW:            return "NEW";
    case ESP_OTA_IMG_PENDING_VERIFY: return "PENDING";
    case ESP_OTA_IMG_VALID:          return "VALID";
    case ESP_OTA_IMG_INVALID:        return "INVALID";
    case ESP_OTA_IMG_ABORTED:        return "ABORTED";
    default:                         return "UNDEFINED";
    }
}

static void slot_state_name(const esp_partition_t *part, char *out, size_t outlen)
{
    if (!part) { snprintf(out, outlen, "-"); return; }
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(part, &st) != ESP_OK) st = ESP_OTA_IMG_UNDEFINED;
    snprintf(out, outlen, "%s", state_name(st));
}

void ota_web_status(ota_web_status_t *out)
{
    if (!out) return;
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    snprintf(out->run, sizeof(out->run), "%s", run ? run->label : "-");
    snprintf(out->other, sizeof(out->other), "%s", other ? other->label : "-");
    slot_state_name(run, out->state, sizeof(out->state));
    slot_state_name(other, out->other_state, sizeof(out->other_state));
}

const char *ota_web_page_version(void)
{
    return MOINK_VERSION;
}
