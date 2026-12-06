/* 真实 Music、App 管理器、分段构建器和 LVGL 的主机回归。 */
#include "fw_common.h"
#include "app_common.h"
#include "fw_icons.h"
#include "svc_common.h"
#include "src/misc/lv_timer_private.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); \
} } while (0)

static struct {
    unsigned scans, dirs, entries, ends, iter_live, iter_errors;
    unsigned rows_built, rows_deleted, rows_live;
    unsigned plays, stops, pauses, resumes, state_reads;
    size_t bytes, peak;
} metrics;
static struct { void *ptr; size_t bytes; } allocations[2];
static int allocation_fail_after = -1;
static unsigned library_size = 500;
static unsigned fail_dir_mask;
static int removed_track = -1;
static bool fail_other, fail_audio;
static svc_audio_state_t audio_state;
static char last_play[200];
static uint32_t ticks;
static unsigned lock_depth;
static lv_obj_t *home_root, *other_root;

/* 只计量 Music 自己的两个数组；LVGL 与真实框架的分配保持原实现。 */
static void *music_realloc(void *ptr, size_t bytes)
{
    if (allocation_fail_after == 0) return NULL;
    if (allocation_fail_after > 0) --allocation_fail_after;
    unsigned slot = 0;
    while (slot < 2 && allocations[slot].ptr != ptr && allocations[slot].ptr != NULL) ++slot;
    CHECK(slot < 2);
    void *next = realloc(ptr, bytes);
    if (!next) return NULL;
    metrics.bytes -= allocations[slot].bytes;
    allocations[slot].ptr = next;
    allocations[slot].bytes = bytes;
    metrics.bytes += bytes;
    if (metrics.bytes > metrics.peak) metrics.peak = metrics.bytes;
    return next;
}

static void music_free(void *ptr)
{
    if (!ptr) return;
    unsigned slot = 0;
    while (slot < 2 && allocations[slot].ptr != ptr) ++slot;
    CHECK(slot < 2);
    metrics.bytes -= allocations[slot].bytes;
    allocations[slot].ptr = NULL;
    allocations[slot].bytes = 0;
    free(ptr);
}

static void row_deleted(lv_event_t *event)
{
    (void)event;
    CHECK(metrics.rows_live);
    --metrics.rows_live;
    ++metrics.rows_deleted;
}

static lv_obj_t *measured_row(lv_obj_t *list, const lv_image_dsc_t *icon,
                              const char *text, const char *value,
                              lv_event_cb_t cb, void *user)
{
    lv_obj_t *row = fw_ui_list_add_icon(list, icon, text, value, cb, user);
    if (row) {
        ++metrics.rows_built;
        ++metrics.rows_live;
        lv_obj_add_event_cb(row, row_deleted, LV_EVENT_DELETE, NULL);
    }
    return row;
}

/* 不抽取或改写生命周期逻辑；直接编译所选版本的完整生产文件。 */
#define realloc music_realloc
#define free music_free
#define fw_ui_list_add_icon measured_row
#include MUSIC_SOURCE
#undef fw_ui_list_add_icon
#undef free
#undef realloc

size_t strlcpy(char *dst, const char *src, size_t capacity)
{
    size_t len = strlen(src);
    if (capacity) {
        size_t n = len < capacity - 1 ? len : capacity - 1;
        memcpy(dst, src, n);
        dst[n] = 0;
    }
    return len;
}

