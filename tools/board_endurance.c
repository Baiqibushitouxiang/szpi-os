/*
 * 板上耐久测试。由基准的构建选项单独加入，调用者等待最终结果。
 * SZPI_ENDURANCE_SMOKE=1 运行 11 分钟；等第一段提交后请求停止，不作为两小时合格记录。
 */
#include "board_endurance.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "fw_app_mgr.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "svc_audio.h"
#include "svc_camera.h"
#include "svc_power.h"
#include "svc_storage.h"

#ifndef SZPI_ENDURANCE_SMOKE
#define SZPI_ENDURANCE_SMOKE 0
#endif

enum {
    SEGMENTS = 12,
    CAMERA_CYCLES = 30,
    SEGMENT_S = 300,
    PCM_BPS = 16000 * 2 * 2,
    SEGMENT_BYTES = SEGMENT_S * PCM_BPS,
    MEETING_S = SZPI_ENDURANCE_SMOKE ? 315 : SEGMENTS * SEGMENT_S,
    RUN_S = SZPI_ENDURANCE_SMOKE ? 660 : 7200,
    PAGE_BYTES = 2048,
    BOOK_BYTES = 10 * 1024 * 1024,
    BOOK_PAGES = BOOK_BYTES / PAGE_BYTES,
    WIDTH = 320,
    HEIGHT = 240,
    FRAME_BYTES = WIDTH * HEIGHT * 2,
};

static const char *TAG = "board.endurance";
typedef struct {
    char dir[20];
    char log[48];
    char book[48];
    char bmp[48];
    uint8_t page[PAGE_BYTES];
    uint8_t readback[PAGE_BYTES];
    int64_t start;
    unsigned cycles;
    unsigned probes;
    unsigned recorded_s;
    uint32_t session_id;
    bool stop_requested;
    bool meeting_done;
    bool recording_seen;
    bool log_ok;
} run_t;

static bool make_run_dir(run_t *r)
{
    for (int i = 0; i < 16; i++) {
        snprintf(r->dir, sizeof(r->dir), "/sdcard/E%07lx",
                 (unsigned long)(esp_random() & 0xfffffff));
        if (mkdir(r->dir, 0777) == 0) {
            snprintf(r->log, sizeof(r->log), "%s/result.log", r->dir);
            snprintf(r->book, sizeof(r->book), "%s/book.txt", r->dir);
            r->log_ok = true;
            return true;
        }
        if (errno != EEXIST) break;
    }
    ESP_LOGE(TAG, "create private TF directory failed errno=%d", errno);
    return false;
}

/* 每条记录立即关闭。意外复位后还能看到最近完成的阶段。 */
static bool report(run_t *r, const char *step, esp_err_t err, uint64_t value)
{
    const uint32_t internal = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    char line[256];
    int n = snprintf(line, sizeof(line),
                     "ms=%lld step=%s err=%s value=%llu camera=%u probes=%u rec_s=%u "
                     "internal=%u min=%u dma_largest=%u psram=%u stack=%u\n",
                     (long long)((esp_timer_get_time() - r->start) / 1000), step,
                     esp_err_to_name(err), (unsigned long long)value, r->cycles, r->probes, r->recorded_s,
                     (unsigned)heap_caps_get_free_size(internal),
                     (unsigned)heap_caps_get_minimum_free_size(internal),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                     (unsigned)uxTaskGetStackHighWaterMark(NULL));
    if (n < 0 || (size_t)n >= sizeof(line)) {
        r->log_ok = false;
        return false;
    }
    if (err == ESP_OK) ESP_LOGI(TAG, "%s", line);
    else ESP_LOGE(TAG, "%s", line);
    if (svc_storage_append(r->log, line, (size_t)n) != ESP_OK) {
        ESP_LOGE(TAG, "cannot persist %s", r->log);
        r->log_ok = false;
    }
    return err == ESP_OK && r->log_ok;
}

