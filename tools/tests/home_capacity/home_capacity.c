#include "app_home.h"
#include "fw_common.h"
#include "szapp.h"
#include "svc_event_bus.h"
#include "fw_icons.h"
#include "src/draw/lv_draw_buf_private.h"
#include "src/misc/lv_timer_private.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "line %d: %s (page=%u cell=%u)\n", __LINE__, #test, page, cell); \
    exit(EXIT_FAILURE); \
} } while (0)

static unsigned page, cell;
static lv_indev_data_t pointer;
static uint32_t ticks;
enum { WIDTH = 320, HEIGHT = 240 };
static uint16_t framebuffer[HEIGHT][WIDTH];
static unsigned flushed;
static unsigned frame_pixels, peak_pixels;
static fw_app_desc_t apps[32];
static char names[32][12], titles[32][12];
static unsigned lock_depth, scans, launches, installed;
static char launched[SZAPP_ID_MAX + 1];
static bool deleted_first, fail_launch, running_worker;
static lv_obj_t *package_screen;
static struct { void (*fn)(void *); void *arg; } jobs[4];
static unsigned njobs;
static svc_event_handler_t card_handlers[2];

static unsigned card_event_index(svc_event_id_t id)
{
    CHECK(id == SVC_EVENT_SD_MOUNTED || id == SVC_EVENT_SD_UNMOUNTED);
    return id == SVC_EVENT_SD_UNMOUNTED;
}

esp_err_t svc_event_bus_subscribe(svc_event_id_t id, svc_event_handler_t cb, void *user)
{
    unsigned i = card_event_index(id);
    CHECK(!user && !card_handlers[i]);
    card_handlers[i] = cb;
    return ESP_OK;
}

esp_err_t svc_event_bus_unsubscribe(svc_event_id_t id, svc_event_handler_t cb)
{
    unsigned i = card_event_index(id);
    CHECK(card_handlers[i] == cb);
    card_handlers[i] = NULL;
    return ESP_OK;
}

static void card_event(svc_event_id_t id)
{
    svc_event_handler_t cb = card_handlers[card_event_index(id)];
    svc_event_t event = {.id = id};
    if (cb) cb(&event, NULL);
}
static const char *const ids[] = {"pantry","splitbill","flashcards","resistor","nonogram",
                                  "packing","habit","loanbook","mastermind","tournament"};
int lvgl_port_lock(unsigned timeout) { (void)timeout; ++lock_depth; return 1; }
void lvgl_port_unlock(void) { CHECK(lock_depth); --lock_depth; }
int xTaskCreate(void (*fn)(void *), const char *name, unsigned stack, void *arg,
                unsigned priority, void *handle)
{
    (void)name; (void)stack; (void)priority; (void)handle;
    CHECK(njobs < 4);
    jobs[njobs].fn = fn;
    jobs[njobs++].arg = arg;
    return 1;
}
void vTaskDelete(void *handle) { CHECK(!handle && running_worker); }
static void run_workers(void)
{
    while (njobs) {
        void (*fn)(void *) = jobs[0].fn;
        void *arg = jobs[0].arg;
        memmove(jobs, jobs + 1, --njobs * sizeof(jobs[0]));
        running_worker = true;
        fn(arg);
        running_worker = false;
        CHECK(!lock_depth);
    }
}
esp_err_t szapp_list_installed(szapp_launcher_entry_t *out, size_t cap, size_t *count)
{
    CHECK(!lock_depth && running_worker);
    ++scans;
    *count = installed;
    for (size_t i = 0; i < installed && i < cap; ++i) {
        size_t n = i + deleted_first;
        if (n < 10) strcpy(out[i].id, ids[n]);
        else snprintf(out[i].id, sizeof(out[i].id), "user%03u", (unsigned)n);
        strcpy(out[i].name, "同名应用");
    }
    if (!installed) return ESP_ERR_NOT_FOUND;
    return installed > cap ? ESP_ERR_INVALID_SIZE : ESP_OK;
}
esp_err_t szapp_launch(const char *id)
{
    CHECK(!lock_depth && running_worker);
    strcpy(launched, id);
    ++launches;
    if (fail_launch) return ESP_FAIL;
    package_screen = lv_obj_create(NULL);
    lv_screen_load(package_screen);
    return ESP_OK;
}

