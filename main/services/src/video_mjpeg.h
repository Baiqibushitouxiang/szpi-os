/* SPDX-License-Identifier: MIT
 * 有界原始 MJPEG 解析器；不依赖 LVGL、任务或硬件。
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef enum {
    VJ_OK = 0, VJ_STOP, VJ_BAD_STREAM, VJ_TRUNCATED, VJ_TOO_LARGE,
    VJ_UNSUPPORTED, VJ_BAD_DIMENSIONS, VJ_DIMENSIONS_CHANGED, VJ_MISSING_DHT
} vj_result_t;
typedef struct {
    const uint8_t *data;
    size_t size;
    uint16_t width, height;
    uint32_t index;
} vj_frame_t;
typedef vj_result_t (*vj_frame_cb)(const vj_frame_t *frame, void *user);
typedef struct {
    uint8_t *buffer;
    size_t capacity, used;
    uint16_t max_width, max_height, width, height, fixed_width, fixed_height;
    uint32_t frames;
    unsigned state, marker, remaining, length_hi, prefix_size;
    uint8_t prefix[32];
    unsigned have_sof, have_dht, have_sos;
    vj_result_t error;
    vj_frame_cb callback;
    void *user;
} vj_parser_t;
void vj_init(vj_parser_t *p, uint8_t *buffer, size_t capacity,
             uint16_t max_width, uint16_t max_height, vj_frame_cb cb, void *user);
vj_result_t vj_feed(vj_parser_t *p, const void *data, size_t size);
vj_result_t vj_finish(vj_parser_t *p);
const char *vj_result_name(vj_result_t result);