static bool remove_test_file(run_t *r, const char *path)
{
    if (unlink(path) == 0 || errno == ENOENT) return true;
    int saved_errno = errno;
    ESP_LOGE(TAG, "unlink %s errno=%d", path, saved_errno);
    return report(r, "unlink", ESP_FAIL, saved_errno);
}

/* 固定长 UTF-8 行，每页首行含页号；错位、截断及损坏都能在回读时发现。 */
static void init_page(run_t *r)
{
    static const char text[] = "        耐久测试 阅读样本 UTF-8";
    enum { LINE = 64 };
    _Static_assert(sizeof(text) <= LINE && PAGE_BYTES % LINE == 0, "book layout");
    memset(r->page, ' ', sizeof(r->page));
    for (size_t pos = 0; pos < PAGE_BYTES; pos += LINE) {
        memcpy(r->page + pos, text, sizeof(text) - 1);
        r->page[pos + LINE - 1] = '\n';
    }
}

static void number_page(run_t *r, unsigned index)
{
    for (int pos = 7; pos >= 0; pos--) {
        r->page[pos] = '0' + index % 10;
        index /= 10;
    }
}

static esp_err_t write_book(run_t *r)
{
    svc_storage_writer_t *writer;
    esp_err_t err = svc_storage_write_open(r->book, &writer);
    if (err != ESP_OK) return err;
    init_page(r);
    for (unsigned i = 0; i < BOOK_PAGES && err == ESP_OK; i++) {
        number_page(r, i);
        err = svc_storage_write_chunk(writer, r->page, PAGE_BYTES);
    }
    esp_err_t closed = svc_storage_write_close(writer);
    return err == ESP_OK ? closed : err;
}

static esp_err_t read_pages(run_t *r, unsigned first, unsigned count)
{
    FILE *fp = fopen(r->book, "rb");
    if (!fp) return ESP_FAIL;
    bool ok = fseek(fp, (long)(first * PAGE_BYTES), SEEK_SET) == 0;
    for (unsigned i = first; ok && i < first + count; i++) {
        number_page(r, i);
        ok = fread(r->readback, 1, PAGE_BYTES, fp) == PAGE_BYTES &&
             memcmp(r->page, r->readback, PAGE_BYTES) == 0;
    }
    if (ok && first + count == BOOK_PAGES) ok = fgetc(fp) == EOF && !ferror(fp);
    return fclose(fp) == 0 && ok ? ESP_OK : ESP_FAIL;
}

/* 相机帧为大端 RGB565，图库解码后的像素为本机字节序。 */
static uint32_t pixel_hash(const uint8_t *p, bool camera)
{
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < FRAME_BYTES; i += 2) {
        unsigned px = camera ? (p[i] << 8) | p[i + 1] : (p[i + 1] << 8) | p[i];
        hash = (hash ^ px) * 16777619u;
    }
    return hash;
}

typedef struct {
    uint32_t hash;
    const char *filename;
    bool named;
    bool matched;
} gallery_check_t;

static lv_obj_tree_walk_res_t match_gallery_image(lv_obj_t *obj, void *user)
{
    gallery_check_t *check = user;
    if (lv_obj_is_hidden(obj)) return LV_OBJ_TREE_WALK_SKIP_CHILDREN;
    if (lv_obj_check_type(obj, &lv_label_class)) {
        if (!strcmp(lv_label_get_text(obj), check->filename)) check->named = true;
    } else if (lv_obj_check_type(obj, &lv_image_class)) {
        const lv_image_dsc_t *d = lv_image_get_src(obj);
        if (d && lv_image_src_get_type(d) == LV_IMAGE_SRC_VARIABLE &&
            d->header.cf == LV_COLOR_FORMAT_RGB565 && d->header.w == WIDTH &&
            d->header.h == HEIGHT && d->header.stride == WIDTH * 2 &&
            d->data && d->data_size == FRAME_BYTES && pixel_hash(d->data, false) == check->hash) {
            check->matched = true;
        }
    }
    return check->matched && check->named ? LV_OBJ_TREE_WALK_END : LV_OBJ_TREE_WALK_NEXT;
}