int lvgl_port_lock(unsigned timeout) { (void)timeout; ++lock_depth; return 1; }
void lvgl_port_unlock(void) { CHECK(lock_depth); --lock_depth; }
const lv_font_t *fw_asset_font_cn(void) { return LV_FONT_DEFAULT; }
const lv_font_t *fw_asset_font_cn_large(void) { return LV_FONT_DEFAULT; }
const lv_font_t *fw_asset_font_20(void) { return LV_FONT_DEFAULT; }
lv_color_t fw_theme_color_accent(void) { return lv_color_hex(0x0080ff); }
lv_color_t fw_theme_color_divider(void) { return lv_color_hex(0x303030); }
lv_color_t fw_theme_color_text_primary(void) { return lv_color_white(); }
lv_color_t fw_theme_color_text_secondary(void) { return lv_color_hex(0xc0c0c0); }
lv_color_t fw_theme_color_text_disabled(void) { return lv_color_hex(0x707070); }
lv_color_t fw_theme_color_bg_primary(void) { return lv_color_black(); }
lv_color_t fw_theme_color_bg_secondary(void) { return lv_color_hex(0x101010); }
lv_color_t fw_theme_color_bg_card(void) { return lv_color_hex(0x202020); }
lv_color_t fw_theme_color_border(void) { return lv_color_hex(0x404040); }

static const uint16_t icon_pixels[] = {0xffff, 0xffff, 0xffff, 0xffff};
#define ICON(name) const lv_image_dsc_t name = { \
    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565, \
               .w = 2, .h = 2, .stride = 4}, \
    .data_size = sizeof(icon_pixels), .data = (const uint8_t *)icon_pixels }
ICON(icon_home_music);
ICON(icon_ui_file_audio);
ICON(icon_ui_pause);
ICON(icon_ui_play);
ICON(icon_ui_left2);
ICON(icon_ui_right2);

void app_dialog(lv_obj_t *parent, const char *title, const char *message,
                fw_dialog_btn_t buttons, fw_dialog_cb_t cb, void *user)
{
    fw_ui_dialog(parent, title, message, buttons, cb, user);
}

/* 四个目录、三层递归；隐藏目录和第四层目录被真实 scan_dir 排除。 */
typedef struct {
    unsigned dir, cursor;
    svc_storage_entry_t entry;
} iterator_t;
static const char *const dirs[] = {
    "/sdcard", "/sdcard/music", "/sdcard/music/disc", "/internal"
};

static void track_path(unsigned index, char *path, size_t capacity)
{
    const char *dir = dirs[index < 300 ? 1 : index < 450 ? 2 : 3];
    snprintf(path, capacity, "%s/track%03u.%s", dir, index, index % 2 ? "WAV" : "MP3");
}

esp_err_t svc_storage_iter_start(const char *dir, svc_storage_iter_t *out)
{
    unsigned n = 0;
    while (n < 4 && strcmp(dir, dirs[n])) ++n;
    CHECK(n < 4);
    if (n == 0) ++metrics.scans;
    if (fail_dir_mask & (1u << n)) {
        ++metrics.iter_errors;
        *out = NULL;
        return ESP_FAIL;
    }
    iterator_t *it = calloc(1, sizeof(*it));
    CHECK(it);
    it->dir = n;
    *out = it;
    ++metrics.dirs;
    ++metrics.iter_live;
    return ESP_OK;
}

svc_storage_entry_t *svc_storage_iter_next(svc_storage_iter_t opaque)
{
    iterator_t *it = opaque;
    memset(&it->entry, 0, sizeof(it->entry));
    for (;;) {
        unsigned pos = it->cursor++;
        unsigned first = it->dir == 1 ? 0 : it->dir == 2 ? 300 : 450;
        unsigned limit = it->dir == 1 ? 300 : it->dir == 2 ? 450 : library_size;
        if (limit > library_size) limit = library_size;
        unsigned count = limit > first ? limit - first : 0;
        if (it->dir == 0) {
            if (pos >= 3) return NULL;
            const char *name = pos == 0 ? "music" : pos == 1 ? ".hidden" : "cover.jpg";
            strlcpy(it->entry.name, name, sizeof(it->entry.name));
            it->entry.is_dir = pos < 2;
        } else if (pos < count) {
            unsigned index = first + pos;
            if ((int)index == removed_track) continue;
            snprintf(it->entry.name, sizeof(it->entry.name), "track%03u.%s",
                     index, index % 2 ? "WAV" : "MP3");
        } else if (it->dir < 3 && pos == count) {
            strlcpy(it->entry.name, it->dir == 1 ? "disc" : "deep", sizeof(it->entry.name));
            it->entry.is_dir = true;
        } else return NULL;
        ++metrics.entries;
        return &it->entry;
    }
}

