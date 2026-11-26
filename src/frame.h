#ifndef MOINK_FRAME_H
#define MOINK_FRAME_H

#include <stddef.h>
#include <stdint.h>

/*
 * 帧格式 v1/v2（api = 2）：16 字节头（大端）+ 2bpp 载荷。
 *
 *   偏移 0-1   魔数 0xA5 0x5A
 *   偏移 2     格式版本：1 = 768x552 载荷；2 = A1 原生 800x600 载荷
 *   偏移 3     面板类型（0=A0 / 1=A1，信息性字段）
 *   偏移 4-5   宽（BE）
 *   偏移 6-7   高（BE）
 *   偏移 8-11  载荷长度（BE）
 *   偏移 12-13 CRC16/CCITT-FALSE（poly 0x1021, init 0xFFFF，载荷字节）
 *   偏移 14-15 保留（0）
 */

#define FRAME_HDR_LEN            16
#define FRAME_MAGIC0             0xA5
#define FRAME_MAGIC1             0x5A
#define FRAME_FMT_VERSION        1
#define FRAME_FMT_VERSION_NATIVE 2

void frame_init(void);
size_t frame_buf_len(void);
void frame_wait(void);
int frame_clear_cycles(int cycles);

/* Streaming frame receiver (transport-agnostic, used by BLE) */
int frame_rx_begin(size_t total_len, char *err_msg, size_t err_cap);
int frame_rx_feed(const uint8_t *data, size_t len, char *err_msg, size_t err_cap);
int frame_rx_finish_display(char *err_msg, size_t err_cap);
int frame_rx_finish_locked(uint16_t *w, uint16_t *h, uint32_t *len, char *err_msg, size_t err_cap);
void frame_rx_abort(void);

void frame_unlock(void);
uint8_t *frame_buf(void);
int frame_show_slot(uint8_t slot);
void frame_queue_slot(uint8_t slot);
int frame_display_pending(void);
int frame_pending_display(void);

typedef int (*frame_draw_fn)(uint8_t *fb, void *user);
int frame_render_display(uint16_t w, uint16_t h, frame_draw_fn draw, void *user);
int frame_render_queue(uint16_t w, uint16_t h, frame_draw_fn draw, void *user);

#endif /* MOINK_FRAME_H */