static lv_obj_tree_walk_res_t match_book_page(lv_obj_t *obj, void *user)
{
    if (lv_obj_is_hidden(obj)) return LV_OBJ_TREE_WALK_SKIP_CHILDREN;
    if (lv_obj_check_type(obj, &lv_label_class) &&
        strncmp(lv_label_get_text(obj), "00000000", 8) == 0) {
        *(bool *)user = true;
        return LV_OBJ_TREE_WALK_END;
    }
    return LV_OBJ_TREE_WALK_NEXT;
}

static esp_err_t view_file(const char *app, const char *path, gallery_check_t *gallery)
{
    char args[80];
    snprintf(args, sizeof(args), "path=%s", path);
    lvgl_port_lock(0);
    esp_err_t err = fw_app_mgr_is_foreground(FW_APP_HOME_NAME)
                        ? fw_app_mgr_launch_with_args(app, args) : ESP_ERR_INVALID_STATE;
    lvgl_port_unlock();
    if (err != ESP_OK) return err;
    bool page = false;
    for (int i = 0; i < 50; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (gallery) break;
        lvgl_port_lock(0);
        bool active = fw_app_mgr_is_foreground(app);
        if (active) lv_obj_tree_walk(lv_screen_active(), match_book_page, &page);
        lvgl_port_unlock();
        if (page || !active) break;
    }
    lvgl_port_lock(0);
    if (fw_app_mgr_is_foreground(app)) {
        if (gallery) {
            lv_obj_tree_walk(lv_screen_active(), match_gallery_image, gallery);
            if (!gallery->matched || !gallery->named) err = ESP_ERR_INVALID_RESPONSE;
            /* 先关闭查看层，让图库释放这次的解码缓冲。 */
            if (fw_app_mgr_back() != ESP_OK) err = ESP_FAIL;
        } else if (!page) err = ESP_ERR_TIMEOUT;
        if (fw_app_mgr_back_to_home() != ESP_OK || !fw_app_mgr_is_foreground(FW_APP_HOME_NAME))
            err = ESP_FAIL;
    } else {
        err = ESP_ERR_INVALID_STATE;
    }
    lvgl_port_unlock();
    return err;
}

enum { PREVIEW_PENDING = -2, PREVIEW_TIMEOUT_MS = 2000 };

/* 主任务可能先超时返回。定时器独占像素和图像对象，直到 LVGL 清理完成才释放槽位。 */
static struct {
    lv_image_dsc_t image;
    lv_obj_t *obj;
    bool drawn;
    int64_t deadline;
    atomic_int result;
} preview_slot;

static void preview_drawn(lv_event_t *event)
{
    (void)event;
    preview_slot.drawn = true;
}

static void preview_tick(lv_timer_t *timer)
{
    esp_err_t result = ESP_ERR_TIMEOUT;
    if (esp_timer_get_time() < preview_slot.deadline) {
        if (!preview_slot.obj) {
            preview_slot.obj = lv_image_create(lv_layer_top());
            if (preview_slot.obj &&
                lv_obj_add_event_cb(preview_slot.obj, preview_drawn, LV_EVENT_DRAW_MAIN_END, NULL)) {
                lv_image_set_src(preview_slot.obj, &preview_slot.image);
                lv_obj_center(preview_slot.obj);
                return;
            }
            result = ESP_ERR_NO_MEM;
        } else if (preview_slot.drawn) {
            result = ESP_OK;
        } else {
            return;
        }
    }
    if (preview_slot.obj) {
        lv_obj_delete(preview_slot.obj);
        lv_image_cache_drop(&preview_slot.image);
        preview_slot.obj = NULL;
    }
    free((void *)preview_slot.image.data);
    preview_slot.image.data = NULL;
    lv_timer_delete(timer);
    atomic_store(&preview_slot.result, result);
}

