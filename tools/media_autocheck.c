/* SPDX-License-Identifier: MIT
 * 默认关闭的媒体诊断：Ready 后只执行一次，不创建常驻任务，不写存储或设置。
 */
#include "svc_audio.h"
#include "svc_event_bus.h"
#include "svc_net.h"
#include "svc_storage.h"
#include "fw_app_mgr.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define OBSERVE_MS 5000
#define CLEANUP_MS 2000
#define ENTRY_LIMIT 128
#define EXTRA_LIMIT 3

static const char *TAG = "check.media";
static const char *const songs[] = {
    "/sdcard/music-task16-20261206/01-studio-keai.mp3",
    "/sdcard/music-task16-20261206/02-live-shuangjie.mp3",
    "/sdcard/music-task16-20261206/03-piano-short.mp3",
};
static const svc_event_id_t events[] = {
    SVC_EVENT_AUDIO_PLAYBACK_STARTED,
    SVC_EVENT_AUDIO_PLAYBACK_FINISHED,
    SVC_EVENT_AUDIO_PLAYBACK_ERROR,
};
/* 取消订阅时 dispatcher 可能已经取到回调快照，因此回调只访问静态原子计数。 */
static atomic_uint started, finished, errors;
static atomic_bool listening;
static unsigned passed, failed, skipped;
static bool abort_checks;

typedef struct { unsigned started, finished, errors; } audio_counts_t;
typedef struct {
    bool sampled, foreground, populated, image, done, error;
    uintptr_t source;
    unsigned width, height;
} ui_sample_t;

static void on_audio(const svc_event_t *event, void *user)
{
    (void)user;
    if (!atomic_load(&listening)) return;
    if (event->id == SVC_EVENT_AUDIO_PLAYBACK_STARTED) atomic_fetch_add(&started, 1);
    if (event->id == SVC_EVENT_AUDIO_PLAYBACK_FINISHED) atomic_fetch_add(&finished, 1);
    if (event->id == SVC_EVENT_AUDIO_PLAYBACK_ERROR) atomic_fetch_add(&errors, 1);
}

static audio_counts_t counts(void)
{
    return (audio_counts_t){atomic_load(&started), atomic_load(&finished), atomic_load(&errors)};
}

static void result(const char *check, const char *path, const char *outcome)
{
    if (!strcmp(outcome, "PASS")) passed++;
    else if (!strcmp(outcome, "SKIP")) skipped++;
    else failed++;
    ESP_LOGI(TAG, "check=%s path=%s result=%s", check, path ? path : "-", outcome);
}

/* 只在当前 LVGL 锁区遍历活动屏；不保存控件或像素指针，不调用 App 私有入口。 */
static void sample_video(lv_obj_t *obj, unsigned depth, unsigned *budget, ui_sample_t *out)
{
    if (!obj || depth > 8 || !*budget) return;
    --*budget;
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char *text = lv_label_get_text(obj);
        if (strstr(text, "播放失败") || strstr(text, "视频打开失败") ||
            strstr(text, "上次任务正在结束") || strstr(text, "内存不足")) out->error = true;
        if (!strncmp(text, "播放结束", strlen("播放结束"))) out->done = true;
    }
    /* fw_ui_page 的 root → body → 首个图像；播放器独占 flex-grow=1，按钮图标在更深层。 */
    if (depth == 2 && lv_obj_check_type(obj, &lv_image_class) &&
        lv_obj_get_style_flex_grow(obj, LV_PART_MAIN) == 1 && lv_obj_is_visible(obj)) {
        const void *source = lv_image_get_src(obj);
        if (source && lv_image_src_get_type(source) == LV_IMAGE_SRC_VARIABLE) {
            const lv_image_dsc_t *image = source;
            if (image->header.magic == LV_IMAGE_HEADER_MAGIC && image->data &&
                image->header.cf == LV_COLOR_FORMAT_RGB565 && image->header.w &&
                image->header.h && image->header.w <= 320 && image->header.h <= 240 &&
                image->header.stride == image->header.w * 2u &&
                image->data_size == image->header.stride * image->header.h) {
                out->image = true;
                out->source = (uintptr_t)source;
                out->width = image->header.w;
                out->height = image->header.h;
            }
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj) && *budget; ++i)
        sample_video(lv_obj_get_child(obj, i), depth + 1, budget, out);
}

