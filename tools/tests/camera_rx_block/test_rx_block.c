#include "ll_cam.h"
#include "hal/gdma_ll.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdlib.h>
#include <string.h>

void szpi_camera_apply_rx_block(cam_obj_t *cam);
esp_err_t __wrap_ll_cam_deinit(cam_obj_t *cam);
#ifdef SZPI_CAMERA_CAPTURE_CHECK
void szpi_camera_bench_block64(bool enable);
#endif

gdma_dev_t GDMA;
static unsigned writes, closes, last_channel, last_bytes;
static cam_obj_t *closing;
static gdma_dev_t expected_at_close;
static esp_err_t close_result;

static cam_obj_t preview(unsigned channel)
{
    return (cam_obj_t){.dma_num = (uint8_t)channel, .psram_mode = true, .frame_cnt = 2,
                       .width = 320, .height = 240, .recv_size = 153600, .dma_node_buffer_size = 3840};
}

void gdma_ll_rx_set_burst_size(gdma_dev_t *dev, uint32_t channel, uint32_t bytes)
{
    assert(dev == &GDMA && channel < 3);
    assert(bytes == 16 || bytes == 32 || bytes == 64);
    dev->channel[channel].in.conf1.in_ext_mem_bk_size = bytes == 64 ? 2u : bytes == 32 ? 1u : 0u;
    ++writes;
    last_channel = channel;
    last_bytes = bytes;
}

esp_err_t __real_ll_cam_deinit(cam_obj_t *cam)
{
    assert(cam == closing);
    for (unsigned i = 0; i < 3; ++i)
        assert(GDMA.channel[i].in.conf1.in_ext_mem_bk_size ==
               expected_at_close.channel[i].in.conf1.in_ext_mem_bk_size);
    ++closes;
    return close_result;
}

static void close_checked(cam_obj_t *cam, const gdma_dev_t *expected, unsigned restore_bytes,
                          esp_err_t result)
{
    unsigned old_writes = writes, old_closes = closes;
    closing = cam;
    expected_at_close = *expected;
    close_result = result;
    assert(__wrap_ll_cam_deinit(cam) == result);
    assert(closes == old_closes + 1);
    assert(writes == old_writes + (restore_bytes != 0));
    if (restore_bytes) assert(last_channel == cam->dma_num && last_bytes == restore_bytes);
}

static void apply_checked(cam_obj_t *cam, unsigned bytes)
{
    unsigned before = writes;
    szpi_camera_apply_rx_block(cam);
    assert(writes == before + 1 && last_channel == cam->dma_num && last_bytes == bytes);
    assert((16u << GDMA.channel[cam->dma_num].in.conf1.in_ext_mem_bk_size) == bytes);
}

#ifdef SZPI_CAMERA_CAPTURE_CHECK
enum { DEFAULT_BYTES = 16 };
#else
enum { DEFAULT_BYTES = 64 };
#endif

static void restore(void)
{
    cam_obj_t cam = preview(1);
    for (unsigned code = 0; code <= 2; ++code) {
        GDMA.channel[1].in.conf1.in_ext_mem_bk_size = code;
        gdma_dev_t initial = GDMA;
        apply_checked(&cam, DEFAULT_BYTES);
        close_checked(&cam, &initial, 16u << code, 0);
    }
}

static void skipped(cam_obj_t *cam)
{
    gdma_dev_t initial = GDMA;
    unsigned before = writes;
    szpi_camera_apply_rx_block(cam);
    assert(writes == before);
    if (cam) close_checked(cam, &initial, 0, 0);
}

static void excluded(void)
{
    cam_obj_t cam = preview(1);
    skipped(NULL);
    cam.frame_cnt = 1; skipped(&cam);
    cam.frame_cnt = 3; skipped(&cam);
    cam = preview(1); cam.psram_mode = false; skipped(&cam);
    cam = preview(1); cam.jpeg_mode = 1; skipped(&cam);
    cam = preview(1); cam.width--; skipped(&cam);
    cam = preview(1); cam.height--; skipped(&cam);
    cam = preview(1); cam.recv_size--; skipped(&cam);
    cam = preview(1); cam.dma_node_buffer_size = 0; skipped(&cam);
    cam.dma_node_buffer_size = 3839; skipped(&cam);
    cam = preview(1); GDMA.channel[1].in.conf1.in_ext_mem_bk_size = 3; skipped(&cam);
}

static void reopen(void)
{
    cam_obj_t a = preview(1), b = preview(2);
    gdma_dev_t initial = GDMA;
    apply_checked(&a, DEFAULT_BYTES);
    apply_checked(&a, DEFAULT_BYTES);
    skipped(&b);
    cam_obj_t same_channel = preview(a.dma_num);
    skipped(&same_channel);
    close_checked(&a, &initial, 32, 0);
    /* 同一对象地址再次打开时，另一使用者可能已经重配通道。 */
    GDMA.channel[1].in.conf1.in_ext_mem_bk_size = 2;
    initial = GDMA;
    apply_checked(&a, DEFAULT_BYTES);
    close_checked(&a, &initial, 64, 0);
    apply_checked(&b, DEFAULT_BYTES);
    close_checked(&b, &initial, 64, 0);
}

static void unwind(void)
{
    cam_obj_t a = preview(1), b = preview(0);
    gdma_dev_t initial = GDMA;
    /* 分配前失败，及应用接收块后分配失败的两种清理时机。 */
    close_checked(&a, &initial, 0, -5);
    apply_checked(&a, DEFAULT_BYTES);
    a.dma_node_buffer_size = 0;
    unsigned before = writes;
    szpi_camera_apply_rx_block(&a);
    assert(writes == before);
    close_checked(&a, &initial, 32, -7);
    close_checked(&a, &initial, 0, -7);
    apply_checked(&b, DEFAULT_BYTES);
    close_checked(&b, &initial, 16, 0);
}

#ifdef SZPI_CAMERA_CAPTURE_CHECK
static void switch_mode(void)
{
    cam_obj_t cam = preview(1);
    gdma_dev_t initial = GDMA;
    apply_checked(&cam, 16);
    szpi_camera_bench_block64(true);
    apply_checked(&cam, 64);
    szpi_camera_bench_block64(false);
    apply_checked(&cam, 16);
    close_checked(&cam, &initial, 32, 0);
    szpi_camera_bench_block64(true);
    apply_checked(&cam, 64);
    close_checked(&cam, &initial, 32, 0);
}
#endif

int main(int argc, char **argv)
{
    assert(argc == 2);
    for (unsigned i = 0; i < 3; ++i) GDMA.channel[i].in.conf1.in_ext_mem_bk_size = i;
    if (!strcmp(argv[1], "restore")) restore();
    else if (!strcmp(argv[1], "excluded")) excluded();
    else if (!strcmp(argv[1], "reopen")) reopen();
    else if (!strcmp(argv[1], "unwind")) unwind();
#ifdef SZPI_CAMERA_CAPTURE_CHECK
    else if (!strcmp(argv[1], "switch")) switch_mode();
#endif
    else return EXIT_FAILURE;
    return EXIT_SUCCESS;
}
