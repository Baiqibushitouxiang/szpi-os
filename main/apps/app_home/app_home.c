/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Apps - Home（桌面）
 *
 * 一屏 4×2 = 8 个应用格子，超出可左右滑动翻页（lv_tileview）。
 * 每个格子：上方彩色图标（App 描述符的 icon），下方中文标题（描述符的 title），
 * 标题居中、只占一行，放不下（超过 4 个汉字）由 LVGL 的 dots 模式换成 "..."。
 * 标题顺序 = App 注册顺序。
 * 顶部状态栏由 fw_statusbar 提供，不属于桌面内容。
 */

#include "app_home.h"
#include "szapp.h"
#include "svc_event_bus.h"
#include "fw_icons.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "fw_common.h"
#include "src/core/lv_obj_draw_private.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include "src/misc/lv_timer_private.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#ifdef SZPI_DIRECTORY_CHECK
#include "esp_timer.h"
#endif
#include <string.h>
#include <stdlib.h>

static const char *TAG = "app.home";

#define HOME_COLS       4
#define HOME_ROWS       2
#define HOME_PER_PAGE   (HOME_COLS * HOME_ROWS)
#define HOME_ITEM_W     73
#define HOME_ITEM_H     76
#define HOME_GAP        5      /* 列间距与网格内边距；行间距沿用 fw_ui_grid 的 10 */
#define HOME_SNAP_MS    95
#define HOME_SCROLL_REFRESH_MS 20
#define HOME_PACKAGE_MAX 64
#define HOME_PACKAGE_STACK_BYTES 6144
#define HOME_PAGE_MAX   ((FW_APP_MAX - 1 + HOME_PACKAGE_MAX + HOME_PER_PAGE - 1) / HOME_PER_PAGE)

static szapp_launcher_entry_t *s_packages;
static size_t s_package_count, s_native_count, s_native_pages;
static unsigned s_generation;
static bool s_scan_busy, s_launch_busy;
static bool s_card_removed, s_packages_stale;
static char s_anchor[SZAPP_ID_MAX + 1];
static lv_obj_t *s_dot_bar;

static lv_obj_t *s_root = NULL;
static lv_obj_t *s_tiles[HOME_PAGE_MAX] = { 0 };
static lv_obj_t *s_grid[HOME_PAGE_MAX];
static lv_obj_t *s_image[HOME_PAGE_MAX];
static lv_draw_buf_t *s_bitmap[HOME_PAGE_MAX];
static bool s_scrolling;
static bool s_foreground;
static lv_timer_t *s_scroll_refresh;
static uint32_t s_previous_period;
static lv_anim_exec_xcb_t s_snap_exec;
static lv_anim_deleted_cb_t s_snap_deleted;
static lv_timer_t *s_build_timer;
static size_t s_build_page;
static lv_obj_t *s_dots[HOME_PAGE_MAX] = { 0 };
static size_t s_page_cnt = 0;
static size_t s_page_cur = 0;

static bool s_fast = true;
static lv_obj_t *s_tileview;
static void populate_nearby(void);
static void start_job(const char *id);
#if SZPI_DISPLAY_CHECK
static bool s_fast_requested = true;
static unsigned s_snap_ms = HOME_SNAP_MS;
#else
static const unsigned s_snap_ms = HOME_SNAP_MS;
#endif

static void update_viewport(void)
{
    if (!s_tileview || !s_page_cnt) return;
    const int32_t full = lv_display_get_vertical_resolution(lv_obj_get_display(s_tileview))
                         - FW_STATUSBAR_H;
    /* 每次横移 LVGL 都会使整个 tileview 失效。上下等量收紧，保留中心和原触摸范围。 */
    lv_obj_update_layout(s_tileview);
    int32_t extent = lv_obj_get_height(s_grid[0]) + 2 * lv_obj_get_ext_draw_size(s_grid[0]);
    int32_t margin = s_fast && extent > 0 && extent < full ? (full - extent) / 2 : 0;
    lv_obj_set_height(s_tileview, full - 2 * margin);
    lv_obj_align(s_tileview, LV_ALIGN_BOTTOM_MID, 0, -margin);
    lv_obj_set_ext_click_area(s_tileview, margin);
}

