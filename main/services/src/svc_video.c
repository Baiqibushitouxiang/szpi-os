/* SPDX-License-Identifier: MIT
 * Services - 按需 MJPEG 解码；所有共享字段受短临界区保护。
 */
#include "svc_video.h"
#include "svc_storage.h"
#include "video_mjpeg.h"
#include "jpeg_decoder.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "svc.video";
enum { SLOT_FREE, SLOT_DECODING, SLOT_READY, SLOT_DISPLAY };
struct svc_video {
    char path[256];
    unsigned fps, references;
    bool cancel;
    svc_video_status_t status;
    uint8_t *rgb[2];
    unsigned state[2];
    uint32_t frame_index[2];
    uint16_t width, height;
    size_t pixel_bytes;
    int64_t due;
    uint8_t *scratch;
    vj_parser_t parser;
};
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static svc_video_t *s_reading;

static bool cancelled(svc_video_t *v)
{
    portENTER_CRITICAL(&s_lock);
    bool value = v->cancel;
    portEXIT_CRITICAL(&s_lock);
    return value;
}
static void destroy(svc_video_t *v)
{
    heap_caps_free(v->rgb[0]);
    heap_caps_free(v->rgb[1]);
    heap_caps_free(v->scratch);
    heap_caps_free(v->parser.buffer);
    heap_caps_free(v);
}
static void set_error(svc_video_t *v, esp_err_t error, const char *detail)
{
    portENTER_CRITICAL(&s_lock);
    v->status.error = error;
    v->status.detail = detail;
    portEXIT_CRITICAL(&s_lock);
}
static vj_result_t decoded_frame(const vj_frame_t *frame, void *user)
{
    svc_video_t *v = user;
    if (cancelled(v)) return VJ_STOP;
    /* SOF 已经由解析器校验；仅此处按经过限界的尺寸分配两帧。 */
    if (!v->rgb[0]) {
        size_t bytes = (size_t)frame->width * frame->height * 2;
        uint8_t *a = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        uint8_t *b = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        uint8_t *scratch = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!a || !b || !scratch) {
            heap_caps_free(a); heap_caps_free(b); heap_caps_free(scratch);
            set_error(v, ESP_ERR_NO_MEM, "pixel_memory"); return VJ_STOP;
        }
        portENTER_CRITICAL(&s_lock);
        v->rgb[0] = a; v->rgb[1] = b; v->scratch = scratch;
        v->width = frame->width; v->height = frame->height; v->pixel_bytes = bytes;
        portEXIT_CRITICAL(&s_lock);
    }
    /* 上限节奏；慢解码从当前时刻重新排下一帧，不无限追赶旧 deadline。 */
    while (!cancelled(v)) {
        int64_t wait = v->due - esp_timer_get_time();
        if (wait <= 0) break;
        unsigned ms = (unsigned)((wait + 999) / 1000);
        if (ms > 10) ms = 10;
        vTaskDelay(pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1);
    }
    if (cancelled(v)) return VJ_STOP;
    int slot = -1;
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < 2; ++i) if (v->state[i] == SLOT_FREE) { slot = i; break; }
    if (slot < 0) {
        for (int i = 0; i < 2; ++i) if (v->state[i] == SLOT_READY) {
            slot = i; ++v->status.dropped; break;
        }
    }
    if (slot >= 0) v->state[slot] = SLOT_DECODING;
    else ++v->status.dropped;
    portEXIT_CRITICAL(&s_lock);
    if (slot < 0) return VJ_OK;
    esp_jpeg_image_cfg_t cfg = {
        .indata = (uint8_t *)frame->data, .indata_size = (uint32_t)frame->size,
        .outbuf = v->rgb[slot], .outbuf_size = (uint32_t)v->pixel_bytes,
        .out_format = JPEG_IMAGE_FORMAT_RGB565, .out_scale = JPEG_IMAGE_SCALE_0,
        .advanced = { .working_buffer = v->scratch, .working_buffer_size = 8192 },
    };
    esp_jpeg_image_output_t image = {0};
    int64_t begin = esp_timer_get_time();
    esp_err_t err = esp_jpeg_decode(&cfg, &image);
    int64_t end = esp_timer_get_time();
    if (err != ESP_OK || image.width != frame->width || image.height != frame->height ||
        image.output_len != v->pixel_bytes) {
        portENTER_CRITICAL(&s_lock);
        v->state[slot] = SLOT_FREE;
        portEXIT_CRITICAL(&s_lock);
        set_error(v, err == ESP_OK ? ESP_ERR_INVALID_SIZE : err, "jpeg_decode");
        return VJ_STOP;
    }
    portENTER_CRITICAL(&s_lock);
    /* 最多保留一张待发布帧；永远不回收 DISPLAY 槽。 */
    for (int i = 0; i < 2; ++i) if (i != slot && v->state[i] == SLOT_READY) {
        v->state[i] = SLOT_FREE; ++v->status.dropped;
    }
    v->state[slot] = v->cancel ? SLOT_FREE : SLOT_READY;
    v->frame_index[slot] = frame->index;
    ++v->status.decoded; v->status.decode_us += (uint64_t)(end - begin);
    portEXIT_CRITICAL(&s_lock);
    int64_t next = v->due + 1000000 / v->fps;
    v->due = next > end ? next : end;
    return cancelled(v) ? VJ_STOP : VJ_OK;
}
static esp_err_t read_chunk(const void *data, size_t size, void *user)
{
    svc_video_t *v = user;
    if (cancelled(v)) return ESP_ERR_INVALID_STATE;
    vj_result_t result = vj_feed(&v->parser, data, size);
    /* 大片段和坏文件也给低优先级任务一个调度点。 */
    vTaskDelay(1);
    return result == VJ_OK ? ESP_OK : ESP_FAIL;
}
static void video_worker(void *arg)
{
    svc_video_t *v = arg;
    uint8_t *compressed = heap_caps_malloc(65536, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    vj_init(&v->parser, compressed, 65536, 320, 240, decoded_frame, v);
    v->due = esp_timer_get_time();
    esp_err_t err = ESP_ERR_NO_MEM;
    if (compressed) {
        err = svc_storage_stream_read(v->path, NULL, read_chunk, v);
        vj_result_t parse = v->parser.error;
        if (err == ESP_OK) parse = vj_finish(&v->parser);
        if (parse != VJ_OK && parse != VJ_STOP) set_error(v, ESP_ERR_INVALID_RESPONSE, vj_result_name(parse));
        else if (err != ESP_OK && !cancelled(v)) {
            portENTER_CRITICAL(&s_lock);
            bool has_error = v->status.error != ESP_OK;
            portEXIT_CRITICAL(&s_lock);
            if (!has_error) set_error(v, err, "file_read");
        }
    } else set_error(v, err, "decode_memory");
    /* 文件已由同步 stream_read 关闭。UI 引用保护最后显示帧。 */
    heap_caps_free(v->parser.buffer); v->parser.buffer = NULL;
    heap_caps_free(v->scratch); v->scratch = NULL;
    portENTER_CRITICAL(&s_lock);
    v->status.running = false;
    if (s_reading == v) s_reading = NULL;
    bool last = --v->references == 0;
    uint32_t frames = v->status.decoded, dropped = v->status.dropped;
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "exit frames=%lu dropped=%lu", (unsigned long)frames, (unsigned long)dropped);
    if (last) destroy(v);
    vTaskDelete(NULL);
}
esp_err_t svc_video_open(const char *path, unsigned fps, svc_video_t **out)
{
    if (!path || !out || *out || fps < 5 || fps > 25 || strlen(path) >= 256 ||
        (strncmp(path, "/sdcard/", 8) && strncmp(path, "/internal/", 10)) || strstr(path, ".."))
        return ESP_ERR_INVALID_ARG;
    svc_video_t *v = heap_caps_calloc(1, sizeof(*v), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!v) return ESP_ERR_NO_MEM;
    memcpy(v->path, path, strlen(path) + 1);
    v->fps = fps; v->references = 2; v->status.running = true; v->status.detail = "ok";
    portENTER_CRITICAL(&s_lock);
    bool busy = s_reading != NULL;
    if (!busy) s_reading = v;
    portEXIT_CRITICAL(&s_lock);
    if (busy) { destroy(v); return ESP_ERR_INVALID_STATE; }
    TaskHandle_t task;
    if (xTaskCreate(video_worker, "svc_video", 4096, v, 2, &task) != pdPASS) {
        portENTER_CRITICAL(&s_lock);
        s_reading = NULL;
        portEXIT_CRITICAL(&s_lock);
        destroy(v); return ESP_ERR_NO_MEM;
    }
    *out = v;
    return ESP_OK;
}
esp_err_t svc_video_take_frame(svc_video_t *v, svc_video_frame_t *out)
{
    if (!v || !out) return ESP_ERR_INVALID_ARG;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    portENTER_CRITICAL(&s_lock);
    for (unsigned i = 0; i < 2; ++i) if (v->state[i] == SLOT_READY) {
        v->state[i] = SLOT_DISPLAY;
        *out = (svc_video_frame_t){v->rgb[i], v->pixel_bytes, v->width, v->height, v->frame_index[i], i};
        err = ESP_OK; break;
    }
    portEXIT_CRITICAL(&s_lock);
    return err;
}
esp_err_t svc_video_release_frame(svc_video_t *v, unsigned slot)
{
    if (!v || slot > 1) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_lock);
    bool valid = v->state[slot] == SLOT_DISPLAY;
    if (valid) v->state[slot] = SLOT_FREE;
    portEXIT_CRITICAL(&s_lock);
    return valid ? ESP_OK : ESP_ERR_INVALID_STATE;
}
esp_err_t svc_video_get_status(svc_video_t *v, svc_video_status_t *out)
{
    if (!v || !out) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_lock);
    *out = v->status;
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}
esp_err_t svc_video_close(svc_video_t **handle)
{
    if (!handle) return ESP_ERR_INVALID_ARG;
    svc_video_t *v = *handle;
    if (!v) return ESP_OK;
    portENTER_CRITICAL(&s_lock);
    bool held = v->state[0] == SLOT_DISPLAY || v->state[1] == SLOT_DISPLAY;
    if (held) { portEXIT_CRITICAL(&s_lock); return ESP_ERR_INVALID_STATE; }
    v->cancel = true;
    bool last = --v->references == 0;
    *handle = NULL;
    portEXIT_CRITICAL(&s_lock);
    if (last) destroy(v);
    return ESP_OK;
}
