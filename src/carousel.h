#ifndef MOINK_CAROUSEL_H
#define MOINK_CAROUSEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "store.h"

#define CAR_INT_MIN_S  300
#define CAR_INT_MAX_S  86400

void carousel_init(void);
int carousel_enabled(void);
int carousel_switch_on(void);
int carousel_set_off(void);
esp_err_t carousel_set_int(uint32_t v);
uint32_t carousel_next_in_s(void);
int carousel_boot_tick(void);
bool carousel_awake_tick(void);
void carousel_factory_wipe(void);

/* Transport-agnostic API handlers (return HTTP-like status code 200/400/404/500) */
int carousel_json_list(char *out, size_t outcap);
int carousel_get_frame_meta(int idx, uint8_t *slot_out, store_meta_t *meta_out, char *err_msg, size_t err_cap);
int carousel_commit_locked_frame(uint16_t w, uint16_t h, uint32_t len, char *out, size_t outcap, char *err_msg, size_t err_cap);
int carousel_del(const char *body, char *out, size_t outcap, char *err_msg, size_t err_cap);
int carousel_advance(char *out, size_t outcap, char *err_msg, size_t err_cap);
int carousel_cfg(const char *body, char *out, size_t outcap, char *err_msg, size_t err_cap);

#endif /* MOINK_CAROUSEL_H */