/* 主机端保留真实控件、布局、事件和屏幕，只替换主题、字体及设备服务。 */
const lv_font_t *fw_asset_font_cn(void) { return LV_FONT_DEFAULT; }
lv_color_t fw_theme_color_accent(void) { return lv_color_hex(0x0080ff); }
lv_color_t fw_theme_color_divider(void) { return lv_color_hex(0x303030); }
lv_color_t fw_theme_color_text_primary(void) { return lv_color_white(); }
lv_color_t fw_theme_color_bg_primary(void) { return lv_color_black(); }
lv_color_t fw_theme_color_bg_card(void) { return lv_color_hex(0x202020); }
lv_color_t fw_theme_color_border(void) { return lv_color_hex(0x404040); }

const lv_font_t *fw_asset_font_20(void) { return LV_FONT_DEFAULT; }
const lv_font_t *fw_asset_font_cn_large(void) { return LV_FONT_DEFAULT; }
lv_color_t fw_theme_color_text_secondary(void) { return lv_color_white(); }
lv_color_t fw_theme_color_text_disabled(void) { return lv_color_black(); }
lv_color_t fw_theme_color_bg_secondary(void) { return lv_color_black(); }

static uint32_t now(void) { return ticks; }
static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    unsigned width = lv_area_get_width(area);
    unsigned stride = lv_draw_buf_width_to_stride(width, LV_COLOR_FORMAT_RGB565);
    for (int y = area->y1; y <= area->y2; ++y) {
        memcpy(&framebuffer[y][area->x1], pixels, width * 2);
        pixels += stride;
    }
    unsigned pixels_sent = width * lv_area_get_height(area);
    flushed += pixels_sent;
    frame_pixels += pixels_sent;
    if (lv_display_flush_is_last(display)) {
        if (frame_pixels > peak_pixels) peak_pixels = frame_pixels;
        frame_pixels = 0;
    }
    lv_display_flush_ready(display);
}

static void advance(unsigned ms)
{
    for (unsigned i = 0; i < ms; i += 10) {
        run_workers();
        ticks += 10;
        lv_timer_handler();
    }
}

static void read_pointer(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    *data = pointer;
}

static void tap(lv_indev_t *indev, lv_obj_t *obj)
{
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    pointer.point.x = (a.x1 + a.x2) / 2;
    pointer.point.y = (a.y1 + a.y2) / 2;
    CHECK(pointer.point.x >= 0 && pointer.point.x < 320);
    CHECK(pointer.point.y >= FW_STATUSBAR_H && pointer.point.y < 240);
    pointer.state = LV_INDEV_STATE_PRESSED;
    lv_indev_read(indev);
    advance(30);
    pointer.state = LV_INDEV_STATE_RELEASED;
    lv_indev_read(indev);
    advance(40);
}

static void *create_app(void) { return lv_obj_create(NULL); }

static const uint16_t icon_pixels[] = {0xf800, 0x07e0, 0x001f, 0xffff};
const lv_image_dsc_t icon_home_scripts = {
    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
               .w = 2, .h = 2, .stride = 4},
    .data_size = sizeof(icon_pixels), .data = (const uint8_t *)icon_pixels,
};
static const lv_image_dsc_t test_icon = {
    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
               .w = 2, .h = 2, .stride = 4},
    .data_size = sizeof(icon_pixels), .data = (const uint8_t *)icon_pixels,
};

static lv_timer_t *probe_timer;
static unsigned probe_ticks, probe_creates, probe_destroys;
static bool fail_create;

static void probe_tick(lv_timer_t *t)
{
    (void)t;
    CHECK(fw_app_mgr_is_foreground("Probe"));
    probe_ticks++;
}

static void *probe_create(void)
{
    CHECK(strcmp(fw_app_mgr_get_args(), "saved") == 0);
    if (fail_create) return NULL;
    probe_creates++;
    return create_app();
}

static void probe_show(void *ctx)
{
    CHECK(ctx && !probe_timer && fw_app_mgr_is_foreground("Probe"));
    probe_timer = lv_timer_create(probe_tick, 10, NULL);
    CHECK(probe_timer);
}

static void probe_pause(void *ctx)
{
    CHECK(ctx && probe_timer);
    lv_timer_delete(probe_timer);
    probe_timer = NULL;
}

static void probe_destroy(void *ctx)
{
    CHECK(!probe_timer && ctx != lv_screen_active());
    CHECK(ctx != lv_display_get_screen_prev(lv_display_get_default()));
    CHECK(ctx != lv_display_get_screen_loading(lv_display_get_default()));
    probe_destroys++;
    lv_obj_delete(ctx);
}