/* 接收副本所有权；主任务只排定回调并在锁外等候，绘制走正常的屏幕刷新。 */
static esp_err_t preview(uint8_t *pixels)
{
    int64_t deadline = esp_timer_get_time() + PREVIEW_TIMEOUT_MS * 1000;
    if (!lvgl_port_lock(200)) {
        free(pixels);
        return ESP_ERR_TIMEOUT;
    }
    if (atomic_load(&preview_slot.result) == PREVIEW_PENDING) {
        lvgl_port_unlock();
        free(pixels);
        return ESP_ERR_INVALID_STATE;
    }
    preview_slot.image = (lv_image_dsc_t){
        .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565_SWAPPED,
                   .w = WIDTH, .h = HEIGHT, .stride = WIDTH * 2},
        .data_size = FRAME_BYTES, .data = pixels,
    };
    preview_slot.deadline = deadline;
    preview_slot.drawn = false;
    lv_timer_t *timer = lv_timer_create(preview_tick, 20, NULL);
    if (!timer) {
        preview_slot.image.data = NULL;
        lvgl_port_unlock();
        free(pixels);
        return ESP_ERR_NO_MEM;
    }
    atomic_store(&preview_slot.result, PREVIEW_PENDING);
    lv_timer_ready(timer);
    lvgl_port_unlock();
    lvgl_port_task_wake(LVGL_PORT_EVENT_USER, NULL);
    int result;
    while ((result = atomic_load(&preview_slot.result)) == PREVIEW_PENDING) {
        if (esp_timer_get_time() >= deadline) return ESP_ERR_TIMEOUT;
        vTaskDelay(1);
    }
    return result;
}

static void first_capture_slow(void *arg)
{
    ESP_LOGW(TAG, "t_ms=%lld camera.capture.blocked cycle=%u frame=1 waited_ms>=1500",
             (long long)(esp_timer_get_time() / 1000), (unsigned)(uintptr_t)arg);
}

static esp_err_t capture_copy(unsigned cycle, unsigned frame, uint8_t **out)
{
    esp_timer_handle_t alarm = NULL;
    if (frame == 1) {
        esp_timer_create_args_t cfg = {.callback = first_capture_slow,
                                       .arg = (void *)(uintptr_t)cycle, .name = "first_frame"};
        esp_err_t err = esp_timer_create(&cfg, &alarm);
        if (err != ESP_OK) return err;
    }
    svc_camera_frame_t f = {0};
    int64_t start = esp_timer_get_time();
    ESP_LOGI(TAG, "t_ms=%lld camera.capture.begin cycle=%u frame=%u",
             (long long)(start / 1000), cycle, frame);
    if (alarm) {
        esp_err_t err = esp_timer_start_once(alarm, 1500000);
        if (err != ESP_OK) {
            esp_timer_delete(alarm);
            return err;
        }
    }
    esp_err_t err = svc_camera_capture(&f);
    int64_t end = esp_timer_get_time();
    if (alarm) {
        esp_timer_stop(alarm);
        esp_timer_delete(alarm);
    }
    ESP_LOGI(TAG, "t_ms=%lld camera.capture.end cycle=%u frame=%u took_ms=%lld err=%s bytes=%u",
             (long long)(end / 1000), cycle, frame, (long long)((end - start) / 1000),
             esp_err_to_name(err), (unsigned)f.len);
    if (err != ESP_OK) return err;
    if (!f.data || f.jpeg || f.width != WIDTH || f.height != HEIGHT || f.len != FRAME_BYTES) {
        err = ESP_ERR_INVALID_SIZE;
    } else {
        *out = heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (*out) memcpy(*out, f.data, FRAME_BYTES);
        else err = ESP_ERR_NO_MEM;
    }
    svc_camera_release();
    return err;
}

