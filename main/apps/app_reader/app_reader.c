/* Apps - 阅读器。文件任务只保留最新请求，读卡时不持有界面锁。 */
#include "app_reader.h"
#include "reader_text.h"
#include "fw_common.h"
#include "svc_settings.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *TAG = "app.reader";

typedef struct {
    char path[READER_PATH_BYTES];
    unsigned generation;
    uint32_t index, position, size;
    int64_t modified;
    bool opening;
} read_request_t;

typedef struct {
    reader_block_t block;
    reader_page_t page;
} page_cache_t;

static lv_obj_t *s_title, *s_text, *s_progress, *s_prev, *s_next, *s_mark;
static page_cache_t *s_cache;
static read_request_t s_request;
static bool s_active, s_worker, s_pending, s_ready;
static atomic_uint s_generation;

static void controls(bool ready)
{
    s_ready = ready;
    lv_obj_set_disabled(s_prev, !ready || s_cache->page.start == 0);
    lv_obj_set_disabled(s_next, !ready || s_cache->page.next >= s_request.size);
    lv_obj_set_disabled(s_mark, !ready || s_request.size == 0);
}

static unsigned glyph_width(uint32_t cp)
{
    return lv_font_get_glyph_width(fw_asset_font_cn(), cp, 0);
}

static void display_page(uint32_t position)
{
    lv_obj_update_layout(s_text);
    int32_t height = lv_obj_get_content_height(s_text);
    int32_t width = lv_obj_get_content_width(s_text);
    unsigned line_height = lv_font_get_line_height(fw_asset_font_cn());
    reader_layout_t layout = {
        .width = width > 0 ? (unsigned)width : 1,
        .lines = height >= (int32_t)line_height ? (unsigned)height / line_height : 1,
        .glyph_width = glyph_width,
    };
    reader_find_page(&s_cache->block, position, &layout, &s_cache->page);
    lv_label_set_text(s_text, s_request.size ? s_cache->page.text : "空文件");
    unsigned pct = s_request.size
                       ? (unsigned)((uint64_t)s_cache->page.next * 100 / s_request.size)
                       : 100;
    lv_label_set_text_fmt(s_progress, "%u%%", pct);
    controls(true);
}

static bool cancelled(void *arg)
{
    const read_request_t *r = arg;
    return r->generation != atomic_load(&s_generation);
}

static void restore_bookmark(read_request_t *r)
{
    reader_bookmark_t mark;
    size_t len = sizeof(mark);
    char key[10];
    reader_bookmark_key(r->path, key);
    if (svc_settings_get_blob("reader", key, &mark, &len) == ESP_OK &&
        len == sizeof(mark) && reader_bookmark_matches(&mark, r->path, r->size, r->modified)) {
        r->position = mark.position;
        r->index = r->position / READER_BLOCK_BYTES;
    }
}

static const char *load_block(read_request_t *r, reader_block_t *block)
{
    struct stat st;
    if (stat(r->path, &st) != 0 || !S_ISREG(st.st_mode)) return "无法打开文件，请检查 TF 卡";
    if (st.st_size < 0 || (uint64_t)st.st_size > LONG_MAX) return "文件太大";
    if (r->opening) {
        r->size = (uint32_t)st.st_size;
        r->modified = st.st_mtime;
        restore_bookmark(r);
    } else if (r->size != (uint32_t)st.st_size || r->modified != st.st_mtime) {
        return "文件已更改，请重新打开";
    }
    if (cancelled(r)) return NULL;
    FILE *file = fopen(r->path, "rb");
    if (!file) return "无法打开文件，请检查 TF 卡";
    bool ok = reader_read_block(file, r->size, r->index, block, cancelled, r);
    if (fclose(file) != 0 || !ok) return "读取失败，请检查 TF 卡";
    return NULL;
}

static void block_ready(void *arg)
{
    /* 从任务交接到下一帧的间隙，用户也可能已退出或重新打开另一份文件。 */
    if ((uintptr_t)arg == atomic_load(&s_generation)) display_page(s_request.position);
}

static void read_task(void *arg)
{
    (void)arg;
    for (;;) {
        lvgl_port_lock(0);
        if (!s_pending) {
            s_worker = false;
            lvgl_port_unlock();
            break;
        }
        read_request_t r = s_request;
        s_pending = false;
        lvgl_port_unlock();

        reader_block_t block = {0};
        const char *error = load_block(&r, &block);
        lvgl_port_lock(0);
        if (!cancelled(&r)) {
            if (error) {
                ESP_LOGW(TAG, "read failed: %s", r.path);
                lv_label_set_text(s_text, error);
                lv_label_set_text(s_progress, "");
            } else {
                s_request = r;
                s_cache->block = block;
                if (lv_async_call(block_ready, (void *)(uintptr_t)r.generation) != LV_RESULT_OK) {
                    lv_label_set_text(s_text, "内存不足");
                    lv_label_set_text(s_progress, "");
                }
            }
        }
        lvgl_port_unlock();
    }
    vTaskDelete(NULL);
}