static void check_foreground_policy(void)
{
    static const fw_app_desc_t probe = {
        .name = "Probe", .on_create = probe_create, .on_start = probe_show,
        .on_resume = probe_show, .on_pause = probe_pause, .on_destroy = probe_destroy,
        .release_on_pause = true
    };
    CHECK(fw_app_mgr_register(&probe) == ESP_OK);
    CHECK(fw_app_mgr_launch_with_args("Probe", "saved") == ESP_OK);
    advance(50);
    CHECK(probe_ticks > 0);
    CHECK(fw_app_mgr_launch_with_args(names[0], "worker") == ESP_OK);
    lv_obj_t *worker = lv_screen_active();
    unsigned stopped = probe_ticks;
    advance(100);
    CHECK(probe_ticks == stopped && probe_destroys == 1);
    fail_create = true;
    CHECK(fw_app_mgr_back() != ESP_OK);
    CHECK(lv_screen_active() == worker && fw_app_mgr_is_foreground(names[0]));
    CHECK(!strcmp(fw_app_mgr_get_args(), "worker"));
    fail_create = false;
    CHECK(fw_app_mgr_back() == ESP_OK);
    CHECK(probe_creates == 2 && !fw_app_mgr_is_foreground(names[0]));
    advance(50);
    CHECK(probe_ticks > stopped);
    CHECK(fw_app_mgr_rebuild_all() == ESP_OK);
    CHECK(probe_creates == 3 && probe_destroys == 2 && probe_timer);
    CHECK(fw_app_mgr_launch(names[0]) == ESP_OK);
    CHECK(lv_screen_active() == worker && probe_destroys == 3);
    CHECK(fw_app_mgr_back_to_home() == ESP_OK);
    CHECK(fw_app_mgr_is_foreground(FW_APP_HOME_NAME));
    CHECK(fw_app_mgr_back() == ESP_OK && fw_app_mgr_is_foreground(FW_APP_HOME_NAME));
}

static unsigned loads, unloads, timer_count_at_build, built, completed;

static void screen_event(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_SCREEN_LOADED) ++loads;
    if (lv_event_get_code(e) == LV_EVENT_SCREEN_UNLOADED) ++unloads;
}

static unsigned count_timers(void)
{
    unsigned n = 0;
    for (lv_timer_t *t = lv_timer_get_next(NULL); t; t = lv_timer_get_next(t)) n++;
    return n;
}

static void build_item(size_t i, void *user)
{
    (void)user;
    CHECK(i == built);
    timer_count_at_build = count_timers();
    built++;
}

static void build_done(void *user)
{
    (void)user;
    completed++;
}

static void check_navigation(void)
{
    CHECK(fw_app_mgr_launch("Home") == ESP_OK);
    advance(1000);
    lv_obj_t *home = lv_screen_active();
    lv_display_t *d = lv_obj_get_display(home);
    lv_display_add_event_cb(d, screen_event, LV_EVENT_SCREEN_LOADED, NULL);
    lv_display_add_event_cb(d, screen_event, LV_EVENT_SCREEN_UNLOADED, NULL);
    flushed = 0;
    CHECK(fw_app_mgr_launch_uri("szpi://App01?key=a") == ESP_OK);
    lv_obj_t *app = lv_screen_active();
    CHECK(app != home && !strcmp(fw_app_mgr_get_args(), "key=a"));
    CHECK(loads == 1 && unloads == 1 && !lv_display_get_screen_prev(d) && !flushed);
    advance(100);
    CHECK(flushed == WIDTH * HEIGHT);
    flushed = 0;
    CHECK(fw_app_mgr_launch("App01") == ESP_OK);
    CHECK(!strcmp(fw_app_mgr_get_args(), "key=a") && loads == 1);
    advance(150);
    CHECK(!flushed);
    CHECK(fw_app_mgr_back() == ESP_OK && lv_screen_active() == home);
    CHECK(fw_app_mgr_launch("App01") == ESP_OK && lv_screen_active() == app);
    CHECK(fw_app_mgr_launch("Home") == ESP_OK && lv_screen_active() == home);
    CHECK(fw_app_mgr_back_to_home() == ESP_OK && loads == 4 && unloads == 4);

    check_foreground_policy();  /* 释放型页面、返回建页失败、热屏、换主题 */
    home = lv_screen_active();
    fail_create = true;
    CHECK(fw_app_mgr_launch_with_args("Probe", "saved") == ESP_FAIL);
    CHECK(fw_app_mgr_is_foreground("Home") && lv_screen_active() == home);
    CHECK(!strcmp(fw_app_mgr_get_args(), ""));
    fail_create = false;
    CHECK(fw_app_mgr_launch_with_args("Probe", "saved") == ESP_OK);
    advance(200);
    flushed = 0;
    CHECK(fw_app_mgr_rebuild_all() == ESP_OK);
    CHECK(!flushed && !lv_display_get_screen_prev(d));
    advance(100);
    CHECK(flushed == WIDTH * HEIGHT);
    fail_create = true;
    CHECK(fw_app_mgr_rebuild_all() != ESP_OK);
    CHECK(fw_app_mgr_is_foreground("Home") && !strcmp(fw_app_mgr_get_args(), ""));
    CHECK(lv_screen_active() == home);
    CHECK(!lv_display_get_screen_prev(d));
    fail_create = false;
    advance(1000);

    fw_ui_stage_t *stage = fw_ui_stage_create();
    CHECK(stage);
    unsigned timers = count_timers();
    CHECK(fw_ui_stage_start(stage, 2, 4, build_item, build_done, NULL) == ESP_OK);
    CHECK(timer_count_at_build == timers && built == 2 && completed == 1);
    built = 0;
    CHECK(fw_ui_stage_start(stage, 6, 2, build_item, build_done, NULL) == ESP_OK);
    CHECK(timer_count_at_build == timers + 1 && built == 2);
    fw_ui_stage_stop(stage);
    advance(100);
    CHECK(built == 2 && completed == 1);
    built = 0;
    CHECK(fw_ui_stage_start(stage, 5, 2, build_item, build_done, NULL) == ESP_OK);
    advance(100);
    CHECK(built == 5 && completed == 2 && count_timers() == timers);
    fw_ui_stage_destroy(stage);
}