void svc_storage_iter_end(svc_storage_iter_t opaque)
{
    CHECK(opaque && metrics.iter_live);
    --metrics.iter_live;
    ++metrics.ends;
    free(opaque);
}

esp_err_t svc_storage_exists(const char *path, size_t *bytes)
{
    if (!strcmp(path, "/unindexed/external.MP3")) { *bytes = 4096; return ESP_OK; }
    const char *base = strrchr(path, '/');
    unsigned index;
    if (!base || sscanf(base, "/track%u", &index) != 1 || index >= library_size ||
        (int)index == removed_track) return ESP_ERR_NOT_FOUND;
    char expected[200];
    track_path(index, expected, sizeof(expected));
    if (strcmp(expected, path)) return ESP_ERR_NOT_FOUND;
    *bytes = 4096;
    return ESP_OK;
}

esp_err_t svc_storage_remove(const char *path)
{
    size_t bytes;
    if (svc_storage_exists(path, &bytes) != ESP_OK) return ESP_ERR_NOT_FOUND;
    const char *base = strrchr(path, '/');
    unsigned index;
    CHECK(base && sscanf(base, "/track%u", &index) == 1);
    removed_track = (int)index;
    return ESP_OK;
}

esp_err_t svc_audio_play(const svc_audio_source_t *source)
{
    CHECK(source && source->type == SVC_AUDIO_SRC_FILE && source->uri);
    ++metrics.plays;
    strlcpy(last_play, source->uri, sizeof(last_play));
    if (fail_audio) return ESP_FAIL;
    audio_state = SVC_AUDIO_STATE_PLAYING;
    return ESP_OK;
}
esp_err_t svc_audio_stop(void) { ++metrics.stops; audio_state = SVC_AUDIO_STATE_IDLE; return ESP_OK; }
esp_err_t svc_audio_pause(void) { ++metrics.pauses; audio_state = SVC_AUDIO_STATE_PAUSED; return ESP_OK; }
esp_err_t svc_audio_resume(void) { ++metrics.resumes; audio_state = SVC_AUDIO_STATE_PLAYING; return ESP_OK; }
svc_audio_state_t svc_audio_get_state(void) { ++metrics.state_reads; return audio_state; }

static uint32_t clock_now(void) { return ticks; }
static void display_flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    (void)area; (void)pixels;
    lv_display_flush_ready(display);
}
static void advance(unsigned ms)
{
    for (unsigned i = 0; i < ms; i += 20) {
        ticks += 20;
        lv_timer_handler();
        CHECK(!lock_depth);
    }
}
static void complete_rows(void)
{
    advance(1000);
    CHECK(!metrics.iter_live);
    CHECK(metrics.rows_live == s_count);
    for (size_t i = 0; i < s_count; ++i) CHECK(s_items[i]);
}
static void *home_create(void) { home_root = lv_obj_create(NULL); return home_root; }
static void *other_create(void)
{
    if (fail_other) return NULL;
    other_root = lv_obj_create(NULL);
    return other_root;
}
static void home_destroy(void *ctx) { lv_obj_delete(ctx); home_root = NULL; }
static void other_destroy(void *ctx) { lv_obj_delete(ctx); other_root = NULL; }
static const fw_app_desc_t home = {.name = "Home", .title = "Home", .on_create = home_create,
                                   .on_destroy = home_destroy};
static const fw_app_desc_t other = {.name = "Other", .title = "Other", .on_create = other_create,
                                    .on_destroy = other_destroy};

