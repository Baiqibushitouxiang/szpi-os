#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int esp_err_t;
typedef struct {
    uint8_t dma_num, jpeg_mode;
    bool psram_mode;
    uint16_t width, height;
    uint32_t frame_cnt, recv_size, dma_node_buffer_size;
} cam_obj_t;