static void register_apps(unsigned visible)
{
    CHECK(fw_app_mgr_init() == ESP_OK);
    CHECK(fw_app_mgr_register(&app_home_desc) == ESP_OK);
    for (unsigned i = 0; i <= visible; i++) {
        snprintf(names[i], sizeof(names[i]), "App%02u", i + 1);
        snprintf(titles[i], sizeof(titles[i]), "Item%02u", i + 1);
        apps[i] = (fw_app_desc_t){.name = names[i], .title = titles[i], .icon = &test_icon,
                                  .on_create = create_app};
        if (i < visible) CHECK(fw_app_mgr_register(&apps[i]) == ESP_OK);
    }
    if (visible == 31) {
        CHECK(fw_app_mgr_register(&apps[31]) == ESP_ERR_NO_MEM);
        CHECK(fw_app_mgr_launch(names[31]) == ESP_ERR_NOT_FOUND);
    }
    const fw_app_desc_t *listed[33] = {0};
    CHECK(fw_app_mgr_count() == visible + 1);
    CHECK(fw_app_mgr_list(listed, 33) == visible + 1);
    CHECK(listed[0] == &app_home_desc && listed[visible + 1] == NULL);
    for (unsigned i = 0; i < visible; i++) CHECK(listed[i + 1] == &apps[i]);
}

static void navigate(lv_indev_t *indev, unsigned visible)
{
    CHECK(fw_app_mgr_launch(FW_APP_HOME_NAME) == ESP_OK);
    lv_obj_t *home = lv_screen_active();
    lv_obj_t *tiles = lv_obj_get_child_by_type(home, 0, &lv_tileview_class);
    lv_obj_t *dots = lv_obj_get_child(home, -1);
    CHECK(tiles && lv_obj_get_child_count(tiles) == 4);
    CHECK(dots && lv_obj_get_child_count(dots) == 4);
    advance(600);
    for (page = 0; page < 4; page++) {
        lv_tileview_set_tile_by_index(tiles, page, 0, LV_ANIM_ON);
        advance(500);
        lv_obj_t *tile = lv_obj_get_child(tiles, page);
        CHECK(lv_tileview_get_tile_active(tiles) == tile);
        CHECK(lv_obj_get_scroll_x(tiles) == (int32_t)page * lv_obj_get_content_width(tiles));
        for (unsigned i = 0; i < 4; i++) {
            lv_color_t actual = lv_obj_get_style_bg_color(lv_obj_get_child(dots, i), 0);
            CHECK(lv_color_eq(actual, i == page ? fw_theme_color_accent() : fw_theme_color_divider()));
        }
        lv_obj_t *grid = lv_obj_get_child(tile, 0);
        CHECK(grid && lv_obj_get_child_count(grid) == 8);
        for (cell = 0; cell < 8; cell++) {
            unsigned index = 8 * page + cell;
            lv_obj_t *slot = lv_obj_get_child(grid, cell);
            if (index < visible) {
                CHECK(lv_obj_check_type(slot, &lv_button_class));
                lv_obj_t *label = lv_obj_get_child_by_type(slot, 0, &lv_label_class);
                CHECK(label && strcmp(lv_label_get_text(label), titles[index]) == 0);
                tap(indev, slot);
                CHECK(fw_app_mgr_is_foreground(names[index]) && lv_screen_active() != home);
                CHECK(fw_app_mgr_back() == ESP_OK);
                advance(40);
            } else {
                CHECK(!lv_obj_is_clickable(slot));
                tap(indev, slot);
            }
            CHECK(fw_app_mgr_is_foreground(FW_APP_HOME_NAME) && lv_screen_active() == home);
            CHECK(lv_tileview_get_tile_active(tiles) == tile);
        }
    }
}

