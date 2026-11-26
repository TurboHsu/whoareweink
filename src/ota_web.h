#ifndef MOINK_OTA_WEB_H
#define MOINK_OTA_WEB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void ota_web_confirm(void);
void ota_web_confirm_flush(void);

typedef struct {
    char run[17];
    char state[16];
    char other[17];
    char other_state[16];
} ota_web_status_t;

void ota_web_status(ota_web_status_t *out);
const char *ota_web_page_version(void);

/* Streaming firmware OTA over BLE */
int ota_ble_begin(size_t total_len, char *err_msg, size_t err_cap);
int ota_ble_feed(const uint8_t *data, size_t len, char *err_msg, size_t err_cap);
int ota_ble_finish(char *err_msg, size_t err_cap);
void ota_ble_abort(void);

#endif /* MOINK_OTA_WEB_H */
