#include "host.h"
#include "fw_common.h"
#include "fw_gesture.h"
#include "fw_fonts.h"
#include "app_settings.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static lv_display_t *display;
static lv_indev_t *physical;
static lv_indev_read_cb_t original_read;
static lv_obj_t *home, *app, *button;
static void (*scanner)(void *);
static jmp_buf finished;
static uint32_t ticks = 100;
static unsigned clicks, shorts, lost, presses, backs, homes, reads, wakeups, tasks, locks, busy;
static bool script_screen, sleeping, muted, fail_commit, light;
static uint8_t brightness = 60, volume = 30;
static unsigned brightness_writes, volume_writes, commits;
static periph_button_cb_t key_handler;
static struct step { int x, y; bool blocked; void (*before)(void); } steps[1024];
static unsigned count, index_;
static struct setting { char key[16]; uint8_t value; } durable[8], pending[8];
static unsigned nsettings, npending;
static uint32_t tick(void) { return ticks; }
int64_t esp_timer_get_time(void) { return (int64_t)ticks * 1000; }
const char *esp_err_to_name(esp_err_t error) { (void)error; return "host error"; }
int lvgl_port_lock(unsigned timeout) { CHECK(!busy); if (timeout && steps[index_].blocked) return 0; locks++; return 1; }
void lvgl_port_unlock(void) { CHECK(locks); locks--; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &busy; }
int xSemaphoreTake(SemaphoreHandle_t mutex, unsigned timeout) { CHECK(mutex && !busy && timeout); busy++; return pdTRUE; }
void xSemaphoreGive(SemaphoreHandle_t mutex) { CHECK(mutex && busy == 1); busy--; }
void vSemaphoreDelete(SemaphoreHandle_t mutex) { CHECK(mutex && !busy); }
int lvgl_port_task_wake(unsigned event, void *param) { CHECK(event == LVGL_PORT_EVENT_USER && !param); wakeups++; return ESP_OK; }
int xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, unsigned stack, void *arg,
                            unsigned priority, TaskHandle_t *handle, int core)
{
    (void)name; (void)stack; (void)arg; (void)priority; (void)core;
    scanner = fn; *handle = &ticks; tasks++; return pdPASS;
}
lv_display_t *periph_lcd_get_disp(void) { return display; }
esp_err_t drv_ft6336_get_touch_handle(esp_lcd_touch_handle_t *out) { *out = &ticks; return ESP_OK; }
esp_err_t esp_lcd_touch_read_data(esp_lcd_touch_handle_t handle)
{
    (void)handle;
    if (steps[index_].before) steps[index_].before();
    return steps[index_].x == -2 ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_lcd_touch_get_data(esp_lcd_touch_handle_t handle, esp_lcd_touch_point_data_t *point, uint8_t *n, int max)
{
    (void)handle; CHECK(max == 1);
    *n = steps[index_].x >= 0;
    point->x = *n ? (uint16_t)steps[index_].x : 0;
    point->y = *n ? (uint16_t)steps[index_].y : 0;
    return ESP_OK;
}
void vTaskDelay(unsigned delay)
{
    CHECK(delay == 1 && !busy && !locks);
    if (!steps[index_].blocked) lv_timer_handler();
    ticks += 10;
    if (++index_ == count) longjmp(finished, 1);
}
static void advance(unsigned ms) { for (unsigned i = 0; i < ms; i += 10) { ticks += 10; lv_timer_handler(); } }
static void sample(int x, int y) { CHECK(count < 1024); steps[count++] = (struct step){x, y, false, NULL}; }
static void stationary(int x, int y, unsigned n) { while (n--) sample(x, y); }
static void run(void)
{
    index_ = 0;
    if (!setjmp(finished)) scanner(NULL);
    memset(steps, 0, sizeof(steps));
    count = index_ = 0;
    advance(30);
}
static void tap(int x, int y) { sample(x, y); sample(-1, 0); run(); }
static void swipe(int x1, int y1, int x2, int y2)
{
    sample(x1, y1);
    for (int i = 1; i <= 6; ++i) sample(x1 + (x2 - x1) * i / 6, y1 + (y2 - y1) * i / 6);
    sample(-1, 0); run();
}
static void read_pointer(lv_indev_t *indev, lv_indev_data_t *data) { original_read(indev, data); reads++; }
static void events(lv_event_t *event)
{
    switch (lv_event_get_code(event)) {
    case LV_EVENT_PRESSED: presses++; break;
    case LV_EVENT_CLICKED: clicks++; break;
    case LV_EVENT_SHORT_CLICKED: shorts++; break;
    case LV_EVENT_PRESS_LOST: lost++; break;
    default: break;
    }
}
bool fw_script_owns_screen(void) { return script_screen; }
bool fw_app_mgr_is_home_screen(void) { return lv_screen_active() == home; }
esp_err_t fw_app_mgr_back(void) { backs++; return ESP_OK; }
esp_err_t fw_app_mgr_back_to_home(void) { homes++; return ESP_OK; }
esp_err_t periph_button_register_callback(periph_button_cb_t cb, void *user) { CHECK(!user); key_handler = cb; return ESP_OK; }
esp_err_t svc_event_bus_publish(svc_event_id_t id, const void *data, uint32_t len) { (void)id; (void)data; (void)len; return ESP_OK; }
bool svc_power_is_sleeping(void) { return sleeping; }
esp_err_t svc_power_wake(void) { sleeping = false; return ESP_OK; }
esp_err_t svc_power_request_shutdown(void) { return ESP_OK; }
esp_err_t svc_power_request_reboot(void) { return ESP_OK; }
esp_err_t svc_power_set_brightness(uint8_t value) { brightness = value; brightness_writes++; return ESP_OK; }
uint8_t svc_power_get_brightness(void) { return brightness; }
esp_err_t svc_audio_set_volume(uint8_t value) { volume = value; volume_writes++; return ESP_OK; }
uint8_t svc_audio_get_volume(void) { return volume; }
esp_err_t svc_audio_set_mute(bool value) { muted = value; return ESP_OK; }
bool svc_audio_get_mute(void) { return muted; }
const lv_font_t *fw_asset_font_cn(void) { return &font_cn14; }
const lv_font_t *fw_asset_font_cn_large(void) { return &font_cn16; }
const lv_font_t *fw_asset_font_20(void) { return LV_FONT_DEFAULT; }
lv_color_t fw_theme_color_accent(void) { return lv_color_hex(0x2288ff); }
lv_color_t fw_theme_color_divider(void) { return lv_color_hex(light ? 0xcccccc : 0x303030); }
lv_color_t fw_theme_color_border(void) { return lv_color_hex(light ? 0xaaaaaa : 0x404040); }
lv_color_t fw_theme_color_text_primary(void) { return light ? lv_color_black() : lv_color_white(); }
lv_color_t fw_theme_color_text_disabled(void) { return lv_color_hex(0x808080); }
lv_color_t fw_theme_color_text_secondary(void) { return lv_color_hex(light ? 0x555555 : 0xaaaaaa); }
lv_color_t fw_theme_color_bg_primary(void) { return light ? lv_color_white() : lv_color_black(); }
lv_color_t fw_theme_color_bg_card(void) { return lv_color_hex(light ? 0xffffff : 0x202020); }
lv_color_t fw_theme_color_bg_secondary(void) { return lv_color_hex(light ? 0xeeeeee : 0x101010); }
esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *handle)
{
    CHECK(strcmp(ns, "sys") == 0); *handle = 1;
    if (mode == NVS_READONLY && !nsettings) return ESP_ERR_NVS_NOT_FOUND;
    memcpy(pending, durable, sizeof(durable)); npending = nsettings; return ESP_OK;
}
void nvs_close(nvs_handle_t handle) { CHECK(handle == 1); }
esp_err_t nvs_commit(nvs_handle_t handle)
{
    CHECK(handle == 1);
    if (fail_commit) return ESP_FAIL;
    memcpy(durable, pending, sizeof(durable)); nsettings = npending; commits++; return ESP_OK;
}
esp_err_t nvs_get_u8(nvs_handle_t handle, const char *key, uint8_t *value)
{
    CHECK(handle == 1);
    for (unsigned i = 0; i < nsettings; ++i) if (!strcmp(durable[i].key, key)) { *value = durable[i].value; return ESP_OK; }
    return ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_set_u8(nvs_handle_t handle, const char *key, uint8_t value)
{
    CHECK(handle == 1 && strlen(key) < 16);
    unsigned i;
    for (i = 0; i < npending; ++i) if (!strcmp(pending[i].key, key)) break;
    CHECK(i < 8); if (i == npending) npending++;
    strcpy(pending[i].key, key); pending[i].value = value; return ESP_OK;
}
esp_err_t nvs_get_i32(nvs_handle_t h, const char *k, int32_t *v) { (void)h; (void)k; (void)v; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_i32(nvs_handle_t h, const char *k, int32_t v) { (void)h; (void)k; (void)v; return ESP_OK; }
esp_err_t nvs_get_u32(nvs_handle_t h, const char *k, uint32_t *v) { (void)h; (void)k; (void)v; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_u32(nvs_handle_t h, const char *k, uint32_t v) { (void)h; (void)k; (void)v; return ESP_OK; }
esp_err_t nvs_get_str(nvs_handle_t h, const char *k, char *v, size_t *n) { (void)h; (void)k; (void)v; (void)n; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_str(nvs_handle_t h, const char *k, const char *v) { (void)h; (void)k; (void)v; return ESP_OK; }
esp_err_t nvs_get_blob(nvs_handle_t h, const char *k, void *v, size_t *n) { (void)h; (void)k; (void)v; (void)n; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_blob(nvs_handle_t h, const char *k, const void *v, size_t n) { (void)h; (void)k; (void)v; (void)n; return ESP_OK; }
esp_err_t nvs_flash_erase(void) { nsettings = npending = 0; return ESP_OK; }
esp_err_t nvs_flash_init(void) { return ESP_OK; }
size_t strlcpy(char *dest, const char *source, size_t size) { size_t n = strlen(source); if (size) { size_t m = n < size - 1 ? n : size - 1; memcpy(dest, source, m); dest[m] = 0; } return n; }
static void flush(lv_display_t *disp, const lv_area_t *area, uint8_t *pixels) { (void)area; (void)pixels; lv_display_flush_ready(disp); }
static void init(void)
{
    lv_init(); lv_tick_set_cb(tick);
    display = lv_display_create(320, 240);
    static uint16_t pixels[320 * 20];
    lv_display_set_buffers(display, pixels, NULL, sizeof(pixels), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(display, flush);
    home = lv_screen_active(); app = lv_obj_create(NULL);
    lv_obj_set_scrollable(home, false); lv_obj_set_scrollable(app, false);
    lv_obj_set_clickable(lv_layer_top(), false);
    CHECK(periph_touch_init() == ESP_OK);
    physical = lv_indev_get_next(NULL); original_read = lv_indev_get_read_cb(physical);
    lv_indev_set_read_cb(physical, read_pointer);
    CHECK(fw_ui_init() == ESP_OK && fw_input_init() == ESP_OK);
    lv_screen_load(app);
    button = lv_button_create(app); lv_obj_set_pos(button, 0, 0); lv_obj_set_size(button, 320, 240);
    lv_obj_set_scrollable(button, false); lv_obj_set_style_radius(button, 0, 0);
    lv_obj_add_event_cb(button, events, LV_EVENT_ALL, NULL);
    lv_obj_update_layout(app); advance(50);
}
static lv_obj_t *find_slider(lv_obj_t *root, unsigned *index)
{
    if (lv_obj_check_type(root, &lv_slider_class)) { if (!(*index)--) return root; }
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); ++i) {
        lv_obj_t *found = find_slider(lv_obj_get_child(root, (int32_t)i), index);
        if (found) return found;
    }
    return NULL;
}
static void bounds(lv_obj_t *obj, int top, int bottom)
{
    lv_obj_update_layout(obj); lv_area_t area; lv_obj_get_coords(obj, &area);
    CHECK(area.x1 >= 0 && area.x2 < 320 && area.y1 >= top && area.y2 < bottom);
    printf("bounds=%d,%d..%d,%d\n", (int)area.x1, (int)area.y1, (int)area.x2, (int)area.y2);
}
static void state_tests(void)
{
    fw_gesture_context_t ctx = {.width = 320, .height = 240, .side_back = true, .bottom_home = true, .home_pulldown = true};
    fw_gesture_t state = {0}; fw_gesture_result_t result;
#define FEED(p,x,y,t) CHECK(fw_gesture_feed(&state, p, x, y, t, &ctx, &result) == ESP_OK)
    FEED(FW_GESTURE_DOWN, 4, 100, 0); CHECK(!result.consume);
    FEED(FW_GESTURE_MOVE, 51, 101, 100); CHECK(!result.consume);
    FEED(FW_GESTURE_MOVE, 52, 101, 120); CHECK(result.consume && !result.action);
    FEED(FW_GESTURE_UP, 60, 102, 140); CHECK(result.consume && result.action == FW_GESTURE_BACK);
    FEED(FW_GESTURE_UP, 60, 102, 150); CHECK(!result.consume && !result.action);
    FEED(FW_GESTURE_DOWN, 315, 100, 0); FEED(FW_GESTURE_UP, 250, 100, 90); CHECK(result.action == FW_GESTURE_BACK);
    FEED(FW_GESTURE_DOWN, 12, 100, 0); FEED(FW_GESTURE_UP, 100, 100, 90); CHECK(!result.consume);
    FEED(FW_GESTURE_DOWN, 4, 100, 0); FEED(FW_GESTURE_MOVE, 6, 120, 40); FEED(FW_GESTURE_UP, 100, 120, 90); CHECK(!result.action);
    FEED(FW_GESTURE_DOWN, 4, 100, 0); FEED(FW_GESTURE_UP, 90, 100, 351); CHECK(!result.consume);
    FEED(FW_GESTURE_DOWN, 160, 235, 0); FEED(FW_GESTURE_MOVE, 160, 180, 80); CHECK(result.consume); ctx.blocked = true;
    FEED(FW_GESTURE_UP, 160, 150, 100); CHECK(result.consume && !result.action); ctx.blocked = false;
    FEED(FW_GESTURE_DOWN, 160, 235, 0); FEED(FW_GESTURE_MOVE, 160, 170, 80); FEED(FW_GESTURE_MOVE, 160, 200, 100); FEED(FW_GESTURE_UP, 160, 160, 120); CHECK(result.consume && !result.action);
    ctx.home_screen = true;
    FEED(FW_GESTURE_DOWN, 160, 10, 0); FEED(FW_GESTURE_UP, 161, 60, 90); CHECK(result.action == FW_GESTURE_PULLDOWN);
    FEED(FW_GESTURE_DOWN, 55, 10, 0); FEED(FW_GESTURE_UP, 55, 80, 90); CHECK(!result.consume);
    FEED(FW_GESTURE_DOWN, 4, 100, 0); FEED(FW_GESTURE_UP, 100, 100, 90); CHECK(!result.consume);
    ctx.home_pulldown = false;
    FEED(FW_GESTURE_DOWN, 160, 10, 0); FEED(FW_GESTURE_UP, 160, 80, 90); CHECK(!result.consume);
    ctx.home_screen = false;
    FEED(FW_GESTURE_DOWN, 160, 235, UINT32_MAX - 50); FEED(FW_GESTURE_UP, 160, 170, 20); CHECK(result.action == FW_GESTURE_HOME);
#undef FEED
}
static void input_tests(void)
{
    tap(160, 100); CHECK(clicks == 1 && shorts == 1 && backs == 0);
    swipe(4, 100, 90, 104); CHECK(presses == 2 && lost == 1 && clicks == 1 && backs == 1);
    advance(500); CHECK(backs == 1);
    swipe(315, 120, 230, 118); CHECK(lost == 2 && clicks == 1 && backs == 2);
    swipe(160, 235, 160, 150); CHECK(lost == 3 && clicks == 1 && homes == 1);
    swipe(12, 100, 100, 100); CHECK(backs == 2);
    swipe(5, 100, 5, 180); CHECK(backs == 2 && homes == 1);
    /* 实际滚动容器接收内容区纵向拖动。 */
    lv_obj_set_hidden(button, true);
    lv_obj_t *scroll = lv_obj_create(app); lv_obj_set_pos(scroll, 20, 30); lv_obj_set_size(scroll, 280, 200);
    lv_obj_set_scroll_dir(scroll, LV_DIR_VER);
    lv_obj_t *tall = lv_obj_create(scroll); lv_obj_set_size(tall, 200, 600); lv_obj_update_layout(scroll);
    swipe(160, 180, 160, 70); CHECK(lv_obj_get_scroll_y(scroll) > 0 && backs == 2 && homes == 1);
    lv_obj_delete(scroll);
    lv_screen_load(home); swipe(200, 120, 80, 120); CHECK(backs == 2 && homes == 1);
    script_screen = true; swipe(160, 10, 160, 90); CHECK(lv_obj_get_child_count(lv_layer_top()) == 0);
    swipe(5, 100, 90, 100); CHECK(backs == 3); script_screen = false;
}
static void wake_activity(periph_touch_evt_t event, const periph_touch_point_t *point, void *user)
{
    (void)point; (void)user; if (event == PERIPH_TOUCH_EVT_PRESS && sleeping) sleeping = false;
}
static void switch_home(void) { lv_screen_load(home); }
static void rebuild(void) { CHECK(fw_input_rebuild() == ESP_OK); }
static void disable_pointer(void) { lv_indev_enable(physical, false); }
static void cancel_tests(void)
{
    periph_touch_register_callback(wake_activity, NULL);
    sleeping = true; CHECK(periph_touch_drop_next_gesture() == ESP_OK);
    swipe(160, 235, 160, 130); CHECK(!sleeping && !homes && !clicks);
    swipe(160, 235, 160, 130); CHECK(homes == 1 && lost == 1);
    sample(5, 100); sample(60, 100); sample(-2, 0); sample(-2, 0); sample(-2, 0); sample(100, 100); sample(-1, 0); run();
    CHECK(!backs && !clicks);
    sample(160, 235); sample(160, 170); sample(160, 150); steps[count - 1].before = switch_home; sample(-1, 0); run(); CHECK(homes == 1);
    lv_screen_load(app);
    sample(160, 235); sample(160, 170); sample(160, 150); steps[count - 1].before = rebuild; sample(-1, 0); run(); CHECK(homes == 1);
    sample(5, 100); sample(80, 100); steps[count - 1].before = disable_pointer; sample(-1, 0); run(); CHECK(!backs);
    lv_indev_enable(physical, true); tap(160, 100); CHECK(clicks == 1);
    unsigned r = reads, w = wakeups; stationary(-1, 0, 200); run(); CHECK(reads == r && wakeups == w && tasks == 1);
    CHECK(lv_timer_get_paused(lv_indev_get_read_timer(physical)));
}
static void overlay_tests(void)
{
    lv_obj_t *toast = fw_ui_toast("A long toast that must stay in the status bar", 0); CHECK(toast);
    bounds(toast, 0, FW_STATUSBAR_H); CHECK(!lv_obj_is_clickable(toast) && !lv_obj_is_clickable(lv_obj_get_child(toast, 0)));
    /* 暂停全局策略，直接证明 Toast 根和文字的命中测试透传。 */
    periph_touch_set_sample_filter(NULL, NULL); tap(200, 12); CHECK(clicks == 1 && lv_obj_get_child_count(lv_layer_top()) == 1);
    fw_input_init(); tap(160, 100); CHECK(clicks == 2 && lv_obj_get_child_count(lv_layer_top()) == 0);
    toast = fw_ui_toast("first", 40); CHECK(toast); lv_obj_delete(toast);
    fw_ui_toast("replacement", 150); advance(70); CHECK(lv_obj_get_child_count(lv_layer_top()) == 1);
    advance(100); CHECK(lv_obj_get_child_count(lv_layer_top()) == 0);
    fw_ui_dialog(NULL, "Confirm", "Modal", FW_DIALOG_BTN_OK, NULL, NULL); CHECK(fw_ui_modal_active());
    swipe(5, 100, 90, 100); tap(5, 180); CHECK(!backs && clicks == 2);
    bounds(lv_obj_get_child(lv_layer_top(), 0), 0, 240);
    fw_ui_dialog_close(NULL); CHECK(fw_ui_modal_active()); advance(30); CHECK(!fw_ui_modal_active());
    /* 配对输入框等自建全屏模态也阻止系统手势。 */
    lv_obj_t *custom = lv_obj_create(lv_layer_top()); lv_obj_set_size(custom, 320, 240); lv_obj_set_pos(custom, 0, 0);
    swipe(5, 100, 90, 100); CHECK(!backs); lv_obj_delete(custom);
    lv_screen_load(home); swipe(160, 10, 160, 75); CHECK(lv_obj_get_child_count(lv_layer_top()) == 1);
    lv_obj_t *scrim = lv_obj_get_child(lv_layer_top(), 0); lv_obj_t *card = lv_obj_get_child(scrim, 0);
    bounds(card, FW_STATUSBAR_H, 240);
    unsigned first = 0, second = 1; lv_obj_t *b = find_slider(card, &first), *v = find_slider(card, &second); CHECK(b && v);
    bounds(b, FW_STATUSBAR_H, 240); bounds(v, FW_STATUSBAR_H, 240);
    lv_slider_set_value(b, 72, LV_ANIM_OFF); lv_obj_send_event(b, LV_EVENT_VALUE_CHANGED, NULL); CHECK(brightness == 72 && brightness_writes == 1);
    muted = true; lv_slider_set_value(v, 46, LV_ANIM_OFF); lv_obj_send_event(v, LV_EVENT_VALUE_CHANGED, NULL); CHECK(volume == 46 && !muted && volume_writes == 1);
    lv_screen_load(app); advance(40); CHECK(lv_obj_get_child_count(lv_layer_top()) == 0);
    lv_screen_load(home); swipe(160, 10, 160, 80); CHECK(lv_obj_get_child_count(lv_layer_top()) == 1);
    fw_input_rebuild(); advance(30); CHECK(lv_obj_get_child_count(lv_layer_top()) == 0);
    script_screen = true; swipe(160, 10, 160, 80); CHECK(lv_obj_get_child_count(lv_layer_top()) == 0); script_screen = false;
}
static void settings_tests(void)
{
    bool value = false;
    for (unsigned i = 0; i < 3; ++i) { CHECK(svc_settings_get_gesture((svc_settings_gesture_t)i, &value) == ESP_OK && value); }
    CHECK(svc_settings_get_gesture(SVC_SETTINGS_GESTURE_COUNT, &value) == ESP_ERR_INVALID_ARG);
    CHECK(fw_input_set_gesture_enabled(SVC_SETTINGS_GESTURE_BACK, false) == ESP_OK);
    CHECK(commits == 1 && !strcmp(durable[0].key, "gest_back"));
    swipe(5, 100, 90, 100); CHECK(backs == 0);
    CHECK(fw_input_init() == ESP_OK); CHECK(fw_input_get_gesture_enabled(SVC_SETTINGS_GESTURE_BACK, &value) == ESP_OK && !value);
    fail_commit = true; CHECK(fw_input_set_gesture_enabled(SVC_SETTINGS_GESTURE_BACK, true) == ESP_FAIL); fail_commit = false;
    CHECK(fw_input_get_gesture_enabled(SVC_SETTINGS_GESTURE_BACK, &value) == ESP_OK && !value);
    CHECK(fw_input_set_gesture_enabled(SVC_SETTINGS_GESTURE_HOME, false) == ESP_OK);
    swipe(160, 235, 160, 150); CHECK(homes == 0);
    lv_screen_load(home); CHECK(fw_input_set_gesture_enabled(SVC_SETTINGS_GESTURE_PULLDOWN, false) == ESP_OK);
    swipe(160, 10, 160, 80); CHECK(lv_obj_get_child_count(lv_layer_top()) == 0);
    for (unsigned theme = 0; theme < 2; ++theme) {
        light = theme != 0;
        lv_obj_t *root = app_settings_desc.on_create(); lv_screen_load(root); app_settings_desc.on_start(root); lv_obj_update_layout(root);
        lv_obj_t *body = lv_obj_get_child(root, 0), *group = lv_obj_get_child(body, 1);
        CHECK(lv_obj_get_child_count(group) == 3);
        for (int i = 0; i < 3; ++i) {
            lv_obj_t *row = lv_obj_get_child(group, i); bounds(row, FW_STATUSBAR_H, 240);
            lv_area_t area; lv_obj_get_coords(row, &area);
            bool before; fw_input_get_gesture_enabled((svc_settings_gesture_t)i, &before);
            tap((area.x1 + area.x2)/2, (area.y1 + area.y2)/2);
            fw_input_get_gesture_enabled((svc_settings_gesture_t)i, &value); CHECK(value != before);
        }
        lv_screen_load(home); app_settings_desc.on_destroy(root); advance(30);
    }
    CHECK(tasks == 1);
}
int main(int argc, char **argv)
{
    CHECK(argc == 2);
    if (!strcmp(argv[1], "state")) state_tests();
    else {
        init();
        if (!strcmp(argv[1], "input")) input_tests();
        else if (!strcmp(argv[1], "cancel")) cancel_tests();
        else if (!strcmp(argv[1], "overlays")) overlay_tests();
        else if (!strcmp(argv[1], "settings")) settings_tests();
        else CHECK(false);
        fw_input_rebuild(); advance(30); lv_deinit();
    }
    printf("%s: PASS presses=%u click=%u lost=%u back=%u home=%u tasks=%u\n", argv[1], presses, clicks, lost, backs, homes, tasks);
    return 0;
}