#if SZPI_DISPLAY_CHECK
static lv_draw_buf_malloc_cb_t original_malloc;
static unsigned failed_snapshots;
static bool fail_one;

static void *fail_snapshot(size_t size, lv_color_format_t cf)
{
    if (size >= 100000 && cf == LV_COLOR_FORMAT_RGB565 && (!fail_one || !failed_snapshots)) {
        failed_snapshots++;
        return NULL;
    }
    return original_malloc(size, cf);
}
#endif

static void gesture_sample(lv_indev_t *indev, int x, int y, bool down)
{
    pointer.point = (lv_point_t){x, y};
    pointer.state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    lv_indev_read(indev);
    advance(40);
    lv_refr_now(NULL);
}

#if SZPI_DISPLAY_CHECK
static void check_drag(lv_indev_t *indev)
{
    static const int x[] = {280, 250, 210, 165, 110, 65, 32, 32};
    enum { STEPS = sizeof(x) / sizeof(x[0]) };
    static uint16_t reference[STEPS][HEIGHT][WIDTH];
    int offsets[STEPS];
    unsigned costs[4] = {0}, peaks[4] = {0};
    /* 像素对照固定刷新周期；调度周期的切换由 check_timing 单独验证。 */
    lv_timer_set_period(lv_display_get_refr_timer(lv_display_get_default()), 20);
    lv_draw_buf_handlers_t *handlers = lv_draw_buf_get_handlers();
    original_malloc = handlers->buf_malloc_cb;
    CHECK(fw_app_mgr_launch(FW_APP_HOME_NAME) == ESP_OK);
    lv_obj_t *home = lv_screen_active();
    lv_obj_t *tv = lv_obj_get_child_by_type(home, 0, &lv_tileview_class);

    for (int mode = 0; mode < 4; mode++) {
        app_home_bench_fast(mode != 1);
        failed_snapshots = 0;
        fail_one = mode == 3;
        if (mode == 0 || fail_one) handlers->buf_malloc_cb = fail_snapshot;
        advance(700);
        handlers->buf_malloc_cb = original_malloc;
        lv_obj_t *tile = lv_obj_get_child(tv, 0);
        lv_obj_t *grid = lv_obj_get_child(tile, 0);
        lv_obj_t *image = lv_obj_get_child_by_type(tile, 0, &lv_image_class);
        if (mode == 0) CHECK(failed_snapshots == 4 && !image);
        else if (fail_one) {
            CHECK(failed_snapshots == 1 && !image);
            CHECK(lv_obj_get_child_by_type(lv_obj_get_child(tv, 1), 0, &lv_image_class));
        } else CHECK(image != NULL);
        if (image) {
            lv_area_t g, im;
            lv_obj_get_coords(grid, &g);
            lv_obj_get_coords(image, &im);
            CHECK(lv_area_is_equal(&g, &im));
            const lv_draw_buf_t *buf = lv_image_get_src(image);
            CHECK(buf->header.cf == LV_COLOR_FORMAT_RGB565 && buf->header.stride >= buf->header.w * 2);
        }
        /* 留白起手也必须能翻页。每一步都对比整个屏，包括两页交界与页码点。 */
        for (int i = 0; i < STEPS; ++i) {
            flushed = 0;
            peak_pixels = 0;
            gesture_sample(indev, x[i], FW_STATUSBAR_H + 3, i < STEPS - 1);
            if (i > 0 && i < STEPS - 1) {
                costs[mode] += flushed;
                if (peak_pixels > peaks[mode]) peaks[mode] = peak_pixels;
            }
            int offset = lv_obj_get_scroll_x(tv);
            if (mode == 0) {
                offsets[i] = offset;
                memcpy(reference[i], framebuffer, sizeof(framebuffer));
            } else {
                CHECK(offsets[i] == offset);
                CHECK(memcmp(reference[i], framebuffer, sizeof(framebuffer)) == 0);
            }
            if (i == 3) {
                CHECK(offset > 0 && offset < WIDTH);
                if (image) CHECK(!lv_obj_is_hidden(image) && !lv_obj_is_clickable(image));
                lv_obj_t *button = lv_obj_get_child(grid, 2);
                lv_area_t area;
                lv_obj_get_coords(button, &area);
                lv_point_t point = {(area.x1 + area.x2) / 2, (area.y1 + area.y2) / 2};
                CHECK(lv_indev_search_obj(home, &point) == button);
            }
        }
        advance(300);
        CHECK(lv_tileview_get_tile_active(tv) == lv_obj_get_child(tv, 1));
        grid = lv_obj_get_child(lv_obj_get_child(tv, 1), 0);
        tap(indev, lv_obj_get_child(grid, 2));
        CHECK(fw_app_mgr_is_foreground(names[10]));
        CHECK(fw_app_mgr_back() == ESP_OK && lv_screen_active() == home);
        lv_tileview_set_tile_by_index(tv, 0, 0, LV_ANIM_OFF);
    }
    CHECK(costs[2] > 0 && costs[2] < costs[1]);
    CHECK(peaks[2] < peaks[1]);
    advance(700);
    int32_t clipped = lv_obj_get_height(tv);
    gesture_sample(indev, 270, 110, true);
    gesture_sample(indev, 140, 110, true);
    CHECK(lv_obj_get_scroll_x(tv) > 0);
    app_home_bench_fast(false);
    lv_obj_update_layout(tv);
    CHECK(lv_obj_get_height(tv) == clipped);
    gesture_sample(indev, 48, 110, false);
    advance(300);
    CHECK(lv_obj_get_height(tv) == HEIGHT - FW_STATUSBAR_H);
    CHECK(lv_tileview_get_tile_active(tv) == lv_obj_get_child(tv, 1));
    CHECK(fw_app_mgr_is_foreground(FW_APP_HOME_NAME));
    printf("RGB565 drag: baseline %u, candidate %u flushed pixels; peak frame %u -> %u\n",
           costs[1], costs[2], peaks[1], peaks[2]);
}
#endif

