/* 在本目录运行 cc -I. ../camera_cache_align.c test_camera_dma_start.c -o test，再运行 test。 */
#include "ll_cam.h"
#include "../../src/camera_probe.h"
#include "esp_log.h"
#include <assert.h>

static const char *TAG = "drv.camera_dma_test";
enum { NODE_COUNT = 40, NODE_BYTES = 3840 };
static unsigned nodes_received;

bool __wrap_ll_cam_start(cam_obj_t *cam, int frame_pos);

uint8_t __real_ll_cam_get_dma_align(cam_obj_t *cam)
{
    (void)cam;
    return 16;
}

bool __real_ll_cam_start(cam_obj_t *cam, int frame_pos)
{
    cam_dma_desc_t *dma = cam->frames[frame_pos].dma;
    for (unsigned i = 0; i < nodes_received; ++i) {
        dma[i].length = dma[i].size;
    }
    return true;
}

/* 与 cam_hal.c 在 VSYNC 时使用同一判据。 */
static bool frame_complete(const cam_dma_desc_t *dma)
{
    unsigned written = 0, capacity = 0;
    for (unsigned i = 0; i < NODE_COUNT; ++i) {
        written += dma[i].length;
        capacity += dma[i].size;
    }
    return written == capacity;
}

static void test_raw_probe(void)
{
    static uint8_t buf[320 * 240 * 2];
    const unsigned row = 120 * 640;
    for (unsigned x = 0; x < 320; ++x) {
        buf[row + x * 2] = 0xf8;
        buf[row + x * 2 + 1] = (uint8_t)x;
    }
    camera_probe_sample_t first, next;
    assert(!camera_probe_sample(buf, sizeof(buf) - 1, &first));
    assert(camera_probe_sample(buf, sizeof(buf), &first));
    const unsigned raw_x[] = {299, 259, 219, 179, 139, 99, 59, 19};
    for (unsigned i = 0; i < CAM_PROBE_POINTS; ++i)
        assert(first.pixels[i] == (0xf800u | (uint8_t)raw_x[i]));

    buf[row - 1] ^= 1;
    assert(camera_probe_sample(buf, sizeof(buf), &next));
    assert(next.row_hash[0] != first.row_hash[0] && next.row_hash[1] == first.row_hash[1]);
    buf[row - 1] ^= 1;
    buf[row + 299 * 2] ^= 0x04;
    assert(camera_probe_sample(buf, sizeof(buf), &next));
    assert(next.row_hash[0] == first.row_hash[0] && next.row_hash[1] != first.row_hash[1]);
    assert((first.pixels[0] ^ next.pixels[0]) == 0x0400);
}

int main(void)
{
    test_raw_probe();
    cam_dma_desc_t ring[NODE_COUNT] = {0};
    cam_dma_desc_t other[NODE_COUNT] = {0};
    cam_frame_t frames[] = {{other}, {ring}};
    cam_obj_t cam = {.psram_mode = true, .dma_node_cnt = NODE_COUNT, .frames = frames};
    for (unsigned i = 0; i < NODE_COUNT; ++i) {
        ring[i].size = NODE_BYTES;
        other[i].size = other[i].length = NODE_BYTES;
    }

    nodes_received = NODE_COUNT;
    assert(__real_ll_cam_start(&cam, 1) && frame_complete(ring));
    nodes_received = NODE_COUNT - 1;
    assert(__real_ll_cam_start(&cam, 1) && frame_complete(ring)); /* 复现旧路径误收短帧 */
    assert(__wrap_ll_cam_start(&cam, 1) && !frame_complete(ring));
    assert(ring[NODE_COUNT - 1].length == 0 && frame_complete(other));
    nodes_received = NODE_COUNT;
    assert(__wrap_ll_cam_start(&cam, 1) && frame_complete(ring));
    nodes_received = 0;
    assert(__wrap_ll_cam_start(&cam, 1) && !frame_complete(ring));

    /* JPEG 与内部 DMA 不使用这个逐帧判据。 */
    cam.jpeg_mode = true;
    assert(__wrap_ll_cam_start(&cam, 0) && frame_complete(other));
    cam.jpeg_mode = false;
    cam.psram_mode = false;
    assert(__wrap_ll_cam_start(&cam, 0) && frame_complete(other));
    ESP_LOGD(TAG, "PASS");
    return 0;
}