#if SZPI_DISPLAY_CHECK
void app_home_bench_fast(bool on)
{
    lvgl_port_lock(0);
    s_fast_requested = on;
    if (!s_scrolling && s_fast != on) {
        s_fast = on;
        update_viewport();
    }
    lvgl_port_unlock();
}

void app_home_bench_snap_ms(unsigned ms)
{
    lvgl_port_lock(0);
    if ((ms == HOME_SNAP_MS || ms == 65) && !s_scrolling &&
        (!s_tileview || !lv_obj_is_scrolling(s_tileview))) s_snap_ms = ms;
    lvgl_port_unlock();
}
#endif

/* 页码指示点：当前页强调色，其余用分隔线色 */
static void page_refresh(void)
{
    for (size_t i = 0; i < s_page_cnt; i++) {
        if (s_dots[i] == NULL) continue;
        lv_obj_set_style_bg_color(s_dots[i],
                                  (i == s_page_cur) ? fw_theme_color_accent()
                                                    : fw_theme_color_divider(), 0);
    }
}

static void tile_changed_cb(lv_event_t *e)
{
    lv_obj_t *tv = lv_event_get_target(e);
    if (tv == NULL) return;

    lv_obj_t *act = lv_tileview_get_tile_active(tv);
    for (size_t i = 0; i < s_page_cnt; i++) {
        if (s_tiles[i] == act) {
            s_page_cur = i;
            break;
        }
    }
    page_refresh();
    populate_nearby();
}

static void show_scroll_cache(void)
{
    if (!s_foreground || s_scrolling) return;
    s_scrolling = true;
    lv_timer_t *timer = lv_display_get_refr_timer(lv_obj_get_display(s_tileview));
    if (s_fast && timer && timer->period != HOME_SCROLL_REFRESH_MS) {
        s_previous_period = timer->period;
        s_scroll_refresh = timer;
        lv_timer_set_period(timer, HOME_SCROLL_REFRESH_MS);
    }
    for (size_t i = 0; i < s_page_cnt; ++i) {
        if (!s_image[i]) continue;
        lv_obj_set_hidden(s_image[i], false);
        if (s_fast) {
            /* 分层透明度为零时 LVGL 直接返回，原按钮仍参与命中。 */
            lv_obj_set_style_opa_layered(s_grid[i], LV_OPA_TRANSP, 0);
            continue;
        }
        lv_obj_set_style_opa(s_grid[i], LV_OPA_TRANSP, 0);
    }
}

static void finish_scroll(void)
{
    if (!s_scrolling) return;
    s_scrolling = false;
    if (s_scroll_refresh) {
        if (s_scroll_refresh == lv_display_get_refr_timer(lv_obj_get_display(s_tileview)) &&
            s_scroll_refresh->period == HOME_SCROLL_REFRESH_MS) {
            lv_timer_set_period(s_scroll_refresh, s_previous_period);
        }
        s_scroll_refresh = NULL;
    }
    for (size_t i = 0; i < s_page_cnt; ++i) {
        if (!s_image[i]) continue;
        if (s_fast) lv_obj_set_style_opa_layered(s_grid[i], LV_OPA_COVER, 0);
        else
            lv_obj_set_style_opa(s_grid[i], LV_OPA_COVER, 0);
        lv_obj_set_hidden(s_image[i], true);
    }
#if SZPI_DISPLAY_CHECK
    if (s_fast != s_fast_requested) {
        s_fast = s_fast_requested;
        update_viewport();
    }
#endif
}

static void snap_start(lv_anim_t *anim)
{
    (void)anim;
    show_scroll_cache();
}

static void snap_deleted(lv_anim_t *anim)
{
    /* LVGL 只为已执行首帧的吸附发送 END；首帧前被取消也要归还刷新周期。 */
    if (s_snap_deleted) s_snap_deleted(anim);
    if (!anim->start_cb_called) finish_scroll();
}