static void launch_music(const char *path)
{
    char uri[256];
    if (path) snprintf(uri, sizeof(uri), "Music?path=%s", path);
    CHECK((path ? fw_app_mgr_launch_uri(uri) : fw_app_mgr_launch("Music")) == ESP_OK);
    CHECK(fw_app_mgr_is_foreground("Music"));
    CHECK(s_root == lv_screen_active());
    CHECK(!lock_depth && !metrics.iter_live);
}
static void check_paused(void)
{
    CHECK(s_timer && s_timer->paused);
    CHECK(!s_paths && !s_items && !s_count && !s_paths_cap);
    CHECK(!metrics.bytes && !metrics.rows_live && !metrics.iter_live);
    unsigned built = metrics.rows_built, plays = metrics.plays, reads = metrics.state_reads;
    advance(1200);
    CHECK(built == metrics.rows_built && plays == metrics.plays && reads == metrics.state_reads);
}
static void report(const char *label, unsigned scans, unsigned dirs, unsigned entries,
                   unsigned rows, unsigned deletes, unsigned plays)
{
    printf("METRIC %s scans=%u dirs=%u entries=%u rows_built=%u rows_deleted=%u plays=%u\n",
           label, metrics.scans - scans, metrics.dirs - dirs, metrics.entries - entries,
           metrics.rows_built - rows, metrics.rows_deleted - deletes, metrics.plays - plays);
}
static unsigned rebuild_loads(void) { return MUSIC_EXPECT_BASELINE ? 2 : 1; }

static void theme_case(bool hidden, bool with_path)
{
    const char *path = with_path ? "/sdcard/music/track003.WAV" : NULL;
    launch_music(path);
    CHECK(metrics.scans == 1 && metrics.plays == (with_path ? 1u : 0u));
    complete_rows();
    CHECK(metrics.rows_built == 500 && metrics.rows_live == 500);
    report("cold", 0, 0, 0, 0, 0, 0);
    if (hidden) {
        CHECK(fw_app_mgr_launch("Other") == ESP_OK);
        check_paused();
    }
    unsigned scans = metrics.scans, rows = metrics.rows_built;
    unsigned deletes = metrics.rows_deleted, plays = metrics.plays, stops = metrics.stops;
    unsigned dirs_before = metrics.dirs, entries_before = metrics.entries;
    CHECK(fw_app_mgr_rebuild_all() == ESP_OK);
    if (hidden) {
        CHECK(metrics.scans == scans && metrics.plays == plays && metrics.rows_built == rows);
        CHECK(fw_app_mgr_back() == ESP_OK);
        CHECK(!strcmp(fw_app_mgr_get_args(), with_path ? "path=/sdcard/music/track003.WAV" : ""));
    }
    CHECK(metrics.scans - scans == rebuild_loads());
    CHECK(metrics.dirs - dirs_before == rebuild_loads() * 4);
    CHECK(metrics.entries - entries_before == rebuild_loads() * 505);
    CHECK(metrics.rows_built - rows == rebuild_loads() * 12);
    CHECK(metrics.plays - plays == (with_path ? rebuild_loads() : 0));
    CHECK(metrics.stops == stops);
    complete_rows();
    CHECK(metrics.rows_built - rows == 500 + (rebuild_loads() - 1) * 12);
    CHECK(metrics.rows_deleted - deletes == (hidden ? 0 : 500) + (rebuild_loads() - 1) * 12);
    if (with_path) CHECK(!strcmp(last_play, path));
    report(hidden ? "hidden-theme-return" : with_path ? "foreground-theme-path" : "foreground-theme",
           scans, dirs_before, entries_before, rows, deletes, plays);
}