static unsigned wakeups, refreshes, snap_duration;

static void wake_cb(void *arg)
{
    (void)arg;
    wakeups++;
}

static void refresh_cb(lv_event_t *e)
{
    (void)e;
    refreshes++;
}

static void observe_snap(lv_event_t *e)
{
    lv_anim_t *anim = lv_event_get_param(e);
    if (anim) snap_duration = (unsigned)anim->duration;
}

static void check_idle(lv_timer_t *timer, unsigned period)
{
    advance(1000);  /* 等快照和最后一帧完成 */
    CHECK(timer->period == period && lv_timer_get_paused(timer));
    wakeups = refreshes = 0;
    advance(2000);
    CHECK(!wakeups && !refreshes && lv_timer_get_paused(timer));
}

static void check_timing(lv_indev_t *indev)
{
    CHECK(fw_app_mgr_launch(FW_APP_HOME_NAME) == ESP_OK);
    lv_obj_t *tv = lv_obj_get_child_by_type(lv_screen_active(), 0, &lv_tileview_class);
    lv_display_t *display = lv_obj_get_display(tv);
    lv_timer_t *timer = lv_display_get_refr_timer(display);
    lv_timer_set_period(timer, 43);
    lv_timer_handler_set_resume_cb(wake_cb, NULL);
    lv_display_add_event_cb(display, refresh_cb, LV_EVENT_REFR_START, NULL);
    lv_obj_add_event_cb(tv, observe_snap, LV_EVENT_SCROLL_BEGIN, NULL);
    check_idle(timer, 43);
    CHECK(lv_obj_get_height(tv) < HEIGHT - FW_STATUSBAR_H);

    int drag_offset = 0;
    unsigned durations[] = {95,
#if SZPI_DISPLAY_CHECK
                            65, 95,
#endif
    };
    for (unsigned i = 0; i < sizeof(durations) / sizeof(*durations); ++i) {
        lv_tileview_set_tile_by_index(tv, 0, 0, LV_ANIM_OFF);
        advance(100);
#if SZPI_DISPLAY_CHECK
        if (i) app_home_bench_snap_ms(durations[i]);
#endif
        gesture_sample(indev, 270, 110, true);
        CHECK(timer->period == 43);
        gesture_sample(indev, 90, 110, true);
        CHECK(timer->period == 20);
        if (i == 0) drag_offset = lv_obj_get_scroll_x(tv);
        CHECK(drag_offset > 0 && drag_offset == lv_obj_get_scroll_x(tv));
#if SZPI_DISPLAY_CHECK
        app_home_bench_snap_ms(durations[i] == 95 ? 65 : 95);
#endif
        snap_duration = 0;
        gesture_sample(indev, 90, 110, false);
        CHECK(snap_duration == durations[i] && timer->period == 20);
        check_idle(timer, 43);
        CHECK(lv_tileview_get_tile_active(tv) == lv_obj_get_child(tv, 1));
    }

    /* 动画尚未执行首帧时取消；以及滑动中切走之后的迟到事件。 */
    lv_tileview_set_tile_by_index(tv, 0, 0, LV_ANIM_ON);
    lv_obj_stop_scroll_anim(tv);
    check_idle(timer, 43);
    gesture_sample(indev, 270, 110, true);
    gesture_sample(indev, 100, 110, true);
    CHECK(timer->period == 20);
    CHECK(fw_app_mgr_launch(names[0]) == ESP_OK && timer->period == 43);
    gesture_sample(indev, 100, 110, false);
    check_idle(timer, 43);
    CHECK(fw_app_mgr_back() == ESP_OK);
    check_idle(timer, 43);

#if SZPI_DISPLAY_CHECK
    app_home_bench_fast(false);
    lv_tileview_set_tile_by_index(tv, 0, 0, LV_ANIM_OFF);
    gesture_sample(indev, 270, 110, true);
    gesture_sample(indev, 90, 110, true);
    CHECK(timer->period == 43 && lv_obj_get_height(tv) == HEIGHT - FW_STATUSBAR_H);
    gesture_sample(indev, 90, 110, false);
    check_idle(timer, 43);
#endif
    lv_timer_handler_set_resume_cb(NULL, NULL);
}