static void tile_scroll_begin(lv_event_t *e)
{
    if (!s_foreground) return;
    lv_anim_t *anim = lv_event_get_param(e);
    if (!anim) {
        show_scroll_cache();
        return;
    }
    lv_anim_set_duration(anim, s_snap_ms);
    if (!s_fast) {
        show_scroll_cache();
        return;
    }
    s_snap_exec = anim->exec_cb;
    s_snap_deleted = anim->deleted_cb;
    lv_anim_set_start_cb(anim, snap_start);
    lv_anim_set_deleted_cb(anim, snap_deleted);
}

static void tile_scroll_end(lv_event_t *e)
{
    /* 指针松手的 END 可能紧跟在吸附的 BEGIN 后面；动画结束才恢复。 */
    if (s_fast && lv_event_get_param(e) && s_snap_exec && lv_anim_get(s_tileview, s_snap_exec)) return;
    finish_scroll();
}

static void build_page_cache(lv_timer_t *t)
{
    if (s_scrolling || lv_screen_active() != s_root) return;
    size_t p = s_build_page++;
    s_bitmap[p] = lv_snapshot_take(s_grid[p], LV_COLOR_FORMAT_RGB565);
    if (s_bitmap[p]) {
        s_image[p] = lv_image_create(s_tiles[p]);
    }
    if (s_image[p]) {
        lv_image_set_src(s_image[p], s_bitmap[p]);
        /* 快照四边的外绘区等宽，与原网格同中心；调整视口后两者也一起移动。 */
        lv_obj_center(s_image[p]);
        lv_obj_set_clickable(s_image[p], false);
        lv_obj_set_hidden(s_image[p], true);
    }
    if (s_build_page >= s_native_pages) {
        lv_timer_delete(t);
        s_build_timer = NULL;
    }
}

static void launch_cb(lv_event_t *e)
{
    const char *name = (const char *)lv_event_get_user_data(e);
    if (name != NULL) {
        fw_app_mgr_launch(name);
    }
}

/* 一个网格单元：有 App 时可点卡片，无 App 时空槽（保持网格完整，不显得空洞） */
static void package_click(lv_event_t *e)
{
    start_job(lv_event_get_user_data(e));
}

static void add_cell(lv_obj_t *grid, const fw_app_desc_t *app, const szapp_launcher_entry_t *package)
{
    lv_obj_t *cell;

    if (app || package) {
        const char *title = package ? package->name : (app->title ? app->title : app->name);
        const lv_image_dsc_t *image = package ? &icon_home_scripts : app->icon;
        cell = lv_button_create(grid);
        lv_obj_add_event_cb(cell, package ? package_click : launch_cb, LV_EVENT_SHORT_CLICKED,
                            package ? (void *)package->id : (void *)app->name);
        lv_obj_set_style_bg_color(cell, fw_theme_color_bg_card(), 0);
        lv_obj_set_style_border_color(cell, fw_theme_color_border(), 0);

        if (image != NULL) {
            lv_obj_t *icon = lv_image_create(cell);
            lv_image_set_src(icon, image);
            lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 7);
        }

        /* 标题只占一行：宽度够放 4 个汉字 + "..."，放不下由 dots 模式截断 */
        lv_obj_t *label = lv_label_create(cell);
        lv_obj_set_width(label, HOME_ITEM_W - 2);
        lv_obj_set_height(label, lv_font_get_line_height(fw_asset_font_cn()));
        lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
        lv_label_set_text(label, title);
        lv_obj_set_style_text_font(label, fw_asset_font_cn(), 0);
        lv_obj_set_style_text_color(label, fw_theme_color_text_primary(), 0);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(label, LV_ALIGN_BOTTOM_MID, 0, -6);
    } else {
        cell = lv_obj_create(grid);
        lv_obj_set_clickable(cell, false);
        /* 空槽贴近页面底色，只留下分隔线色的网格线，避免在浅色主题下看起来也像卡片 */
        lv_obj_set_style_bg_color(cell, fw_theme_color_bg_primary(), 0);
        lv_obj_set_style_border_color(cell, fw_theme_color_divider(), 0);
    }

    lv_obj_set_size(cell, HOME_ITEM_W, HOME_ITEM_H);
    lv_obj_set_scrollable(cell, false);
    lv_obj_set_style_radius(cell, 12, 0);
    lv_obj_set_style_border_width(cell, 1, 0);
    lv_obj_set_style_shadow_width(cell, 0, 0);
    lv_obj_set_style_pad_all(cell, 0, 0);
}

