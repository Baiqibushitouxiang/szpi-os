/* RGB565 数据由 LCD_CAM 写入 PSRAM，缓存失效范围须落在本帧独占的缓存行内。 */
#include "ll_cam.h"
#include "esp_log.h"

static const char *TAG = "drv.camera_align";
uint8_t __real_ll_cam_get_dma_align(cam_obj_t *cam);
#ifdef SZPI_CAMERA_RX_BLOCK
void szpi_camera_apply_rx_block(cam_obj_t *cam);
#endif
bool __real_ll_cam_start(cam_obj_t *cam, int frame_pos);

uint8_t __wrap_ll_cam_get_dma_align(cam_obj_t *cam)
{
#ifdef SZPI_CAMERA_RX_BLOCK
    szpi_camera_apply_rx_block(cam);
#endif
    uint8_t alignment = __real_ll_cam_get_dma_align(cam);
    if (alignment < CONFIG_ESP32S3_DATA_CACHE_LINE_SIZE) {
        alignment = CONFIG_ESP32S3_DATA_CACHE_LINE_SIZE;
    }
    ESP_LOGD(TAG, "frame alignment %u", alignment);
    return alignment;
}

bool __wrap_ll_cam_start(cam_obj_t *cam, int frame_pos)
{
    if (cam->psram_mode && !cam->jpeg_mode) {
        /* HAL 在 VSYNC 按描述符的实际写入长度验收本帧。复用前清零，
         * 否则短帧未触达的尾部会沿用上一帧的长度，也通过整帧检查。 */
        cam_dma_desc_t *dma = cam->frames[frame_pos].dma;
        for (uint32_t i = 0; i < cam->dma_node_cnt; ++i) {
            dma[i].length = 0;
        }
    }
    return __real_ll_cam_start(cam, frame_pos);
}
