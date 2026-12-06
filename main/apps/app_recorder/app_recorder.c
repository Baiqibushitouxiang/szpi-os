/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Apps - Recorder（录音机）
 *
 * 一次会议连续采集，写卡任务按 5 分钟分段。界面仅轮询会话结果，
 * 文件恢复、扫描与删除都在独立后台任务执行。
 */

#include "app_recorder.h"
#include "app_common.h"
#include "fw_common.h"
#include "fw_icons.h"
#include "svc_common.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "app.recorder";

#define REC_INIT        16      /* 列表起始容量（按需成倍扩） */
#define REC_MAX         256     /* 上限：再多列表也放不下，防御性拦截 */
#define REC_PATH_MAX    200     /* 路径缓冲，与文件管理的 PATH_MAX_LEN 一致 */
#define REC_SCAN_DEPTH  3       /* 目录递归层数 */
#define REC_BUILD_CHUNK 12      /* 分段构建：每批建几项 */

static lv_obj_t *s_root = NULL;
static lv_obj_t *s_elapsed = NULL;      /* 头部行：时长 */
static lv_obj_t *s_state = NULL;        /* 头部行：状态文字 */
static lv_obj_t *s_rec_img = NULL;      /* 录音按钮里的图标（开始 / 停止） */
static lv_obj_t *s_list = NULL;
static lv_timer_t *s_timer;
static fw_ui_stage_t *s_stage;
typedef struct {
    char path[REC_PATH_MAX];
    size_t size;
    lv_obj_t *item;
} rec_row_t;

typedef struct {
    rec_row_t *rows;
    size_t capacity;
    size_t count;
    char remove[REC_PATH_MAX];
    esp_err_t removed;
    bool recover;
    unsigned repaired;
    svc_record_error_t failure;
    atomic_bool done;
    atomic_bool cancelled;
} scan_job_t;

static rec_row_t *s_rows;
static size_t s_count;
static scan_job_t *s_scan;
static bool s_rescan;
static bool s_recover;
static char s_remove[REC_PATH_MAX];
static char s_play_path[REC_PATH_MAX];
static uint32_t s_session;
static bool s_reported;
static int s_mark_idx = -1;
static bool s_foreground;

