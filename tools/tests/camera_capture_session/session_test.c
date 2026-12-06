#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned log_lines, warnings, locks;
static bool oom, irq_context;
static int64_t clock_us;
static int64_t esp_timer_get_time(void) { return ++clock_us; }
#define DRAM_ATTR
#define IRAM_ATTR
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define heap_caps_calloc(n, s, caps) (oom ? NULL : calloc(n, s))
#define heap_caps_free free
#define ESP_LOGI(tag, ...) do { assert(!irq_context && !locks); ++log_lines; printf(__VA_ARGS__); puts(""); } while (0)
typedef unsigned portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) do { assert(!(m)[0]); ++(m)[0]; ++locks; } while (0)
#define portEXIT_CRITICAL(m) do { assert((m)[0]); --(m)[0]; --locks; } while (0)
#include "camera_capture_session.h"

typedef struct { unsigned length, size; } desc_t;
typedef struct { desc_t *dma; unsigned en; } slot_t;
typedef struct { unsigned event_queue, state, dma_node_cnt; slot_t frames[2]; } cam_obj_t;
static unsigned reads;
static unsigned ll_cam_dma_desc_get_length(desc_t *d) { ++reads; return d->length; }
static unsigned ll_cam_dma_desc_get_size(desc_t *d) { ++reads; return d->size; }
typedef int BaseType_t;
typedef enum { CAM_IN_SUC_EOF_EVENT, CAM_VSYNC_EVENT } cam_event_t;
enum { pdTRUE = 1, CAM_STATE_IDLE = 0 };
static bool queue_ok;
#define xQueueSendFromISR(q, e, w) (queue_ok)
#define CAM_WARN_THROTTLE(counter, text) do { ++(counter); ++warnings; } while (0)
static void ll_cam_stop(cam_obj_t *cam) { (void)cam; }
#include "irq.inc"

static void finish(cam_obj_t *cam_obj, int frame_pos)
{
    cam_obj->frames[frame_pos].en = 0;
#include "decision.inc"
}

int main(void)
{
    desc_t ring[] = {{64,64}, {64,64}, {64,64}};
    cam_obj_t cam = {.dma_node_cnt = 3, .frames = {{NULL,0}, {ring,0}}};
    szpi_capture_begin(320, 240, 2);
    szpi_capture_descriptor_bins(3);
    irq_context = true;
    queue_ok = true;
    ll_cam_send_event(&cam, CAM_VSYNC_EVENT, NULL);
    queue_ok = false;
    ll_cam_send_event(&cam, CAM_VSYNC_EVENT, NULL);
    irq_context = false;
    assert(szpi_capture.irq == 2 && szpi_capture.irq_dropped == 1 && !warnings && !reads);
    finish(&cam, 1);
    assert(cam.frames[1].en == 0);
    ring[1].length = 60; ring[2].length = 0;
    finish(&cam, 1);
    assert(cam.frames[1].en == 1);
    ring[1].length = 59;
    finish(&cam, 1);
    ring[1].length = 64;
    finish(&cam, 1);
    ring[2].length = 64;
    finish(&cam, 1);
    assert(reads == 30 && !warnings && !log_lines);
    assert(szpi_capture.complete == 2 && szpi_capture.short_frames == 3);
    assert(szpi_capture.short_by_slot[0] == 0 && szpi_capture.short_by_slot[1] == 3);
    assert(szpi_capture.first_at == 2 && szpi_capture.first_idx == 1);
    assert(szpi_capture.first_node_missing == 4 && szpi_capture.first_frame_missing == 68);
    assert(szpi_capture.last_at == 4 && szpi_capture.max_frame_missing == 69);
    assert(szpi_capture.longest_streak == 3 && szpi_capture.streak == 0);
    assert(szpi_capture.bins[1].hits == 2 && szpi_capture.bins[2].hits == 1);
    assert(szpi_capture.bins[1].min_node_missing == 4 && szpi_capture.bins[1].max_node_missing == 5);
    szpi_capture_end();
    assert(log_lines == 4 && !szpi_capture.active && !szpi_capture.bins);
    szpi_capture_end();
    assert(log_lines == 4);
    oom = true;
    szpi_capture_begin(320, 240, 1);
    szpi_capture_descriptor_bins(3);
    assert(!szpi_capture.complete && !szpi_capture.irq && !szpi_capture.short_frames);
    ring[0].length = 0;
    finish(&cam, 1);
    assert(szpi_capture.short_frames == 1 && !szpi_capture.bins && szpi_capture.first_idx == 0);
    szpi_capture_end();
    assert(szpi_capture_session_id == 2 && log_lines == 6);
    finish(&cam, 1);
    assert(warnings == 1 && cam.frames[1].en == 1 && log_lines == 6);
    return 0;
}