/* 不在返回栈里的实例标成 stale 后，由普通 launch 重建，只加载一次。 */
static void inactive_theme_case(void)
{
    launch_music("/sdcard/music/track003.WAV");
    complete_rows();
    CHECK(fw_app_mgr_back_to_home() == ESP_OK);
    check_paused();
    unsigned scans = metrics.scans, dirs_before = metrics.dirs, entries_before = metrics.entries;
    unsigned rows = metrics.rows_built, deletes = metrics.rows_deleted, plays = metrics.plays;
    CHECK(fw_app_mgr_rebuild_all() == ESP_OK);
    CHECK(metrics.scans == scans && metrics.plays == plays && metrics.rows_built == rows);
    launch_music(NULL);
    complete_rows();
    CHECK(!fw_app_mgr_get_args()[0]);
    CHECK(metrics.scans - scans == 1 && metrics.dirs - dirs_before == 4);
    CHECK(metrics.entries - entries_before == 505 && metrics.plays == plays);
    CHECK(metrics.rows_built - rows == 500 && metrics.rows_deleted == deletes);
    report("inactive-theme-launch", scans, dirs_before, entries_before, rows, deletes, plays);
}

/* 目录迭代失败仍完成前台恢复，保留外部路径重播；下次恢复可重新扫描。 */
static void scan_failure_case(void)
{
    const char *path = "/sdcard/music/track003.WAV";
    launch_music(path);
    complete_rows();
    CHECK(fw_app_mgr_launch("Other") == ESP_OK);
    check_paused();
    unsigned plays = metrics.plays, errors = metrics.iter_errors;
    fail_dir_mask = 0x0f;
    CHECK(fw_app_mgr_back() == ESP_OK);
    CHECK(metrics.iter_errors - errors == 2 && !metrics.iter_live && !s_count);
    CHECK(lv_obj_get_child_count(s_list) == 1);
    CHECK(s_timer && !s_timer->paused && audio_state == SVC_AUDIO_STATE_PLAYING);
    CHECK(metrics.plays - plays == 1 && !strcmp(last_play, path));
    unsigned reads = metrics.state_reads;
    advance(600);
    CHECK(metrics.state_reads > reads);
    CHECK(fw_app_mgr_launch("Other") == ESP_OK);
    check_paused();
    fail_dir_mask = 0;
    CHECK(fw_app_mgr_back() == ESP_OK);
    complete_rows();
    CHECK(s_count == 500 && metrics.plays - plays == 2);
    printf("PASS scan-failure root-errors=2 resume-active=1 retry=500 path-replay=1\n");
}

static void resume_case(void)
{
    const char *path = "/sdcard/music/track003.WAV";
    launch_music(path);
    complete_rows();
    CHECK(fw_app_mgr_launch("Other") == ESP_OK);
    check_paused();
    unsigned scans = metrics.scans, plays = metrics.plays;
    CHECK(fw_app_mgr_back() == ESP_OK);
    CHECK(metrics.scans - scans == 1 && metrics.plays - plays == 1);
    CHECK(!strcmp(last_play, path));
    CHECK(!strcmp(fw_app_mgr_get_args(), "path=/sdcard/music/track003.WAV"));
    complete_rows();
    CHECK(fw_app_mgr_back_to_home() == ESP_OK);
    check_paused();
    scans = metrics.scans; plays = metrics.plays;
    launch_music(NULL);
    CHECK(!fw_app_mgr_get_args()[0]);
    CHECK(metrics.scans - scans == 1 && metrics.plays == plays);
    complete_rows();
    printf("PASS resume saved-path=1 home-clear-path=1\n");
}

static void replay_case(void)
{
    const char *paths[] = {"/sdcard/music/track003.WAV", "/unindexed/external.MP3", "/unindexed/external.MP3"};
    for (unsigned i = 0; i < 3; ++i) {
        unsigned plays = metrics.plays, scans = metrics.scans;
        launch_music(paths[i]);
        CHECK(metrics.plays - plays == 1 && metrics.scans - scans == 1);
        CHECK(!strcmp(last_play, paths[i]));
        complete_rows();
        CHECK(fw_app_mgr_launch("Other") == ESP_OK);
        check_paused();
    }
    printf("PASS external-path replay=3 unindexed=2\n");
}

