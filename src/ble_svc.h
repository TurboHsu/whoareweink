#ifndef MOINK_BLE_SVC_H
#define MOINK_BLE_SVC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * MoInk BLE GATT Transport (NimBLE)
 *
 * Service UUID: 4d6f496e-6b00-4000-8000-000000000001
 * CTRL    UUID: 4d6f496e-6b00-4000-8000-000000000002  (WRITE, NOTIFY)
 * DATA    UUID: 4d6f496e-6b00-4000-8000-000000000003  (WRITE_NO_RSP, WRITE, NOTIFY)
 */

#define BLE_METHOD_GET  0
#define BLE_METHOD_POST 1

/* Initialize NimBLE stack, register GATT service, start advertising & worker task. */
void ble_svc_init(void);

/* Update advertising name from settings (e.g. after device rename). */
void ble_svc_apply_name(void);

/* Switch BLE advertising cadence: slow=true (500-600ms for smart sleep), slow=false (30-60ms active). */
void ble_svc_set_slow_adv(bool slow);

/* Stop BLE cleanly before entering deep sleep. */
void ble_svc_stop(void);

/* Number of connected BLE clients (0 or 1). */
int ble_svc_client_count(void);

/* Current advertised BLE device name (e.g. "MoInk-XXXX"). */
const char *ble_svc_name(void);

/*
 * Request router callback registered by main.c for non-streaming endpoints
 * (and finalization of small POSTs).
 * Returns HTTP-like status code (200, 400, 404, 500).
 * Writes response payload into resp_buf (up to resp_cap) and sets *resp_len.
 */
typedef int (*ble_api_handler_t)(uint8_t method,
                                 const char *path,
                                 const uint8_t *body, size_t body_len,
                                 char *resp_buf, size_t resp_cap,
                                 size_t *resp_len);

void ble_svc_set_handler(ble_api_handler_t fn);

#endif /* MOINK_BLE_SVC_H */