static void request_block(uint32_t index, uint32_t position, bool opening)
{
    controls(false);
    lv_label_set_text(s_progress, "读取中");
    s_request.index = index;
    s_request.position = position;
    s_request.opening = opening;
    s_request.generation = atomic_fetch_add(&s_generation, 1) + 1;
    s_pending = true;
    if (s_worker) return;
    s_worker = true;
    if (xTaskCreate(read_task, "app.reader", 6144, NULL, 3, NULL) != pdPASS) {
        s_worker = s_pending = false;
        lv_label_set_text(s_text, "内存不足");
        lv_label_set_text(s_progress, "");
    }
}

static void prev_cb(lv_event_t *e)
{
    (void)e;
    if (!s_ready || !s_cache->page.start) return;
    if (s_cache->page.start > s_cache->block.first) display_page(s_cache->page.start - 1);
    else request_block(s_request.index - 1, UINT32_MAX, false);
}

static void next_cb(lv_event_t *e)
{
    (void)e;
    if (!s_ready || s_cache->page.next >= s_request.size) return;
    if (s_cache->page.next < s_cache->block.end) display_page(s_cache->page.next);
    else request_block(s_request.index + 1, s_cache->page.next, false);
}

static void bookmark_cb(lv_event_t *e)
{
    (void)e;
    if (!s_ready || !s_request.size) return;
    reader_bookmark_t mark = {
        .size = s_request.size, .modified = s_request.modified, .position = s_cache->page.start,
    };
    strlcpy(mark.path, s_request.path, sizeof(mark.path));
    char key[10];
    reader_bookmark_key(mark.path, key);
    esp_err_t err = svc_settings_set_blob("reader", key, &mark, sizeof(mark));
    fw_ui_toast(err == ESP_OK ? "书签已保存" : "书签保存失败", 1500);
}

static void files_cb(lv_event_t *e)
{
    (void)e;
    if (fw_app_mgr_launch("File") != ESP_OK) fw_ui_toast("无法打开文件管理", 1500);
}

static lv_obj_t *toolbar(lv_obj_t *parent)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, lv_pct(100), 30);
    lv_obj_set_scrollable(bar, false);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(bar, 6, 0);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return bar;
}

static lv_obj_t *label(lv_obj_t *parent)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_label_set_text(obj, "");
    lv_obj_set_style_text_font(obj, fw_asset_font_cn(), 0);
    lv_obj_set_style_text_color(obj, fw_theme_color_text_primary(), 0);
    return obj;
}

static void *reader_create(void)
{
    lv_obj_t *body;
    lv_obj_t *root = fw_ui_page(&body);
    lv_obj_set_style_pad_all(body, 8, 0);
    lv_obj_set_style_pad_row(body, 4, 0);
    lv_obj_set_scrollable(body, false);
    lv_obj_t *bar = toolbar(body);
    fw_ui_icon_btn(bar, &icon_ui_folder, "文件", 68, files_cb, NULL);
    s_title = label(bar);
    lv_obj_set_flex_grow(s_title, 1);
    lv_label_set_long_mode(s_title, LV_LABEL_LONG_MODE_DOTS);
    s_progress = label(bar);

    s_text = label(body);
    lv_label_set_long_mode(s_text, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_width(s_text, lv_pct(100));
    lv_obj_set_flex_grow(s_text, 1);
    lv_obj_set_style_text_line_space(s_text, 0, 0);
    lv_obj_set_style_text_letter_space(s_text, 0, 0);

    bar = toolbar(body);
    s_prev = fw_ui_icon_btn(bar, &icon_ui_left, "上一页", 0, prev_cb, NULL);
    s_mark = fw_ui_icon_btn(bar, &icon_ui_pin, "书签", 0, bookmark_cb, NULL);
    s_next = fw_ui_icon_btn(bar, &icon_ui_right, "下一页", 0, next_cb, NULL);
    return root;
}

static void reader_show(void *ctx)
{
    (void)ctx;
    if (s_active) return;
    s_active = true;
    controls(false);
    lv_label_set_text(s_progress, "");
    const char *args = fw_app_mgr_get_args();
    if (strncmp(args, "path=", 5) != 0 || !reader_tf_path(args + 5)) {
        lv_label_set_text(s_title, "阅读器");
        lv_label_set_text(s_text, *args ? "无法打开此路径" : "尚未打开文本");
        return;
    }
    strlcpy(s_request.path, args + 5, sizeof(s_request.path));
    lv_label_set_text(s_title, strrchr(s_request.path, '/') + 1);
    s_cache = calloc(1, sizeof(*s_cache));
    if (!s_cache) {
        lv_label_set_text(s_text, "内存不足");
        return;
    }
    lv_label_set_text(s_text, "");
    request_block(0, 0, true);
}

static void reader_pause(void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&s_generation, 1);
    s_pending = s_active = s_ready = false;
    free(s_cache);
    s_cache = NULL;
}

static void reader_destroy(void *ctx)
{
    reader_pause(ctx);
    lv_obj_delete(ctx);
}

const fw_app_desc_t app_reader_desc = {
    .name = "Reader",
    .title = "阅读器",
    .icon = &icon_home_editor,
    .on_create = reader_create,
    .on_start = reader_show,
    .on_resume = reader_show,
    .on_pause = reader_pause,
    .on_destroy = reader_destroy,
};
