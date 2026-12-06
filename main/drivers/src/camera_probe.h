/* 前台板测使用 QVGA RGB565 原始帧，先验证长度，再按预览镜像后的顺序取点。 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { CAM_PROBE_W = 320, CAM_PROBE_H = 240, CAM_PROBE_POINTS = 8 };

typedef struct {
    uint16_t pixels[CAM_PROBE_POINTS];
    uint32_t row_hash[2];
} camera_probe_sample_t;

static inline bool camera_probe_sample(const uint8_t *buf, size_t len, camera_probe_sample_t *out)
{
    const size_t stride = CAM_PROBE_W * 2;
    if (!buf || len != stride * CAM_PROBE_H || !out) return false;
    const uint8_t *middle = buf + stride * (CAM_PROBE_H / 2);
    for (unsigned i = 0; i < CAM_PROBE_POINTS; ++i) {
        unsigned preview_x = (2 * i + 1) * CAM_PROBE_W / (2 * CAM_PROBE_POINTS);
        const uint8_t *p = middle + 2 * (CAM_PROBE_W - 1 - preview_x);
        out->pixels[i] = ((uint16_t)p[0] << 8) | p[1];
    }
    /* probe1 每个 DMA 节点有 6 行，第 119、120 行分属相邻节点。 */
    const uint8_t *row = middle - stride;
    for (unsigned i = 0; i < 2; ++i, row += stride) {
        uint32_t hash = 2166136261u;
        for (size_t x = 0; x < stride; ++x) hash = (hash ^ row[x]) * 16777619u;
        out->row_hash[i] = hash;
    }
    return true;
}
