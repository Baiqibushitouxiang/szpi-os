#pragma once
#include <stdint.h>

typedef struct {
    struct {
        struct {
            struct { uint32_t in_ext_mem_bk_size; } conf1;
        } in;
    } channel[3];
} gdma_dev_t;
extern gdma_dev_t GDMA;
void gdma_ll_rx_set_burst_size(gdma_dev_t *dev, uint32_t channel, uint32_t bytes);