/* 与板端 probe 同一路径：按 ID 查位置 -> 切页 -> 坐标命中 -> 指针按下、抬起。 */
static void tap_package(lv_indev_t *indev, lv_obj_t *tv, const char *id)
{
    size_t p, k;
    CHECK(app_home_package_position(id, &p, &k));
    lv_tileview_set_tile_by_index(tv, p, 0, LV_ANIM_OFF);
    advance(60);
    lv_obj_t *tile = lv_obj_get_child(tv, p);
    lv_obj_t *grid = lv_obj_get_child(tile, 0);
    lv_obj_t *button = lv_obj_get_child(grid, k);
    CHECK(button && lv_obj_check_type(button, &lv_button_class));
    lv_obj_t *icon = lv_obj_get_child_by_type(button, 0, &lv_image_class);
    CHECK(icon && lv_image_get_src(icon) == &icon_home_scripts);
    lv_obj_update_layout(tv);
    lv_area_t area;
    lv_obj_get_coords(button, &area);
    lv_point_t center = {(area.x1 + area.x2)/2, (area.y1 + area.y2)/2};
    CHECK(lv_indev_search_obj(lv_screen_active(), &center) == button);
    unsigned before = launches;
    tap(indev, button);
    if (launches != before + 1 || strcmp(launched, id))
        fprintf(stderr, "tile=%zu cell=%zu expected=%s last=%s calls=%u->%u scroll=%ld\n",
                p, k, id, launched, before, launches, (long)lv_obj_get_scroll_x(tv));
    CHECK(launches == before + 1 && !strcmp(launched, id));
}