static ui_sample_t sample_ui(const char *app)
{
    ui_sample_t out = {0};
    if (!lvgl_port_lock(100)) return out;
    out.sampled = true;
    out.foreground = fw_app_mgr_is_foreground(app);
    lv_obj_t *root = lv_screen_active();
    out.populated = out.foreground && root && lv_obj_get_child_count(root) > 0 &&
                    !fw_app_mgr_is_home_screen();
    if (out.populated && !strcmp(app, "Video")) {
        unsigned budget = 128;
        sample_video(root, 0, &budget, &out);
    }
    lvgl_port_unlock();
    return out;
}

static bool home_idle(void)
{
    bool home = false;
    if (lvgl_port_lock(100)) {
        home = fw_app_mgr_is_foreground(FW_APP_HOME_NAME) && fw_app_mgr_is_home_screen();
        lvgl_port_unlock();
    }
    return home && svc_audio_get_state() == SVC_AUDIO_STATE_IDLE &&
           !xTaskGetHandle("svc_audio") && !xTaskGetHandle("svc_video");
}

static bool return_home(void)
{
    esp_err_t err = fw_app_mgr_back_to_home();
    int64_t end = esp_timer_get_time() + CLEANUP_MS * 1000LL;
    while (err == ESP_OK && esp_timer_get_time() < end) {
        if (home_idle()) {
            /* 留出已排队事件的派发时间；事件无会话 ID，只记录观察窗内的事实。 */
            vTaskDelay(pdMS_TO_TICKS(100));
            if (home_idle()) return true;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_LOGE(TAG, "Home/on_pause cleanup failed err=%s state=%d; abort remaining checks",
             esp_err_to_name(err), (int)svc_audio_get_state());
    /* 补救停止单独标记，不把它当作 App on_pause 验证通过。 */
    ESP_LOGW(TAG, "fallback_stop=%s", esp_err_to_name(svc_audio_stop()));
    abort_checks = true;
    return false;
}

static bool supported_path(const char *path, bool video)
{
    if (strncmp(path, "/sdcard/", 8) || strlen(path) >= FW_APP_ARGS_MAX - 16 ||
        strstr(path, "/../") || strstr(path, "/./") || strchr(path, '&') ||
        strchr(path, '\\') || strchr(path, '\n') || strchr(path, '\r')) return false;
    const char *ext = strrchr(path, '.');
    return ext && (video ? !strcasecmp(ext, ".mjpeg") :
                          (!strcasecmp(ext, ".wav") || !strcasecmp(ext, ".mp3")));
}

static bool precheck(const char *path, bool video)
{
    const char *kind = video ? "Video" : "Music";
    size_t size = 0;
    esp_err_t err = svc_storage_exists(path, &size);
    ESP_LOGI(TAG, "precheck app=%s path=%s bytes=%u status=%s", kind, path,
             (unsigned)size, esp_err_to_name(err));
    if (err != ESP_OK) { result(kind, path, "SKIP"); return false; }
    if (!size || !supported_path(path, video)) { result(kind, path, "FAIL"); return false; }
    return true;
}

static void check_pcm(void)
{
    const svc_audio_format_t format = {SVC_AUDIO_SR_16K, 16, 2};
    const uint8_t silence[256] = {0};
    for (unsigned cycle = 1; cycle <= 2 && !abort_checks; ++cycle) {
        if (!home_idle()) { result("PCM busy", NULL, "FAIL"); abort_checks = true; break; }
        esp_err_t start = svc_audio_stream_start(&format);
        esp_err_t write = start == ESP_OK ? svc_audio_write(silence, sizeof(silence), 250) : start;
        esp_err_t stop = start == ESP_OK ? svc_audio_stream_stop() : start;
        esp_err_t after = start == ESP_OK && stop == ESP_OK ?
                          svc_audio_write(silence, sizeof(silence), 250) : ESP_FAIL;
        bool idle = svc_audio_get_state() == SVC_AUDIO_STATE_IDLE;
        ESP_LOGI(TAG, "PCM cycle=%u start=%s write=%s stop=%s idle_write=%s idle=%d",
                 cycle, esp_err_to_name(start), esp_err_to_name(write), esp_err_to_name(stop),
                 esp_err_to_name(after), idle);
        result("PCM", NULL, start == ESP_OK && write == ESP_OK && stop == ESP_OK &&
               after == ESP_ERR_INVALID_STATE && idle ? "PASS" : "FAIL");
        if (start != ESP_OK) { abort_checks = true; break; }
        if (!return_home()) break;
    }
}

static void check_app(const char *path, bool video)
{
    if (abort_checks || !precheck(path, video)) return;
    if (!return_home()) { result("Home before launch", path, "FAIL"); return; }
    const char *app = video ? "Video" : "Music";
    char args[FW_APP_ARGS_MAX];
    int n = snprintf(args, sizeof(args), video ? "path=%s&fps=10" : "path=%s", path);
    if (n < 0 || (size_t)n >= sizeof(args)) { result(app, path, "FAIL"); return; }
    audio_counts_t before = counts();
    int64_t begin = esp_timer_get_time();
    esp_err_t launch = fw_app_mgr_launch_with_args(app, args);
    bool ui = false, playing = false, image = false, done = false, error = false;
    uintptr_t last_source = 0;
    unsigned changes = 0, width = 0, height = 0;
    while (launch == ESP_OK && esp_timer_get_time() - begin < OBSERVE_MS * 1000LL) {
        ui_sample_t sample = sample_ui(app);
        if (!sample.sampled) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        if (!sample.foreground) { error = true; break; }
        ui |= sample.populated;
        image |= sample.image;
        done |= sample.done;
        error |= sample.error;
        if (sample.source && sample.source != last_source) {
            last_source = sample.source;
            changes++; width = sample.width; height = sample.height;
        }
        svc_audio_state_t state = svc_audio_get_state();
        playing |= state == SVC_AUDIO_STATE_PLAYING;
        audio_counts_t now = counts();
        if (error || done || now.errors != before.errors || now.started - before.started > 1 ||
            (!video && (now.finished != before.finished || (playing && state == SVC_AUDIO_STATE_IDLE))))
            break;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    int64_t observed = esp_timer_get_time() - begin;
    bool clean = return_home();
    audio_counts_t after = counts();
    unsigned start_count = after.started - before.started;
    unsigned finish_count = after.finished - before.finished;
    unsigned error_count = after.errors - before.errors;
    bool ok = launch == ESP_OK && ui && clean && !error && !error_count &&
              (video ? image && !start_count : start_count == 1);
    ESP_LOGI(TAG, "app=%s launch=%s ui=%d playing=%d image=%d dimensions=%ux%u "
             "source_observations=%u source_exchanges=%u done=%d error_ui=%d events=%u/%u/%u observed_ms=%u Home_idle=%d",
             app, esp_err_to_name(launch), ui, playing, image, width, height, changes,
             changes ? changes - 1 : 0, done, error, start_count, finish_count, error_count,
             (unsigned)(observed / 1000), clean);
    if (!video && start_count > 1) ESP_LOGE(TAG, "extra STARTED observed; auto-next/concurrent playback anomaly");
    if (video && ok && changes < 2) {
        ESP_LOGI(TAG, "static image evidence only; dynamic source-exchange criterion=SKIP");
        result("Video dynamic display path", path, "SKIP");
    } else result(video ? "Video dynamic display path" : app, path, ok ? "PASS" : "FAIL");
}

static bool known_song(const char *path)
{
    for (unsigned i = 0; i < sizeof(songs) / sizeof(songs[0]); ++i)
        if (!strcasecmp(path, songs[i])) return true;
    return false;
}

/* 只列固定目录，不递归。迭代器内存由 Service 持有，文件名立即拷入有界局部路径。 */
static unsigned scan_existing(const char *directory, bool video, unsigned limit)
{
    svc_storage_iter_t iter = NULL;
    esp_err_t err = svc_storage_iter_start(directory, &iter);
    if (err != ESP_OK) return 0;
    unsigned entries = 0, selected = 0;
    while (entries < ENTRY_LIMIT && selected < limit && !abort_checks) {
        svc_storage_entry_t *entry = svc_storage_iter_next_ex(iter, false);
        if (!entry) break;
        entries++;
        if (entry->is_dir || strchr(entry->name, '/')) continue;
        size_t base = strlen(directory), name = strlen(entry->name);
        char path[256];
        if (base + 1 + name >= sizeof(path)) continue;
        memcpy(path, directory, base); path[base] = '/';
        memcpy(path + base + 1, entry->name, name + 1);
        if (!supported_path(path, video) || (!video && known_song(path))) continue;
        selected++;
        check_app(path, video);
    }
    svc_storage_iter_end(iter);
    ESP_LOGI(TAG, "enumeration dir=%s entries=%u capped=%d selected=%u", directory,
             entries, entries == ENTRY_LIMIT, selected);
    return selected;
}

void media_autocheck(void)
{
    ESP_LOGI(TAG, "begin: software path only; no copy/settings/network-start; finite observation");
    svc_net_status_t net = {0};
    if (svc_net_get_status(&net) == ESP_OK && net.wifi_connected)
        ESP_LOGI(TAG, "already-connected IP=%s", net.ip_addr);
    else ESP_LOGI(TAG, "network result=SKIP reason=not_already_connected");

    unsigned subscriptions = 0;
    for (; subscriptions < sizeof(events) / sizeof(events[0]); ++subscriptions) {
        if (svc_event_bus_subscribe(events[subscriptions], on_audio, NULL) != ESP_OK) break;
    }
    if (subscriptions != sizeof(events) / sizeof(events[0])) {
        result("event subscription", NULL, "FAIL");
        goto cleanup;
    }
    atomic_store(&listening, true);
    if (!home_idle()) { result("initial Home/IDLE busy", NULL, "SKIP"); goto cleanup; }
    if (!return_home()) { result("initial Home/IDLE", NULL, "FAIL"); goto cleanup; }
    check_pcm();
    svc_storage_info_t info;
    esp_err_t storage = svc_storage_get_info(SVC_STORAGE_TF_CARD, &info);
    if (storage != ESP_OK) {
        for (unsigned i = 0; i < sizeof(songs) / sizeof(songs[0]); ++i) result("Music TF unmounted", songs[i], "SKIP");
        result("Video TF unmounted", "/sdcard/videos/demo.mjpeg", "SKIP");
        goto cleanup;
    }
    for (unsigned i = 0; i < sizeof(songs) / sizeof(songs[0]) && !abort_checks; ++i)
        check_app(songs[i], false);
    unsigned extra = 0;
    const char *const directories[] = {"/sdcard/music-task16-20261206", "/sdcard/music", "/sdcard"};
    for (unsigned i = 0; i < sizeof(directories) / sizeof(directories[0]) && extra < EXTRA_LIMIT && !abort_checks; ++i)
        extra += scan_existing(directories[i], false, EXTRA_LIMIT - extra);
    if (!extra) result("additional Music", NULL, "SKIP");
    size_t size;
    const char *demo = "/sdcard/videos/demo.mjpeg";
    if (!abort_checks && svc_storage_exists(demo, &size) == ESP_OK) check_app(demo, true);
    else if (!abort_checks && !scan_existing("/sdcard/videos", true, 1) &&
             !scan_existing("/sdcard", true, 1)) result("Video no existing MJPEG", demo, "SKIP");
cleanup:
    atomic_store(&listening, false);
    while (subscriptions) {
        esp_err_t err = svc_event_bus_unsubscribe(events[--subscriptions], on_audio);
        if (err != ESP_OK) result("unsubscribe", NULL, "FAIL");
    }
    ESP_LOGI(TAG, "complete passed=%u failed=%u skipped=%u aborted=%d copied=0; "
             "FINISHED is not full-byte/hearing proof; video samples are not panel/FPS proof",
             passed, failed, skipped, abort_checks);
}
