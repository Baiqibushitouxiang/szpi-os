/* 主机测试只模拟 S3 描述符的长度回写及帧槽选择。 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define CONFIG_ESP32S3_DATA_CACHE_LINE_SIZE 64

typedef struct {
    uint32_t size, length;
} cam_dma_desc_t;

typedef struct {
    cam_dma_desc_t *dma;
} cam_frame_t;

typedef struct {
    bool psram_mode, jpeg_mode;
    uint32_t dma_node_cnt;
    cam_frame_t *frames;
} cam_obj_t;
