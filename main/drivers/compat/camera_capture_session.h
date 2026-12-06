/* 仅由诊断版 cam_hal.c 引入。描述符由 cam_task 读取，中断只更新两个计数。 */
#pragma once
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <inttypes.h>
#include <string.h>

typedef struct {
    unsigned hits, first_at, last_at;
    unsigned min_node_missing, max_node_missing;
} capture_node_bin_t;

static DRAM_ATTR struct {
    bool active;
    volatile unsigned irq, irq_dropped;
    unsigned idle, read, manual;
    unsigned complete, short_frames, streak, longest_streak;
    unsigned first_at, first_idx, first_node_missing, first_frame_missing, last_at;
    unsigned max_frame_missing, slots, nodes, width, height;
    unsigned short_by_slot[3];
    int64_t start_us;
    capture_node_bin_t *bins;
} szpi_capture;

static unsigned szpi_capture_session_id;
static portMUX_TYPE szpi_capture_mux = portMUX_INITIALIZER_UNLOCKED;

static void szpi_capture_begin(unsigned width, unsigned height, unsigned slots)
{
    memset(&szpi_capture, 0, sizeof(szpi_capture));
    ++szpi_capture_session_id;
    szpi_capture.width = width;
    szpi_capture.height = height;
    szpi_capture.slots = slots;
    szpi_capture.start_us = esp_timer_get_time();
    szpi_capture.active = true;
}

static void szpi_capture_descriptor_bins(unsigned nodes)
{
    szpi_capture.nodes = nodes;
    szpi_capture.bins = heap_caps_calloc(nodes, sizeof(*szpi_capture.bins),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

/* written 与 capacity 来自 HAL 同一次遍历，比较也沿用 HAL 的判据。 */
static void szpi_capture_decision(size_t written, size_t capacity, unsigned idx,
                                  unsigned node_missing, unsigned slot)
{
    portENTER_CRITICAL(&szpi_capture_mux);
    if (written >= capacity) {
        ++szpi_capture.complete;
        szpi_capture.streak = 0;
    } else {
        ++szpi_capture.short_frames;
        unsigned seq = szpi_capture.complete + szpi_capture.short_frames;
        ++szpi_capture.short_by_slot[slot < 2 ? slot : 2];
        unsigned missing = (unsigned)(capacity - written);
        if (szpi_capture.short_frames == 1) {
            szpi_capture.first_at = seq;
            szpi_capture.first_idx = idx;
            szpi_capture.first_node_missing = node_missing;
            szpi_capture.first_frame_missing = missing;
        }
        szpi_capture.last_at = seq;
        if (++szpi_capture.streak > szpi_capture.longest_streak)
            szpi_capture.longest_streak = szpi_capture.streak;
        if (missing > szpi_capture.max_frame_missing) szpi_capture.max_frame_missing = missing;
        if (szpi_capture.bins && idx < szpi_capture.nodes) {
            capture_node_bin_t *bin = &szpi_capture.bins[idx];
            if (!bin->hits) {
                bin->first_at = seq;
                bin->min_node_missing = node_missing;
            }
            ++bin->hits;
            bin->last_at = seq;
            if (node_missing < bin->min_node_missing) bin->min_node_missing = node_missing;
            if (node_missing > bin->max_node_missing) bin->max_node_missing = node_missing;
        }
    }
    portEXIT_CRITICAL(&szpi_capture_mux);
}

/* 调用时 cam_task 已删除，ll_cam_deinit 已释放中断，帧缓冲尚未释放。 */
static void szpi_capture_end(void)
{
    if (!szpi_capture.active) return;
    portENTER_CRITICAL(&szpi_capture_mux);
    szpi_capture.active = false;
    portEXIT_CRITICAL(&szpi_capture_mux);
    unsigned id = szpi_capture_session_id;
    ESP_LOGI("drv.camera_rx", "session=%u elapsed_us=%" PRId64 " size=%ux%u fb=%u nodes=%u vsync_irq=%u queue_drop=%u"
             " task_idle=%u task_read=%u manual_sync=%u full=%u short=%u histogram=%u",
             id, esp_timer_get_time() - szpi_capture.start_us, szpi_capture.width, szpi_capture.height,
             szpi_capture.slots, szpi_capture.nodes,
             szpi_capture.irq, szpi_capture.irq_dropped, szpi_capture.idle, szpi_capture.read,
             szpi_capture.manual, szpi_capture.complete, szpi_capture.short_frames,
             (unsigned)(szpi_capture.bins != NULL));
    if (szpi_capture.short_frames) {
        ESP_LOGI("drv.camera_rx", "session=%u first_short_at=%u first_node=%u node_missing=%u"
                 " frame_missing=%u last_short_at=%u max_frame_missing=%u max_short_run=%u"
                 " short_slot0/1/other=%u/%u/%u",
                 id, szpi_capture.first_at, szpi_capture.first_idx, szpi_capture.first_node_missing,
                 szpi_capture.first_frame_missing, szpi_capture.last_at, szpi_capture.max_frame_missing,
                 szpi_capture.longest_streak, szpi_capture.short_by_slot[0], szpi_capture.short_by_slot[1],
                 szpi_capture.short_by_slot[2]);
    }
    for (unsigned i = 0; szpi_capture.bins && i < szpi_capture.nodes; ++i) {
        const capture_node_bin_t *bin = &szpi_capture.bins[i];
        if (bin->hits)
            ESP_LOGI("drv.camera_rx", "session=%u first_node=%u hits=%u node_missing_min=%u"
                     " node_missing_max=%u first_at=%u last_at=%u", id, i, bin->hits,
                     bin->min_node_missing, bin->max_node_missing, bin->first_at, bin->last_at);
    }
    heap_caps_free(szpi_capture.bins);
    szpi_capture.bins = NULL;
}