static void scan(void);
static void refresh_state(void);
static void row_cb(lv_event_t *e);
static void row_long_cb(lv_event_t *e);
static bool has_ext(const char *name, const char *ext)
{
    const char *dot = strrchr(name, '.');
    if (dot == NULL) return false;

    for (size_t i = 0; ext[i] != '\0'; i++) {
        char a = dot[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (a != ext[i]) return false;
    }
    return true;
}

static bool is_recording_file(const char *name)
{
    return (strncmp(name, "REC_", 4) == 0) && has_ext(name, ".wav");
}

/* 列表里显示的名字：去掉存储根前缀（子目录里的带一级目录，便于区分） */
static const char *rel_name(const char *path)
{
    if (strncmp(path, "/sdcard/", 8) == 0) return path + 8;
    if (strncmp(path, "/internal/", 10) == 0) return path + 10;
    return path;
}

static void human_size(size_t bytes, char *out, size_t len)
{
    if (bytes < 1024) {
        snprintf(out, len, "%u B", (unsigned)bytes);
    } else if (bytes < 1024 * 1024) {
        snprintf(out, len, "%.1f KB", (double)bytes / 1024.0);
    } else {
        snprintf(out, len, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    }
}

static const char *state_text(svc_audio_state_t st)
{
    switch (st) {
    case SVC_AUDIO_STATE_RECORDING: return "录音中";
    case SVC_AUDIO_STATE_PLAYING:   return "回放中";
    case SVC_AUDIO_STATE_PAUSED:    return "已暂停";
    default:                        return "就绪";
    }
}

static int index_of_current(void)
{
    if (s_play_path[0] == '\0') return -1;

    for (size_t i = 0; i < s_count; i++) {
        if (strcmp(s_rows[i].path, s_play_path) == 0) return (int)i;
    }
    return -1;
}

static const char *error_text(svc_record_error_t err)
{
    switch (err) {
    case SVC_REC_NO_SPACE: return "存储空间不足";
    case SVC_REC_CAPTURE: return "麦克风读取失败";
    case SVC_REC_OVERRUN: return "写入太慢，录音中断";
    case SVC_REC_EMPTY: return "没有完整音频";
    case SVC_REC_MEMORY: return "内存不足";
    case SVC_REC_INVALID_FILE: return "录音格式损坏";
    default: return "文件读写失败";
    }
}

static bool session_busy(svc_meeting_status_t m)
{
    return m.state == SVC_MEETING_STARTING || m.state == SVC_MEETING_RECORDING ||
           m.state == SVC_MEETING_SAVING;
}

static void refresh_state(void)
{
    if (!s_elapsed || !s_state) return;
    svc_meeting_status_t m = svc_audio_meeting_status();
    svc_audio_state_t st = svc_audio_get_state();
    bool ours = s_session && s_session == m.session_id;
    bool recording = session_busy(m) || st == SVC_AUDIO_STATE_RECORDING;
    const char *label = state_text(st);
    char detail[64];
    if (ours) {
        switch (m.state) {
        case SVC_MEETING_STARTING: label = "启动中"; break;
        case SVC_MEETING_RECORDING: {
            uint64_t used = (uint64_t)m.seconds * 64000;
            unsigned mb = m.free_at_start > used ? (m.free_at_start - used) / (1024*1024) : 0;
            snprintf(detail, sizeof(detail), "录音中 · 约余 %u MB", mb);
            label = detail;
            break;
        }
        case SVC_MEETING_SAVING: label = "保存中"; break;
        case SVC_MEETING_FAILED: if (st == SVC_AUDIO_STATE_IDLE) label = error_text(m.error); break;
        case SVC_MEETING_SAVED: if (st == SVC_AUDIO_STATE_IDLE) label = "已保存"; break;
        default: break;
        }
    }
    unsigned seconds = ours ? m.seconds : 0;
    char time[20];
    snprintf(time, sizeof(time), "%u:%02u", seconds / 60, seconds % 60);
    lvgl_port_lock(0);
    lv_label_set_text(s_elapsed, time);
    lv_label_set_text(s_state, label);
    lv_obj_set_style_text_color(s_state, recording || (ours && m.state == SVC_MEETING_FAILED)
        ? fw_theme_color_error() : fw_theme_color_text_secondary(), 0);
    if (s_rec_img) {
        lv_image_set_src(s_rec_img, recording ? &icon_ui_stop : &icon_ui_mic);
        lv_obj_set_style_image_recolor(s_rec_img, recording ? fw_theme_color_error() :
                                                               fw_theme_color_accent(), 0);
    }
    int idx = (st == SVC_AUDIO_STATE_PLAYING || st == SVC_AUDIO_STATE_PAUSED) ? index_of_current() : -1;
    if (idx != s_mark_idx && (idx < 0 || s_rows[idx].item)) {
        if (s_mark_idx >= 0) fw_ui_list_mark(s_rows[s_mark_idx].item, false);
        if (idx >= 0) fw_ui_list_mark(s_rows[idx].item, true);
        s_mark_idx = idx;
    }
    lvgl_port_unlock();
}
/* ------------------------------- 扫描 ------------------------------- */

/* 分段建第 idx 项（由 fw_ui_stage_start 调，已在 LVGL 锁内） */
static void build_row(size_t idx, void *user)
{
    (void)user;
    if (s_list == NULL || s_rows == NULL || idx >= s_count) return;

    char sizetxt[16];
    human_size(s_rows[idx].size, sizetxt, sizeof(sizetxt));

    s_rows[idx].item = fw_ui_list_add_icon(s_list, &icon_ui_file_audio, rel_name(s_rows[idx].path),
                                       sizetxt, row_cb, (void *)(intptr_t)idx);
    if (s_rows[idx].item != NULL) {
        lv_obj_add_event_cb(s_rows[idx].item, row_long_cb, LV_EVENT_LONG_PRESSED,
                            (void *)(intptr_t)idx);
    }
}

/* 全部建完：空录音时给提示，这时列表项才都在，顺便标出正在回放的那条 */
static void build_done(void *user)
{
    (void)user;

    lvgl_port_lock(0);
    if (s_list != NULL && s_count == 0) {
        fw_ui_list_hint(s_list, "还没有会议录音");
    }
    lvgl_port_unlock();

    refresh_state();
}

static void scan_dir(scan_job_t *job, const char *dir, int depth)
{
    if (depth > REC_SCAN_DEPTH || job->count >= REC_MAX) return;
    svc_storage_iter_t it = NULL;
    if (svc_storage_iter_start(dir, &it) != ESP_OK) return;
    svc_storage_entry_t *entry;
    while (!atomic_load(&job->cancelled) && job->count < REC_MAX &&
           (entry = svc_storage_iter_next(it)) != NULL) {
        if (entry->name[0] == '.') continue;
        char full[REC_PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir, entry->name) >= (int)sizeof(full)) continue;
        if (entry->is_dir) {
            scan_dir(job, full, depth + 1);
            continue;
        }
        if (!is_recording_file(entry->name)) continue;
        if (job->capacity == job->count) {
            size_t cap = job->capacity ? job->capacity * 2 : REC_INIT;
            rec_row_t *rows = realloc(job->rows, cap * sizeof(*rows));
            if (!rows) { job->failure = SVC_REC_MEMORY; break; }
            job->rows = rows;
            job->capacity = cap;
        }
        rec_row_t *row = &job->rows[job->count++];
        strlcpy(row->path, full, sizeof(row->path));
        row->size = entry->size;
        row->item = NULL;
    }
    svc_storage_iter_end(it);
}

static int compare_rows(const void *a, const void *b)
{
    return strcmp(((const rec_row_t *)a)->path, ((const rec_row_t *)b)->path);
}

static void scan_task(void *arg)
{
    scan_job_t *job = arg;
    if (job->remove[0]) job->removed = svc_storage_remove(job->remove);
    const char *roots[] = { "/sdcard", "/internal" };
    for (unsigned i = 0; i < 2 && !atomic_load(&job->cancelled); i++) {
        if (job->recover) {
            unsigned repaired;
            svc_record_error_t err;
            svc_audio_meeting_recover(roots[i], &repaired, &err);
            job->repaired += repaired;
            if (err) job->failure = err;
        }
        scan_dir(job, roots[i], 1);
    }
    if (job->count > 1) qsort(job->rows, job->count, sizeof(*job->rows), compare_rows);
    lvgl_port_lock(0);
    if (atomic_load(&job->cancelled)) {
        free(job->rows);
        free(job);
        s_scan = NULL;
        if (s_foreground && s_rescan) scan();
    } else {
        atomic_store(&job->done, true);
    }
    lvgl_port_unlock();
    vTaskDelete(NULL);
}

static void scan(void)
{
    if (s_scan) { s_rescan = true; return; }
    scan_job_t *job = calloc(1, sizeof(*job));
    if (job) {
        atomic_init(&job->done, false);
        atomic_init(&job->cancelled, false);
        job->recover = s_recover;
        strlcpy(job->remove, s_remove, sizeof(job->remove));
        if (xTaskCreate(scan_task, "rec.scan", 5120, job, 3, NULL) == pdPASS) {
            s_scan = job;
            s_remove[0] = '\0';
            s_rescan = false;
            s_recover = false;
            return;
        }
        free(job);
    }
    fw_ui_toast("内存不足", 2000);
}

static void collect_scan(void)
{
    if (!s_scan || !atomic_load(&s_scan->done)) return;
    fw_ui_stage_stop(s_stage);
    lv_obj_clean(s_list);
    free(s_rows);
    s_rows = s_scan->rows;
    s_count = s_scan->count;
    s_mark_idx = -1;
    fw_ui_stage_start(s_stage, s_count, REC_BUILD_CHUNK, build_row, build_done, NULL);
    if (s_scan->remove[0]) fw_ui_toast(s_scan->removed == ESP_OK ? "已删除" : "删除失败", 1800);
    if (s_scan->failure) fw_ui_toast(error_text(s_scan->failure), 2500);
    else if (s_scan->repaired) fw_ui_toast("已恢复中断的录音", 2500);
    free(s_scan);
    s_scan = NULL;
    if (s_rescan) scan();
}

static void record_cb(lv_event_t *e)
{
    (void)e;
    svc_meeting_status_t m = svc_audio_meeting_status();
    if (s_session && m.session_id == s_session &&
        (session_busy(m) || !s_reported)) {
        svc_audio_meeting_stop(s_session);
    } else if (session_busy(m)) {
        fw_ui_toast("录音机忙", 1500);
    } else if (svc_audio_get_state() == SVC_AUDIO_STATE_RECORDING) {
        svc_audio_record_stop();
    } else if (svc_audio_meeting_start(&s_session) == ESP_OK) {
        s_reported = false;
    } else {
        fw_ui_toast("录音启动失败", 2000);
    }
    refresh_state();
}
static void row_cb(lv_event_t *e)
{
    const size_t idx = (size_t)(intptr_t)lv_event_get_user_data(e);
    if (idx >= s_count) return;

    const svc_audio_source_t src = { .type = SVC_AUDIO_SRC_FILE, .uri = s_rows[idx].path };
    if (svc_audio_play(&src) != ESP_OK) {
        fw_ui_toast("回放失败", 2000);
        ESP_LOGW(TAG, "play %s failed", s_rows[idx].path);
        return;
    }

    strlcpy(s_play_path, s_rows[idx].path, sizeof(s_play_path));
    refresh_state();
}

static void timer_cb(lv_timer_t *t)
{
    (void)t;

    collect_scan();
    svc_meeting_status_t m = svc_audio_meeting_status();
    if (!s_reported && s_session && m.session_id == s_session &&
        (m.state == SVC_MEETING_SAVED || m.state == SVC_MEETING_FAILED)) {
        s_reported = true;
        fw_ui_toast(m.state == SVC_MEETING_SAVED ? "录音已保存" : error_text(m.error), 2500);
        scan();
    }
    refresh_state();
}
/* ------------------------------- 删除 ------------------------------- */

/* 长按：先把目标拷出来（列表重建后会失效），确认后再删 */
static char s_del_path[REC_PATH_MAX] = "";
static char s_del_name[REC_PATH_MAX] = "";

static void del_confirm_cb(fw_dialog_btn_t btn, void *user)
{
    (void)user;
    if (btn != FW_DIALOG_BTN_OK) return;

    if (s_remove[0]) { fw_ui_toast("正在删除", 1500); return; }
    if (strcmp(s_del_path, s_play_path) == 0) {
        svc_audio_stop();
        s_play_path[0] = '\0';
    }
    strlcpy(s_remove, s_del_path, sizeof(s_remove));
    scan();
}

static void row_long_cb(lv_event_t *e)
{
    const size_t idx = (size_t)(intptr_t)lv_event_get_user_data(e);
    if (idx >= s_count) return;

    strlcpy(s_del_path, s_rows[idx].path, sizeof(s_del_path));
    strlcpy(s_del_name, rel_name(s_rows[idx].path), sizeof(s_del_name));

    char msg[REC_PATH_MAX + 64];
    snprintf(msg, sizeof(msg), "删除「%s」？删除后无法恢复。", s_del_name);
    app_dialog(s_root, "删除录音", msg, FW_DIALOG_BTN_OK | FW_DIALOG_BTN_CANCEL,
                 del_confirm_cb, NULL);
}

/* ------------------------------ 生命周期 ------------------------------ */

static void *recorder_on_create(void)
{
    lvgl_port_lock(0);

    lv_obj_t *body = NULL;
    s_root = fw_ui_page(&body);

    if (!s_stage) s_stage = fw_ui_stage_create();
    s_mark_idx = -1;
    svc_audio_state_t st = svc_audio_get_state();
    if (st != SVC_AUDIO_STATE_PLAYING && st != SVC_AUDIO_STATE_PAUSED)
        s_play_path[0] = '\0';
    /* 头部行：时长 + 状态 + 开始 / 停止（按钮图标随状态换，见 refresh_state） */
    lv_obj_t *head = lv_obj_create(body);
    lv_obj_set_size(head, lv_pct(100), 30);
    lv_obj_set_scrollable(head, false);
    lv_obj_set_style_bg_opa(head, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(head, 0, 0);
    lv_obj_set_style_pad_all(head, 0, 0);
    lv_obj_set_style_pad_column(head, 8, 0);
    lv_obj_set_flex_flow(head, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(head, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_elapsed = lv_label_create(head);
    lv_obj_set_flex_grow(s_elapsed, 1);
    lv_label_set_text(s_elapsed, "0:00");
    lv_obj_set_style_text_font(s_elapsed, fw_asset_font_20(), 0);
    lv_obj_set_style_text_color(s_elapsed, fw_theme_color_text_primary(), 0);

    s_state = lv_label_create(head);
    lv_label_set_text(s_state, "就绪");
    lv_obj_set_style_text_font(s_state, fw_asset_font_cn(), 0);
    lv_obj_set_style_text_color(s_state, fw_theme_color_text_secondary(), 0);

    lv_obj_t *btn = fw_ui_icon_btn(head, &icon_ui_mic, NULL, 36, record_cb, NULL);
    s_rec_img = lv_obj_get_child(btn, 0);

    /* 列表（余下的高度都给它） */
    s_list = fw_ui_list(body, "录音文件");
    lv_obj_set_width(s_list, lv_pct(100));
    lv_obj_set_flex_grow(s_list, 1);

    /* 1 s 轮询状态：先暂停，等进入前台（on_start / on_resume）再跑 */
    s_timer = lv_timer_create(timer_cb, 1000, NULL);
    if (s_timer != NULL) {
        lv_timer_pause(s_timer);
    }

    lvgl_port_unlock();

    refresh_state();
    return s_root;
}

/* on_start 与 on_resume 都挂这个函数：换主题重建时后台 App 也会走 on_create，
 * 而离开前台的 App 定时器是暂停的 —— 两条进入路径都要恢复；框架在"从桌面重新进入"
 * 时两个都会调，用 s_foreground 去重，别做两遍 */
static void recorder_on_resume(void *ctx)
{
    (void)ctx;
    if (s_foreground) return;

    s_foreground = true;
    if (s_timer != NULL) lv_timer_resume(s_timer);

    s_recover = true;
    scan();
}

static void recorder_on_pause(void *ctx)
{
    (void)ctx;
    fw_ui_stage_stop(s_stage);
    s_foreground = false;
    if (s_timer != NULL) lv_timer_pause(s_timer);
    if (s_scan) {
        /* 已提交的删除或修复可以收尾，任务释放自己的结果后才允许下一轮扫描。 */
        if (atomic_load(&s_scan->done)) {
            free(s_scan->rows);
            free(s_scan);
            s_scan = NULL;
        } else {
            atomic_store(&s_scan->cancelled, true);
        }
    }
    lv_obj_clean(s_list);
    free(s_rows);
    s_rows = NULL;
    s_count = 0;
    s_mark_idx = -1;

    /* 真的离开 App（回桌面 / 返回上一级）就停止录音与回放：这个 App 是"看着它在动"
     * 的界面，离开了不该还在录 / 还在放。换主题是前台原地重建，is_foreground 仍为真，
     * 那种情况不打断（重建后时长与状态会接上） */
    if (!fw_app_mgr_is_foreground("Recorder")) {
        svc_meeting_status_t m = svc_audio_meeting_status();
        if (s_session && m.session_id == s_session && session_busy(m)) {
            svc_audio_meeting_stop(s_session);
        } else if (!session_busy(m)) {
            svc_audio_stop();
        }
    }
}

static void recorder_on_destroy(void *ctx)
{
    (void)ctx;

    /* 先停分段构建：回调会用到下面要删的列表 */
    fw_ui_stage_stop(s_stage);

    /* 正在录 / 正在放都不在这里停：那是 svc_audio 的活，界面重建（换主题）不该打断它。
     * 重建时 on_create 会按真实状态把时长与列表标记接上 */

    lvgl_port_lock(0);
    if (s_timer != NULL) {
        lv_timer_delete(s_timer);
        s_timer = NULL;
    }
    if (s_root != NULL) {
        lv_obj_delete(s_root);
        s_root = NULL;
    }
    s_elapsed = NULL;
    s_state = NULL;
    s_rec_img = NULL;
    s_list = NULL;
    lvgl_port_unlock();

    free(s_rows);
    s_rows = NULL;
    s_count = 0;
    s_mark_idx = -1;
    s_foreground = false;
    fw_ui_stage_destroy(s_stage);
    s_stage = NULL;
}

const fw_app_desc_t app_recorder_desc = {
    .name = "Recorder",
    .title = "录音机",
    .icon = &icon_home_recorder,
    .on_create = recorder_on_create,
    .on_start = recorder_on_resume,
    .on_pause = recorder_on_pause,
    .on_resume = recorder_on_resume,
    .on_destroy = recorder_on_destroy,
};
