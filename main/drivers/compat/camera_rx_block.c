/* S3 的 QVGA 预览在共享 PSRAM 上用 64 字节接收块；释放通道前恢复旧值。 */
#include "ll_cam.h"
#include "esp_log.h"
#include "hal/gdma_ll.h"

static const char *TAG = "drv.camera_block";
/* esp32-camera 同时只有一个采集会话。 */
static cam_obj_t *s_owner;
static unsigned s_original_bytes;

#ifdef SZPI_CAMERA_CAPTURE_CHECK
#include <stdatomic.h>
static atomic_bool s_block64;

void szpi_camera_bench_block64(bool enable)
{
    atomic_store(&s_block64, enable);
}
#endif

void szpi_camera_apply_rx_block(cam_obj_t *cam)
{
    if (!cam || (s_owner && cam != s_owner) || !cam->psram_mode || cam->jpeg_mode ||
        cam->frame_cnt != 2 || cam->width != 320 ||
        cam->height != 240 || cam->recv_size != 320 * 240 * 2 ||
        !cam->dma_node_buffer_size || cam->dma_node_buffer_size % 64) return;
    unsigned old_code = GDMA.channel[cam->dma_num].in.conf1.in_ext_mem_bk_size;
    if (old_code > 2) return;
    if (!s_owner) {
        s_owner = cam;
        s_original_bytes = 16u << old_code;
    }
    unsigned bytes = 64;
#ifdef SZPI_CAMERA_CAPTURE_CHECK
    if (!atomic_load(&s_block64)) bytes = 16;
#endif
    /* 此时通道已初始化，尚未分配帧和启动接收。上层按寄存器读回值对齐帧首。 */
    gdma_ll_rx_set_burst_size(&GDMA, cam->dma_num, bytes);
    unsigned actual = 16u << GDMA.channel[cam->dma_num].in.conf1.in_ext_mem_bk_size;
    ESP_LOGI(TAG, "rx_block=%u actual=%u bytes_per_node=%u", bytes, actual,
             (unsigned)cam->dma_node_buffer_size);
}

esp_err_t __real_ll_cam_deinit(cam_obj_t *cam);
esp_err_t __wrap_ll_cam_deinit(cam_obj_t *cam)
{
    if (cam && cam == s_owner) {
        gdma_ll_rx_set_burst_size(&GDMA, cam->dma_num, s_original_bytes);
        s_owner = NULL;
    }
    return __real_ll_cam_deinit(cam);
}