static void failed_navigation_case(void)
{
    launch_music("/sdcard/music/track003.WAV");
    complete_rows();
    unsigned scans = metrics.scans, plays = metrics.plays;
    fail_other = true;
    CHECK(fw_app_mgr_launch("Other") == ESP_FAIL);
    CHECK(fw_app_mgr_is_foreground("Music") && s_root == lv_screen_active());
    CHECK(metrics.scans - scans == 1 && metrics.plays - plays == 1);
    CHECK(!strcmp(fw_app_mgr_get_args(), "path=/sdcard/music/track003.WAV"));
    complete_rows();
    printf("PASS failed-navigation resume-and-args=1\n");
}

static void controls_case(void)
{
    launch_music(NULL);
    complete_rows();
    lv_obj_send_event(s_items[499], LV_EVENT_SHORT_CLICKED, NULL);
    CHECK(strstr(last_play, "track499.WAV"));
    lv_obj_t *play_button = lv_obj_get_parent(s_play_img);
    lv_obj_t *bar = lv_obj_get_parent(play_button);
    lv_obj_send_event(lv_obj_get_child(bar, 2), LV_EVENT_SHORT_CLICKED, NULL);
    CHECK(strstr(last_play, "track000.MP3"));
    lv_obj_send_event(lv_obj_get_child(bar, 0), LV_EVENT_SHORT_CLICKED, NULL);
    CHECK(strstr(last_play, "track499.WAV"));
    lv_obj_send_event(play_button, LV_EVENT_SHORT_CLICKED, NULL);
    CHECK(audio_state == SVC_AUDIO_STATE_PAUSED && metrics.pauses == 1);
    lv_obj_send_event(play_button, LV_EVENT_SHORT_CLICKED, NULL);
    CHECK(audio_state == SVC_AUDIO_STATE_PLAYING && metrics.resumes == 1);
    advance(600);
    unsigned plays = metrics.plays;
    audio_state = SVC_AUDIO_STATE_IDLE;
    advance(600);
    CHECK(metrics.plays == plays + 1 && strstr(last_play, "track000.MP3"));
    unsigned scans = metrics.scans;
    lv_obj_send_event(s_items[0], LV_EVENT_LONG_PRESSED, NULL);
    del_confirm_cb(FW_DIALOG_BTN_OK, NULL);
    CHECK(removed_track == 0 && metrics.scans == scans + 1 && !s_path[0]);
    CHECK(audio_state == SVC_AUDIO_STATE_IDLE);
    complete_rows();
    CHECK(s_count == 499);
    printf("PASS controls wrap/pause/resume/natural-end/delete\n");
}

static void pending_case(void)
{
    launch_music("/sdcard/music/track003.WAV");
    CHECK(metrics.rows_built == 12);
    CHECK(fw_app_mgr_back_to_home() == ESP_OK);
    CHECK(audio_state == SVC_AUDIO_STATE_IDLE);
    check_paused();
    printf("PASS pending-exit rows=12 arrays_live=0 callbacks_after_exit=0\n");
}

static void empty_case(void)
{
    library_size = 0;
    launch_music(NULL);
    CHECK(!s_count && !metrics.rows_live);
    CHECK(lv_obj_get_child_count(s_list) == 1);
    unsigned plays = metrics.plays;
    lv_obj_send_event(lv_obj_get_parent(s_play_img), LV_EVENT_SHORT_CLICKED, NULL);
    CHECK(metrics.plays == plays);
    CHECK(fw_app_mgr_back_to_home() == ESP_OK);
    check_paused();
    printf("PASS empty hint=1 plays=0 arrays_live=0\n");
}