static void check_packages(lv_indev_t *indev)
{
    installed = 10;
    CHECK(fw_app_mgr_launch(FW_APP_HOME_NAME) == ESP_OK);
    lv_obj_t *home = lv_screen_active();
    lv_obj_t *tv = lv_obj_get_child_by_type(home, 0, &lv_tileview_class);
    size_t p, k;
    CHECK(!scans && lv_obj_get_child_count(tv) == 4);
    advance(100);
    CHECK(scans == 1 && lv_obj_get_child_count(tv) == 6);
    for (unsigned i = 0; i < 10; ++i) {
        tap_package(indev, tv, ids[i]);
        CHECK(package_screen && lv_screen_active() == package_screen);
        CHECK(!app_home_package_position(ids[i], &p, &k) && lv_obj_get_child_count(tv) == 4);
        lv_screen_load(home);
        lv_obj_delete(package_screen);
        package_screen = NULL;
        advance(120);
        CHECK(app_home_package_position(ids[i], &p, &k));
        CHECK(lv_tileview_get_tile_active(tv) == lv_obj_get_child(tv, p));
    }
    installed = 80;
    CHECK(fw_app_mgr_launch(names[0]) == ESP_OK && fw_app_mgr_back() == ESP_OK);
    advance(100);
    CHECK(lv_obj_get_child_count(tv) == 12);
    CHECK(!app_home_package_position("user064", &p, &k));
    fail_launch = true;
    tap_package(indev, tv, "user063");
    CHECK(lv_screen_active() == home);
    unsigned live = 0;
    for (int i = 4; i < 12; ++i)
        if (lv_obj_get_child_count(lv_obj_get_child(tv, i))) ++live;
    CHECK(live <= 3);
    fail_launch = false;
    tap_package(indev, tv, "user063");
    deleted_first = true;
    installed = 9;
    lv_screen_load(home);
    lv_obj_delete(package_screen);
    advance(120);
    CHECK(!app_home_package_position("pantry", &p, &k));
    CHECK(app_home_package_position("flashcards", &p, &k));
    /* 在软件页拔卡。原生页保留，旧发布结果和启动按钮立即失效。 */
    lv_tileview_set_tile_by_index(tv, p, 0, LV_ANIM_OFF);
    advance(60);
    installed = 0;
    unsigned scans_before = scans;
    card_event(SVC_EVENT_SD_UNMOUNTED);
    advance(100);
    CHECK(scans == scans_before);
    CHECK(!app_home_package_position("flashcards", &p, &k));
    CHECK(lv_obj_get_child_count(tv) == 4);
    CHECK(lv_tileview_get_tile_active(tv) == lv_obj_get_child(tv, 3));
    /* 扫描任务还没执行，卡已再次更换。只发布最新一张卡的列表。 */
    card_event(SVC_EVENT_SD_MOUNTED);
    CHECK(njobs == 1);
    card_event(SVC_EVENT_SD_UNMOUNTED);
    installed = 9;
    card_event(SVC_EVENT_SD_MOUNTED);
    advance(100);
    CHECK(scans == scans_before + 1);
    CHECK(app_home_package_position("flashcards", &p, &k));
    CHECK(fw_app_mgr_launch(names[0]) == ESP_OK && fw_app_mgr_back() == ESP_OK);
    /* 扫描任务尚未执行就离开再返回，过期任务不能发布旧列表。 */
    CHECK(fw_app_mgr_launch(names[0]) == ESP_OK && fw_app_mgr_back() == ESP_OK);
    installed = 0;
    advance(200);
    CHECK(!app_home_package_position("flashcards", &p, &k));
    CHECK(lv_obj_get_child_count(tv) == 4);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    bool drag = !strcmp(argv[1], "drag");
    bool timing = !strcmp(argv[1], "timing");
    bool navigation = !strcmp(argv[1], "navigation");
    bool packages = !strcmp(argv[1], "packages");
    unsigned visible = packages ? 31 : drag || timing || navigation ? 25 : (unsigned)atoi(argv[1]);
    CHECK(visible == 25 || visible == 31);
    lv_init();
    lv_tick_set_cb(now);
    lv_display_t *display = lv_display_create(320, 240);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    static uint32_t buffer[320 * 24];
    lv_display_set_buffers(display, buffer, NULL, sizeof(buffer), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    lv_obj_set_clickable(lv_layer_top(), false);
    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_mode(indev, LV_INDEV_MODE_EVENT);
    lv_indev_set_read_cb(indev, read_pointer);
    CHECK(fw_window_init() == ESP_OK);
    register_apps(visible);
    if (packages) check_packages(indev);
    else if (navigation) check_navigation();
    else if (timing) check_timing(indev);
#if SZPI_DISPLAY_CHECK
    else if (drag) check_drag(indev);
#endif
    else {
        navigate(indev, visible);
        if (visible == 25) check_foreground_policy();
    }
    if (!drag && !timing && !navigation && !packages) printf("PASS %u visible apps, 4 pages, %u inert slots\n", visible, 32 - visible);
    lv_deinit();
    return 0;
}