static bool camera_cycle(run_t *r)
{
    if (svc_camera_is_open()) return report(r, "camera.busy", ESP_ERR_INVALID_STATE, 0);
    esp_err_t err = svc_power_wake();
    if (err != ESP_OK) return report(r, "display.wake", err, 0);
    err = svc_camera_open(SVC_CAMERA_FMT_RGB565, SVC_CAMERA_SIZE_QVGA);
    if (err != ESP_OK) return report(r, "camera.open", err, 0);
    sensor_t *sensor = esp_camera_sensor_get();
    unsigned pid = sensor ? sensor->id.PID : 0;
    unsigned cycle = r->cycles + 1;
    ESP_LOGI(TAG, "t_ms=%lld camera.pid cycle=%u pid=0x%x",
             (long long)(esp_timer_get_time() / 1000), cycle, pid);
    esp_err_t pid_err = pid == GC0308_PID || pid == GC2145_PID ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
    snprintf(r->bmp, sizeof(r->bmp), "%s/shot%02u.bmp", r->dir, cycle);
    gallery_check_t gallery = {.filename = strrchr(r->bmp, '/') + 1};
    uint8_t *photo = NULL;
    const char *step = "camera.capture";
    unsigned frame = 0;
    while (pid_err == ESP_OK && err == ESP_OK && frame < 4) {
        frame++;
        uint8_t *pixels = NULL;
        step = "camera.capture";
        err = capture_copy(cycle, frame, &pixels);
        if (err != ESP_OK) break;
        if (frame == 4) {
            photo = pixels;
        } else {
            step = "camera.preview";
            int64_t start = esp_timer_get_time();
            ESP_LOGI(TAG, "t_ms=%lld camera.preview.begin cycle=%u frame=%u",
                     (long long)(start / 1000), cycle, frame);
            err = preview(pixels);
            int64_t end = esp_timer_get_time();
            ESP_LOGI(TAG, "t_ms=%lld camera.preview.end cycle=%u frame=%u took_ms=%lld err=%s",
                     (long long)(end / 1000), cycle, frame, (long long)((end - start) / 1000),
                     esp_err_to_name(err));
        }
    }
    /* 相机占着内部 DMA 时只写串口；掉电后才写 TF 卡日志和照片。 */
    esp_err_t closed = svc_camera_close();
    if (closed == ESP_OK && (svc_camera_is_open() || esp_camera_sensor_get() != NULL))
        closed = ESP_ERR_INVALID_STATE;
    bool ok = report(r, "camera.pid", pid_err, pid);
    if (err != ESP_OK) ok = report(r, step, err, frame);
    if (!report(r, "camera.close", closed, pid)) ok = false;
    if (ok) {
        gallery.hash = pixel_hash(photo, true);
        err = svc_camera_write_bmp(r->bmp, (const uint16_t *)photo, WIDTH, HEIGHT);
        if (err != ESP_OK) ok = report(r, "camera.bmp.write", err, cycle);
    }
    free(photo);
    if (ok) {
        size_t bytes = 0;
        err = svc_storage_exists(r->bmp, &bytes);
        if (err == ESP_OK && bytes != 54 + WIDTH * HEIGHT * 3) err = ESP_ERR_INVALID_SIZE;
        ok = report(r, "camera.bmp", err, bytes);
    }
    if (ok) ok = report(r, "gallery.pixels", view_file("Image", r->bmp, &gallery), gallery.hash);
    if (!remove_test_file(r, r->bmp)) ok = false;
    if (ok) r->cycles++;
    return ok;
}