static void oom_case(void)
{
    for (int delay = 0; delay < 10; ++delay) {
        allocation_fail_after = delay;
        launch_music(NULL);
        CHECK(s_count <= 500);
        CHECK(!metrics.iter_live);
        CHECK(fw_app_mgr_back_to_home() == ESP_OK);
        check_paused();
        allocation_fail_after = -1;
        launch_music(NULL);
        complete_rows();
        CHECK(s_count == 500);
        CHECK(fw_app_mgr_back_to_home() == ESP_OK);
        check_paused();
    }
    printf("PASS persistent-array-oom points=10 retry=10 arrays_live=0\n");
}

static void limits_case(void)
{
    library_size = 700;
    launch_music(NULL);
    complete_rows();
    CHECK(s_count == 512 && s_paths_cap == 512);
    CHECK(s_paths[511][0] && !metrics.iter_live);
    printf("PASS limit collected=512 available=700 heap_peak_host=%zu\n", metrics.peak);
}

static void create_case(void)
{
    lv_obj_t *root = app_music_desc.on_create();
    CHECK(root);
    CHECK(metrics.scans == (MUSIC_EXPECT_BASELINE ? 1u : 0u));
    CHECK(metrics.plays == 0);
    if (!MUSIC_EXPECT_BASELINE) CHECK(s_timer && s_timer->paused && !metrics.bytes);
    app_music_desc.on_destroy(root);
    CHECK(!s_root && !s_timer && !s_stage && !metrics.bytes && !metrics.rows_live);
    printf("PASS create-only scans=%u paused_new=%d\n", metrics.scans, !MUSIC_EXPECT_BASELINE);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    lv_init();
    lv_tick_set_cb(clock_now);
    lv_display_t *display = lv_display_create(320, 240);
    CHECK(display);
    static uint16_t buffer[320 * 10];
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display, buffer, NULL, sizeof(buffer), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, display_flush);
    CHECK(fw_app_mgr_init() == ESP_OK);
    CHECK(fw_app_mgr_register(&home) == ESP_OK);
    CHECK(fw_app_mgr_register(&other) == ESP_OK);
    CHECK(fw_app_mgr_register(&app_music_desc) == ESP_OK);
    CHECK(fw_app_mgr_launch("Home") == ESP_OK);
    if (!strcmp(argv[1], "theme")) theme_case(false, true);
    else if (!strcmp(argv[1], "theme-no-path")) theme_case(false, false);
    else if (!strcmp(argv[1], "hidden-theme")) theme_case(true, true);
    else if (!strcmp(argv[1], "hidden-theme-no-path")) theme_case(true, false);
    else if (!strcmp(argv[1], "inactive-theme")) inactive_theme_case();
    else if (!strcmp(argv[1], "scan-failure")) scan_failure_case();
    else if (!strcmp(argv[1], "resume")) resume_case();
    else if (!strcmp(argv[1], "replay")) replay_case();
    else if (!strcmp(argv[1], "failed-navigation")) failed_navigation_case();
    else if (!strcmp(argv[1], "controls")) controls_case();
    else if (!strcmp(argv[1], "pending-exit")) pending_case();
    else if (!strcmp(argv[1], "empty")) empty_case();
    else if (!strcmp(argv[1], "oom")) oom_case();
    else if (!strcmp(argv[1], "limit")) limits_case();
    else if (!strcmp(argv[1], "create")) create_case();
    else CHECK(false);
    CHECK(fw_app_mgr_back_to_home() == ESP_OK);
    if (s_root) {
        check_paused();
        app_music_desc.on_destroy(s_root);
    }
    CHECK(!metrics.bytes && !metrics.rows_live && !metrics.iter_live);
    CHECK(!s_root && !s_timer && !s_stage);
    CHECK(!lock_depth && metrics.dirs == metrics.ends);
    printf("PASS %s baseline=%d arrays_live=0 iter_live=0 rows_live=0\n", argv[1], MUSIC_EXPECT_BASELINE);
    /* 显示、通用测试页与 LVGL 自有定时器由 LVGL 统一回收。 */
    lv_deinit();
    return 0;
}
