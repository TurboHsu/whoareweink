#ifndef MOINK_CALENDAR_H
#define MOINK_CALENDAR_H

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define CAL_TOD_MAX_S     86399
#define CAL_TOD_DEFAULT_S 60
#define CAL_TZ_DEFAULT_S  (8 * 3600)
#define CAL_TZ_MAX_S      (14 * 3600)
#define CAL_MIN_EPOCH     1577836800
#define CAL_MAX_EPOCH     4102444799

void calendar_init(void);
int calendar_clock_synced(void);
uint32_t calendar_next_in_s(void);
int calendar_today(int *y, int *mo, int *d, int *hh, int *mm, int *ss, int *wd);
int calendar_boot_tick(void);
void calendar_boot_catchup(int screen_unknown);
void calendar_display_sync(int on);
void calendar_awake_tick(void);
int calendar_on(void);
int calendar_set_off(void);

/* Transport-agnostic API handlers */
int calendar_json_state(char *out, size_t outcap, int car_off);
int calendar_set_time(const char *body, char *out, size_t outcap, char *err_msg, size_t err_cap);
int calendar_cfg(const char *body, char *out, size_t outcap, char *err_msg, size_t err_cap);
int calendar_show_now(char *out, size_t outcap, char *err_msg, size_t err_cap);

#endif /* MOINK_CALENDAR_H */