static void make_tile(size_t p)
{
    lv_obj_t *tile = lv_tileview_add_tile(s_tileview, p, 0, LV_DIR_HOR);
    lv_obj_set_scrollable(tile, false);
    lv_obj_set_style_bg_opa(tile, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(tile, 0, 0);
    s_tiles[p] = tile;
}

static lv_obj_t *make_grid(size_t p)
{
    lv_obj_t *tile = s_tiles[p];
    lv_obj_t *grid = fw_ui_grid(tile, HOME_COLS, HOME_ITEM_W, HOME_ITEM_H);
    /* fw_ui_grid 的默认间距（列 8 / 内边距 6）偏大，桌面收紧列间距与内边距并把宽度
     * 算准；行间距保持它的默认值 10（两行之间留松一点） */
    lv_obj_set_style_pad_all(grid, HOME_GAP, 0);
    lv_obj_set_style_pad_column(grid, HOME_GAP, 0);
    lv_obj_set_width(grid, HOME_COLS * HOME_ITEM_W + (HOME_COLS - 1) * HOME_GAP + 2 * HOME_GAP);
    lv_obj_align(grid, LV_ALIGN_CENTER, 0, 0);

    s_grid[p] = grid;
    lv_obj_set_style_bg_color(grid, fw_theme_color_bg_primary(), 0);
    lv_obj_set_style_bg_opa(grid, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(grid, 0, 0);
    return grid;
}

static void rebuild_dots(void)
{
    memset(s_dots, 0, sizeof(s_dots));
    if (s_dot_bar) lv_obj_delete(s_dot_bar);
    s_dot_bar = NULL;
    if (s_page_cnt <= 1) return;
    lv_obj_t *dots = s_dot_bar = lv_obj_create(s_root);
    lv_obj_set_size(dots, LV_SIZE_CONTENT, 8);
    lv_obj_set_style_bg_opa(dots, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(dots, 0, 0);
    lv_obj_set_style_pad_all(dots, 0, 0);
    lv_obj_set_style_pad_column(dots, 6, 0);
    lv_obj_set_scrollable(dots, false);
    lv_obj_set_clickable(dots, false);
    lv_obj_set_flex_flow(dots, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dots, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_align(dots, LV_ALIGN_BOTTOM_MID, 0, -6);

    for (size_t i = 0; i < s_page_cnt; i++) {
        lv_obj_t *dot = lv_obj_create(dots);
        lv_obj_set_size(dot, 6, 6);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(dot, 0, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(dot, fw_theme_color_divider(), 0);
        lv_obj_set_scrollable(dot, false);
        lv_obj_set_clickable(dot, false);
        s_dots[i] = dot;
    }
    page_refresh();
}

static bool package_position(const char *id, size_t *page, size_t *cell)
{
    for (size_t i = 0; i < s_package_count; ++i) {
        if (strcmp(id, s_packages[i].id)) continue;
        *page = (s_native_count + i) / HOME_PER_PAGE;
        *cell = (s_native_count + i) % HOME_PER_PAGE;
        return true;
    }
    return false;
}

bool app_home_package_position(const char *id, size_t *page, size_t *cell)
{
    if (!id || !page || !cell) return false;
    lvgl_port_lock(0);
    bool found = s_foreground && !s_card_removed && !s_packages_stale && package_position(id, page, cell);
    lvgl_port_unlock();
    return found;
}

static void fill_tail(size_t page, size_t first)
{
    lv_obj_t *grid = s_grid[page];
    while (lv_obj_get_child_count(grid) > first) lv_obj_delete(lv_obj_get_child(grid, -1));
    for (size_t k = first; k < HOME_PER_PAGE; ++k) {
        size_t i = page * HOME_PER_PAGE + k - s_native_count;
        add_cell(grid, NULL, i < s_package_count ? &s_packages[i] : NULL);
    }
}

static void populate_nearby(void)
{
    for (size_t p = s_native_pages; p < s_page_cnt; ++p) {
        if (p + 1 >= s_page_cur && p <= s_page_cur + 1) {
            if (!s_grid[p]) {
                make_grid(p);
                fill_tail(p, 0);
            }
        } else if (s_grid[p]) {
            lv_obj_delete(s_grid[p]);
            s_grid[p] = NULL;
        }
    }
}

static void drop_cache(size_t page)
{
    if (s_image[page]) {
        lv_obj_delete(s_image[page]);
        s_image[page] = NULL;
    }
    if (s_bitmap[page]) {
        lv_image_cache_drop(s_bitmap[page]);
        lv_draw_buf_destroy(s_bitmap[page]);
        s_bitmap[page] = NULL;
    }
}

static void clear_packages(void)
{
    if (!s_packages) return;
    if (s_page_cur >= s_native_pages) {
        s_page_cur = s_native_pages - 1;
        lv_tileview_set_tile(s_tileview, s_tiles[s_native_pages - 1], LV_ANIM_OFF);
    }
    while (s_page_cnt > s_native_pages) {
        size_t p = --s_page_cnt;
        drop_cache(p);
        lv_obj_delete(s_tiles[p]);
        s_tiles[p] = s_grid[p] = NULL;
    }
    s_package_count = 0;
    if (!s_native_count || s_native_count % HOME_PER_PAGE) {
        drop_cache(s_native_pages - 1);
        fill_tail(s_native_pages - 1, s_native_count % HOME_PER_PAGE);
    }
    free(s_packages);
    s_packages = NULL;
    rebuild_dots();
}

typedef struct {
    unsigned generation;
    char id[SZAPP_ID_MAX + 1];
    szapp_launcher_entry_t *items;
    size_t count;
    bool limited;
} home_job_t;

static lv_timer_t *s_apply;
static home_job_t *s_pending_packages;

static void free_job(home_job_t *j)
{
    if (!j) return;
    free(j->items);
    free(j);
}

static esp_err_t scan_packages(home_job_t *j)
{
    size_t cap = HOME_PACKAGE_MAX, total = 0;
    while (cap >= HOME_PER_PAGE && !(j->items = malloc(cap * sizeof(*j->items)))) cap /= 2;
    if (!j->items) return ESP_ERR_NO_MEM;
    esp_err_t err = szapp_list_installed(j->items, cap, &total);
    if (err != ESP_OK && err != ESP_ERR_INVALID_SIZE) return err;
    j->limited = total > cap;
    j->count = j->limited ? cap : total;
    if (j->count && j->count < cap) {
        szapp_launcher_entry_t *smaller = realloc(j->items, j->count * sizeof(*j->items));
        if (smaller) j->items = smaller;
    }
    return ESP_OK;
}

static void apply_packages(lv_timer_t *t)
{
    /* 拖动结束后再换最后一页的空格，避免删除正在绘制的快照。 */
    if (s_scrolling) return;
    home_job_t *j = s_pending_packages;
    s_pending_packages = NULL;
    lv_timer_delete(t);
    s_apply = NULL;
    clear_packages();
    s_packages_stale = false;
    if (!j) return;
    s_packages = j->items;
    s_package_count = j->count;
    size_t pages = (s_native_count + j->count + HOME_PER_PAGE - 1) / HOME_PER_PAGE;
    while (s_page_cnt < pages) {
        make_tile(s_page_cnt);
        ++s_page_cnt;
    }
    if (!s_native_count || s_native_count % HOME_PER_PAGE) {
        drop_cache(s_native_pages - 1);
        fill_tail(s_native_pages - 1, s_native_count % HOME_PER_PAGE);
    }
    rebuild_dots();
    size_t p, k;
    if (s_anchor[0] && package_position(s_anchor, &p, &k)) {
        lv_obj_update_layout(s_tileview);
        lv_tileview_set_tile(s_tileview, s_tiles[p], LV_ANIM_OFF);
    }
    s_anchor[0] = '\0';
    populate_nearby();
    if (j->limited) fw_ui_toast("桌面仅显示部分应用，其余见应用目录", 2400);
    free(j);
}

static bool schedule_packages(home_job_t *j)
{
    if (!s_apply) s_apply = lv_timer_create(apply_packages, 20, NULL);
    if (!s_apply) return false;
    free_job(s_pending_packages);
    s_pending_packages = j;
    return true;
}

static void storage_changed(const svc_event_t *event, void *user)
{
    (void)user;
    lvgl_port_lock(0);
    if (s_foreground) {
        ++s_generation;
        s_card_removed = event->id == SVC_EVENT_SD_UNMOUNTED;
        s_packages_stale = true;
        s_anchor[0] = '\0';
        schedule_packages(NULL);
        start_job(NULL);
    }
    lvgl_port_unlock();
}

static void package_worker(void *arg)
{
    home_job_t *j = arg;
    bool launch = j->id[0] != '\0';
    lvgl_port_lock(0);
    bool current = s_foreground && j->generation == s_generation;
    lvgl_port_unlock();
    esp_err_t err = ESP_OK;
    if (current) {
#ifdef SZPI_DIRECTORY_CHECK
        int64_t start = esp_timer_get_time();
#endif
        err = launch ? szapp_launch(j->id) : scan_packages(j);
#ifdef SZPI_DIRECTORY_CHECK
        ESP_LOGI(TAG, "packages action=%s count=%u us=%lld stack_free=%u result=%s",
                 launch ? "launch" : "scan", (unsigned)j->count,
                 (long long)(esp_timer_get_time() - start),
                 (unsigned)uxTaskGetStackHighWaterMark(NULL), esp_err_to_name(err));
#endif
    }
    lvgl_port_lock(0);
    if (launch) s_launch_busy = false;
    else s_scan_busy = false;
    if (s_foreground && j->generation == s_generation) {
        if (err != ESP_OK) {
            if (launch) fw_ui_toast("启动失败，请检查应用和 TF 卡", 2200);
            else if (err != ESP_ERR_NOT_FOUND) fw_ui_toast("无法读取已安装应用", 2000);
        } else if (!launch && j->count) {
            if (schedule_packages(j)) j = NULL;  /* 由回调或离开桌面时回收 */
            else fw_ui_toast("内存不足", 1800);
        }
    } else if (s_foreground && !launch) {
        start_job(NULL);
    }
    lvgl_port_unlock();
    free_job(j);
    vTaskDelete(NULL);
}

static void start_job(const char *id)
{
    bool *busy = id ? &s_launch_busy : &s_scan_busy;
    if (!s_foreground || *busy || s_card_removed || (id && s_packages_stale)) return;
    home_job_t *j = calloc(1, sizeof(*j));
    if (j) {
        j->generation = s_generation;
        if (id) {
            strcpy(j->id, id);
            strcpy(s_anchor, id);
        }
        *busy = true;
        if (xTaskCreate(package_worker, "home_pkg", HOME_PACKAGE_STACK_BYTES, j, 2, NULL) == pdPASS) return;
        *busy = false;
        free(j);
    }
    fw_ui_toast("内存不足", 1800);
}

static void home_screen_event(lv_event_t *e);

static void *home_on_create(void)
{
    lvgl_port_lock(0);

    s_root = lv_obj_create(NULL);
    lv_obj_set_scrollable(s_root, false);
    lv_obj_set_style_bg_color(s_root, fw_theme_color_bg_primary(), 0);

    /* 收集除 Home 自身以外的 App：注册顺序即网格顺序，脚本管理在左上角第一个 */
    const fw_app_desc_t *apps[FW_APP_MAX];
    size_t n = fw_app_mgr_list(apps, FW_APP_MAX);
    const fw_app_desc_t *items[FW_APP_MAX];
    size_t cnt = 0;
    for (size_t i = 0; i < n; i++) {
        if (strcmp(apps[i]->name, FW_APP_HOME_NAME) == 0) continue;
        items[cnt++] = apps[i];
    }

    size_t pages = (cnt + HOME_PER_PAGE - 1) / HOME_PER_PAGE;
    if (pages == 0) pages = 1;

    lv_obj_t *tv = lv_tileview_create(s_root);
    lv_obj_set_size(tv, lv_display_get_horizontal_resolution(lv_display_get_default()), lv_display_get_vertical_resolution(lv_display_get_default()) - FW_STATUSBAR_H);
    lv_obj_align(tv, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(tv, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(tv, LV_SCROLLBAR_MODE_OFF);

    s_native_count = cnt;
    s_native_pages = s_page_cnt = pages;
    s_page_cur = 0;
    s_tileview = tv;
    for (size_t p = 0; p < pages; p++) {
        make_tile(p);
        lv_obj_t *grid = make_grid(p);
        for (size_t k = 0; k < HOME_PER_PAGE; k++) {
            size_t idx = p * HOME_PER_PAGE + k;
            add_cell(grid, idx < cnt ? items[idx] : NULL, NULL);
        }
    }
    rebuild_dots();

    lv_obj_add_event_cb(tv, tile_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(tv, tile_scroll_begin, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(tv, tile_scroll_end, LV_EVENT_SCROLL_END, NULL);
    lv_obj_add_event_cb(s_root, home_screen_event, LV_EVENT_SCREEN_LOADED, NULL);
    lv_obj_add_event_cb(s_root, home_screen_event, LV_EVENT_SCREEN_UNLOAD_START, NULL);
    update_viewport();

    lvgl_port_unlock();

    ESP_LOGI(TAG, "created (%u apps, %u page(s))", (unsigned)cnt, (unsigned)pages);
    return s_root;
}

static void home_on_pause(void *ctx)
{
    (void)ctx;
    if (!s_foreground) return;
    s_foreground = false;
    ++s_generation;
    svc_event_bus_unsubscribe(SVC_EVENT_SD_MOUNTED, storage_changed);
    svc_event_bus_unsubscribe(SVC_EVENT_SD_UNMOUNTED, storage_changed);
    if (s_apply) {
        lv_timer_delete(s_apply);
        s_apply = NULL;
    }
    free_job(s_pending_packages);
    s_pending_packages = NULL;
    if (s_build_timer) {
        lv_timer_delete(s_build_timer);
        s_build_timer = NULL;
    }
    finish_scroll();
    for (size_t i = 0; i < s_native_pages; ++i) drop_cache(i);
    clear_packages();
    s_build_page = 0;
}

static void home_on_resume(void *ctx)
{
    (void)ctx;
    if (s_foreground) return;
    s_foreground = true;
    s_card_removed = s_packages_stale = false;
    if (svc_event_bus_subscribe(SVC_EVENT_SD_MOUNTED, storage_changed, NULL) != ESP_OK)
        ESP_LOGW(TAG, "cannot subscribe to card mount");
    if (svc_event_bus_subscribe(SVC_EVENT_SD_UNMOUNTED, storage_changed, NULL) != ESP_OK)
        ESP_LOGW(TAG, "cannot subscribe to card unmount");
    start_job(NULL);
    if (!s_build_timer && s_build_page < s_page_cnt) {
        s_build_timer = lv_timer_create(build_page_cache, 100, NULL);
    }
}

static void home_screen_event(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_SCREEN_UNLOAD_START) home_on_pause(NULL);
    else if (fw_app_mgr_is_foreground(FW_APP_HOME_NAME)) home_on_resume(NULL);
}

static void home_on_destroy(void *ctx)
{
    lvgl_port_lock(0);
    home_on_pause(ctx);
    if (s_root != NULL) {
        lv_obj_delete(s_root);
        s_root = NULL;
    }
    s_dot_bar = NULL;
    for (size_t i = 0; i < HOME_PAGE_MAX; i++) {
        s_grid[i] = NULL;
        s_tiles[i] = NULL;
        s_dots[i] = NULL;
    }
    s_page_cnt = 0;
    s_tileview = NULL;
    s_scrolling = false;
    s_page_cur = 0;
    lvgl_port_unlock();
}

const fw_app_desc_t app_home_desc = {
    .name = "Home",
    .title = "桌面",
    .icon = NULL,
    .on_create = home_on_create,
    .on_start = home_on_resume,
    .on_pause = home_on_pause,
    .on_resume = home_on_resume,
    .on_destroy = home_on_destroy,
};