static void segment_path(char out[64], uint32_t id, unsigned segment, const char *ext)
{
    snprintf(out, 64, "/sdcard/REC_T%08X_%06u.%s", (unsigned)id, segment, ext);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static bool tone_matches(const uint8_t *block, size_t bytes)
{
    static const int16_t period[] = {
        0,0, 3135,3135, 5793,5793, 7568,7568, 8192,8192, 7568,7568, 5793,5793, 3135,3135,
        0,0, -3135,-3135, -5793,-5793, -7568,-7568, -8192,-8192, -7568,-7568,
        -5793,-5793, -3135,-3135,
    };
    while (bytes) {
        size_t n = bytes < sizeof(period) ? bytes : sizeof(period);
        if (memcmp(block, period, n) != 0) return false;
        block += n;
        bytes -= n;
    }
    return true;
}

static esp_err_t verify_wav(run_t *r, const char *path)
{
    static const uint8_t format[] = {
        'W','A','V','E','f','m','t',' ', 16,0,0,0, 1,0,2,0,
        0x80,0x3e,0,0, 0,0xfa,0,0, 4,0,16,0, 'd','a','t','a',
    };
    FILE *fp = fopen(path, "rb");
    if (!fp) return ESP_FAIL;
    uint8_t h[44];
    bool ok = fread(h, 1, sizeof(h), fp) == sizeof(h) && !memcmp(h, "RIFF", 4) &&
              le32(h + 4) == SEGMENT_BYTES + 36 && !memcmp(h + 8, format, sizeof(format)) &&
              le32(h + 40) == SEGMENT_BYTES;
    _Static_assert(SEGMENT_BYTES % PAGE_BYTES == 0 && PAGE_BYTES % 64 == 0, "tone alignment");
    for (unsigned pos = 0; ok && pos < SEGMENT_BYTES; pos += PAGE_BYTES) {
        ok = fread(r->readback, 1, PAGE_BYTES, fp) == PAGE_BYTES &&
             tone_matches(r->readback, PAGE_BYTES);
    }
    if (ok) ok = fgetc(fp) == EOF && !ferror(fp);
    return fclose(fp) == 0 && ok ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

/* 仅播放本次合成录音开头的 256 ms，峰值 256/32768；保留用户音量与静音设置。 */
static esp_err_t play_excerpt(run_t *r, const char *path, size_t *written)
{
    if (svc_audio_get_state() != SVC_AUDIO_STATE_IDLE) return ESP_ERR_INVALID_STATE;
    FILE *fp = fopen(path, "rb");
    if (!fp) return ESP_FAIL;
    const svc_audio_format_t fmt = {.sample_rate = SVC_AUDIO_SR_16K, .bit_width = 16, .channels = 2};
    esp_err_t err = fseek(fp, 44, SEEK_SET) == 0 ? svc_audio_stream_start(&fmt) : ESP_FAIL;
    bool opened = err == ESP_OK;
    for (unsigned i = 0; i < 8 && err == ESP_OK; i++) {
        if (fread(r->readback, 1, PAGE_BYTES, fp) != PAGE_BYTES ||
            !tone_matches(r->readback, PAGE_BYTES)) {
            err = ESP_ERR_INVALID_RESPONSE;
            break;
        }
        for (size_t p = 0; p < PAGE_BYTES; p += sizeof(int16_t)) {
            int16_t sample;
            memcpy(&sample, r->readback + p, sizeof(sample));
            sample /= 32;
            memcpy(r->readback + p, &sample, sizeof(sample));
        }
        err = svc_audio_write(r->readback, PAGE_BYTES, 1000);
        if (err == ESP_OK) *written += PAGE_BYTES;
    }
    if (opened) {
        vTaskDelay(pdMS_TO_TICKS(150));
        esp_err_t stopped = svc_audio_stream_stop();
        if (err == ESP_OK) err = stopped;
    }
    if (fclose(fp) != 0 && err == ESP_OK) err = ESP_FAIL;
    return err;
}

static bool terminal(svc_meeting_state_t state)
{
    return state == SVC_MEETING_SAVED || state == SVC_MEETING_FAILED;
}

/* 只按服务报告的本次已提交段数清理。若启动阶段即遇重名，段数为零，原文件不动。 */
static bool finish_meeting(run_t *r, svc_meeting_status_t s, bool validate)
{
    if (!terminal(s.state) || s.session_id != r->session_id || s.segments > SEGMENTS)
        return report(r, "meeting.ownership", ESP_ERR_INVALID_STATE, s.session_id);
    r->meeting_done = true;
    r->recorded_s = s.seconds;
    bool expected = SZPI_ENDURANCE_SMOKE
                        ? r->stop_requested && s.state == SVC_MEETING_FAILED &&
                              s.error == SVC_REC_CANCELLED && s.seconds >= MEETING_S && s.segments == 1
                        : s.state == SVC_MEETING_SAVED && s.error == SVC_REC_OK &&
                              s.seconds == MEETING_S && s.segments == SEGMENTS;
    bool ok = report(r, "meeting.seconds", ESP_OK, s.seconds);
    if (!report(r, "meeting.segments", ESP_OK, s.segments)) ok = false;
    if (!report(r, "meeting.result", expected ? ESP_OK : ESP_FAIL, s.error)) ok = false;
    if (!report(r, "meeting.committed",
                s.committed_bytes == (uint64_t)s.segments * SEGMENT_BYTES ? ESP_OK : ESP_FAIL,
                s.committed_bytes)) ok = false;
    for (unsigned i = 1; i <= s.segments; i++) {
        char path[64];
        segment_path(path, s.session_id, i, "wav");
        if (validate && ok) {
            ok = report(r, "wav.verify", verify_wav(r, path), i);
            if (ok && i == 1) {
                size_t written = 0;
                esp_err_t err = play_excerpt(r, path, &written);
                ok = report(r, "audio.play_bytes", err, written);
            }
        }
        if (!remove_test_file(r, path)) ok = false;
    }
    /* 正常结束没有临时段。中断时只处理已开始产出 PCM 的本次下一段。 */
    if (s.segments < SEGMENTS) {
        char path[64];
        segment_path(path, s.session_id, s.segments + 1, "part");
        if (r->recording_seen || s.seconds > 0) {
            if (!remove_test_file(r, path)) ok = false;
        } else {
            /* 初始重名和首个文件头写失败都可能报 IO；服务未确认归属时保留现场。 */
            struct stat st;
            if (stat(path, &st) == 0) {
                ESP_LOGW(TAG, "unconfirmed partial retained: %s", path);
                report(r, "meeting.unconfirmed_part", ESP_ERR_INVALID_STATE, s.session_id);
                ok = false;
            }
        }
    }
    return ok;
}

static bool poll_meeting(run_t *r, int64_t elapsed_s)
{
    svc_meeting_status_t s = svc_audio_meeting_status();
    if (s.session_id != r->session_id)
        return report(r, "meeting.session", ESP_ERR_INVALID_STATE, s.session_id);
    r->recorded_s = s.seconds;
    if (s.state == SVC_MEETING_RECORDING) r->recording_seen = true;
    if (terminal(s.state)) {
        if (elapsed_s + 1 < MEETING_S) {
            report(r, "meeting.early", ESP_ERR_INVALID_RESPONSE, elapsed_s);
            finish_meeting(r, s, false);
            return false;
        }
        return finish_meeting(r, s, true);
    }
    if (elapsed_s > MEETING_S + 60 || elapsed_s > (int64_t)s.seconds + 60)
        return report(r, "meeting.deadline", ESP_ERR_TIMEOUT, s.seconds);
    if (SZPI_ENDURANCE_SMOKE && s.seconds >= MEETING_S && !r->stop_requested) {
        esp_err_t err = svc_audio_meeting_stop(r->session_id);
        if (err != ESP_OK) return report(r, "meeting.smoke_stop", err, s.seconds);
        r->stop_requested = true;
    }
    return true;
}

static void cancel_meeting(run_t *r)
{
    svc_meeting_status_t s = svc_audio_meeting_status();
    if (s.session_id == r->session_id && !terminal(s.state)) {
        if (s.state == SVC_MEETING_RECORDING) r->recording_seen = true;
        esp_err_t err = svc_audio_meeting_stop(r->session_id);
        report(r, "meeting.cancel", err, r->session_id);
        int64_t deadline = esp_timer_get_time() + 30000000;
        do {
            vTaskDelay(pdMS_TO_TICKS(100));
            s = svc_audio_meeting_status();
        } while (s.session_id == r->session_id && !terminal(s.state) &&
                 esp_timer_get_time() < deadline);
    }
    finish_meeting(r, s, false);
}

static bool mixed_workload(run_t *r)
{
    if (svc_audio_get_state() != SVC_AUDIO_STATE_IDLE)
        return report(r, "audio.busy", ESP_ERR_INVALID_STATE, 0);
    int64_t began = esp_timer_get_time();
    esp_err_t err = svc_audio_meeting_test_tone_start(&r->session_id);
    if (!report(r, "meeting.start", err, r->session_id)) return false;
    unsigned next_log = 0;
    for (;;) {
        int64_t elapsed = (esp_timer_get_time() - began) / 1000000;
        if (!r->meeting_done && !poll_meeting(r, elapsed)) return false;
        if (r->cycles < CAMERA_CYCLES && elapsed >= r->cycles * RUN_S / CAMERA_CYCLES) {
            if (!camera_cycle(r)) return false;
            if (!report(r, "reader.page", view_file("Reader", r->book, NULL), r->cycles)) return false;
        }
        /* 每秒在书中移动 32 KiB，循环校验到末页；后半程也一直有真实 TF 卡负载。 */
        unsigned first = (r->probes * 16u) % BOOK_PAGES;
        err = read_pages(r, first, 16);
        if (err != ESP_OK) return report(r, "book.probe", err, first);
        r->probes++;
        if (elapsed >= next_log) {
            bool intact = heap_caps_check_integrity_all(false);
            if (!report(r, "heartbeat", intact ? ESP_OK : ESP_FAIL, first)) return false;
            next_log = (unsigned)elapsed + 60;
        }
        if (elapsed >= RUN_S) return r->meeting_done && r->cycles == CAMERA_CYCLES;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static bool execute_run(run_t *r)
{
    svc_storage_info_t info = {0};
    esp_err_t err = svc_storage_get_info(SVC_STORAGE_TF_CARD, &info);
    if (err != ESP_OK || !make_run_dir(r)) {
        ESP_LOGE(TAG, "TF workspace unavailable (%s)", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "log=%s", r->log);
    r->start = esp_timer_get_time();
    bool ok = report(r, SZPI_ENDURANCE_SMOKE ? "smoke.begin" : "qualifier.begin", ESP_OK, RUN_S);
    /* 预留照片、FAT 簇舍入、日志和正在关闭的 WAV 文件头。 */
    uint64_t required = (uint64_t)MEETING_S * PCM_BPS + BOOK_BYTES + 2 * 1024 * 1024;
    if (!report(r, "TF.free", info.free_bytes >= required ? ESP_OK : ESP_ERR_INVALID_SIZE,
                info.free_bytes)) ok = false;
    if (ok) ok = report(r, "book.write", write_book(r), BOOK_BYTES);
    if (ok) ok = report(r, "book.verify", read_pages(r, 0, BOOK_PAGES), BOOK_BYTES);
    if (ok) ok = mixed_workload(r);
    if (r->session_id && !r->meeting_done) cancel_meeting(r);
    if (!remove_test_file(r, r->book)) ok = false;
    return report(r, SZPI_ENDURANCE_SMOKE ? "smoke.end" : "qualifier.end",
                  ok ? ESP_OK : ESP_FAIL, r->cycles);
}

bool board_endurance(void)
{
    _Static_assert(CONFIG_ESP_MAIN_TASK_STACK_SIZE >= 8192, "include tools/sdkconfig.endurance");
    static atomic_flag running = ATOMIC_FLAG_INIT;
    if (atomic_flag_test_and_set(&running)) return false;
    run_t *r = heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    bool passed = r && execute_run(r);
    free(r);
    atomic_flag_clear(&running);
    return passed;
}
