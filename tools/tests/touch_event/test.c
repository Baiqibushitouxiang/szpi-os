#include "host.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static lv_display_t *display;
static lv_indev_t *physical;
static lv_indev_read_cb_t real_read;
static void (*scan)(void *);
static jmp_buf finished;
static uint32_t now = 100;
static unsigned clicks, shorts, lost, longs, repeats, physical_reads, virtual_reads, wakes;
static unsigned service[4], busy, locked;
static int trace[2048];
static struct step { int x; bool blocked; void (*before_sample)(void); } steps[512];
static unsigned count, index_;
static uint32_t tick(void) { return now; }
int64_t esp_timer_get_time(void) { return (int64_t)now * 1000; }
lv_display_t *periph_lcd_get_disp(void) { return display; }
esp_err_t drv_ft6336_get_touch_handle(esp_lcd_touch_handle_t *out) { *out = &now; return ESP_OK; }
esp_err_t esp_lcd_touch_read_data(esp_lcd_touch_handle_t h)
{
    (void)h;
    if (steps[index_].before_sample) steps[index_].before_sample();
    return steps[index_].x == -2;
}
esp_err_t esp_lcd_touch_get_data(esp_lcd_touch_handle_t h, esp_lcd_touch_point_data_t *p, uint8_t *n, int max)
{
    (void)h;
    CHECK(max == 1);
    *n = steps[index_].x >= 0;
    p->x = *n ? (uint16_t)steps[index_].x : 0;
    p->y = 30;
    return steps[index_].x == -3;
}
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &busy; }
int xSemaphoreTake(SemaphoreHandle_t m, unsigned timeout) { CHECK(m && !busy && timeout); busy++; return pdTRUE; }
void xSemaphoreGive(SemaphoreHandle_t m) { CHECK(m && busy == 1); busy--; }
void vSemaphoreDelete(SemaphoreHandle_t m) { CHECK(m && !busy); }
int lvgl_port_lock(unsigned ms) { CHECK(!busy); if (ms && steps[index_].blocked) return 0; locked++; return 1; }
void lvgl_port_unlock(void) { CHECK(locked); locked--; }
int lvgl_port_task_wake(unsigned event, void *param)
{
    CHECK(event == LVGL_PORT_EVENT_USER && !param); wakes++; return ESP_OK;
}
int xTaskCreatePinnedToCore(void (*fn)(void *), const char *name, unsigned stack, void *arg,
                            unsigned priority, TaskHandle_t *handle, int core)
{
    (void)name; (void)stack; (void)arg; (void)priority; (void)core;
    scan = fn; *handle = &now; return pdPASS;
}
void vTaskDelay(unsigned ticks)
{
    CHECK(ticks == 1 && !busy && !locked);
    if (!steps[index_].blocked) lv_timer_handler();
    now += 10;
    if (++index_ == count) longjmp(finished, 1);
}
static void sample(int x, bool blocked) { CHECK(count < 512); steps[count++] = (struct step){x, blocked}; }
static void many(int x, unsigned n, bool blocked) { while (n--) sample(x, blocked); }
static void run(void)
{
    index_ = 0;
    if (!setjmp(finished)) scan(NULL);
    count = index_ = 0;
}
static void read_physical(lv_indev_t *i, lv_indev_data_t *data)
{
    real_read(i, data);
    CHECK(physical_reads < 2048);
    trace[physical_reads++] = data->state == LV_INDEV_STATE_PRESSED ? data->point.x : -1;
}
static void read_virtual(lv_indev_t *i, lv_indev_data_t *data)
{
    (void)i; data->state = LV_INDEV_STATE_RELEASED; virtual_reads++;
}
static void disable_physical(void) { lv_indev_enable(physical, false); }
static void swallow(void) { CHECK(periph_touch_drop_next_gesture() == ESP_OK); }
static void events(lv_event_t *e)
{
    switch (lv_event_get_code(e)) {
    case LV_EVENT_CLICKED: clicks++; break;
    case LV_EVENT_SHORT_CLICKED: shorts++; break;
    case LV_EVENT_PRESS_LOST: lost++; break;
    case LV_EVENT_LONG_PRESSED: longs++; break;
    case LV_EVENT_LONG_PRESSED_REPEAT: repeats++; break;
    default: break;
    }
}
static void gesture(periph_touch_evt_t evt, const periph_touch_point_t *pt, void *u)
{
    (void)pt; (void)u; CHECK(!busy); service[evt]++;
}
static void flush(lv_display_t *d, const lv_area_t *a, uint8_t *pixels)
{
    (void)a; (void)pixels; lv_display_flush_ready(d);
}
int main(void)
{
    lv_init();
    lv_tick_set_cb(tick);
    display = lv_display_create(160, 100);
    static uint32_t pixels[160 * 20];
    lv_display_set_buffers(display, pixels, NULL, sizeof(pixels), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    CHECK(periph_touch_init() == ESP_OK);
    physical = lv_indev_get_next(NULL);
    real_read = lv_indev_get_read_cb(physical);
    lv_indev_set_read_cb(physical, read_physical);
    lv_indev_t *other = lv_indev_create();
    lv_indev_set_type(other, LV_INDEV_TYPE_POINTER);
    lv_indev_set_mode(other, LV_INDEV_MODE_EVENT);
    lv_indev_set_read_cb(other, read_virtual);
    lv_obj_t *button = lv_button_create(lv_screen_active());
    lv_obj_set_size(button, 155, 95);
    lv_obj_add_event_cb(button, events, LV_EVENT_ALL, NULL);
    lv_obj_update_layout(button);
    periph_touch_register_callback(gesture, NULL);

    many(-1, 200, false); run();
    CHECK(physical_reads == 0 && wakes == 0);
    /* LVGL 忙时采到两次完整的短按；反向折点不能被后续向左移动覆盖。 */
    sample(18,true); sample(-1,true); sample(30,true);
    sample(36,true); sample(42,true); sample(49,true); sample(45,true); sample(39,true);
    sample(-1,false); run();
    CHECK(clicks == 2 && shorts == 2 && physical_reads == 6);
    const int expect[] = {18,-1,30,49,39,-1};
    for (int i = 0; i < 6; i++) CHECK(trace[i] == expect[i]);
    CHECK(periph_touch_get_stats().coalesced == 3);
    CHECK(periph_touch_get_stats().max_latency_us == 80000);
    CHECK(periph_touch_consumed_us() > 0);

    unsigned w = wakes;
    many(30, 125, false); sample(-1,false); run();
    CHECK(longs == 1 && repeats > 0 && shorts == 2 && service[PERIPH_TOUCH_EVT_LONG_PRESS] == 1);
    CHECK(wakes == w + 2);
    CHECK(lv_timer_get_paused(lv_indev_get_read_timer(physical)));

    unsigned c = clicks, taps = service[PERIPH_TOUCH_EVT_TAP];
    periph_touch_drop_next_gesture();
    many(-1, 3, false); many(30, 55, false); sample(-1,false); run();
    CHECK(clicks == c && service[PERIPH_TOUCH_EVT_TAP] == taps && longs == 1);
    sample(30,false); sample(-2,false); sample(-3,false); sample(-1,false); run();
    CHECK(clicks == c + 1);
    sample(30,false); sample(-2,false); sample(-3,false); sample(-2,false);
    many(30, 55, false); sample(-1,false); run();
    CHECK(lost == 1 && clicks == c + 1 && longs == 1);
    sample(30,false); sample(-1,false); run();
    CHECK(clicks == c + 2);

    sample(30,false);
    for (int i = 0; i < 40; ++i) sample(i % 2 ? 30 : 50,true);
    sample(-1,false); run();
    CHECK(periph_touch_get_stats().overflows == 1 && lost == 2 && clicks == c + 2);
    sample(30,false); sample(-1,false); run();
    CHECK(clicks == c + 3);
    sample(30,false); sample(32,false); steps[1].before_sample = swallow;
    sample(34,false); sample(-1,false); run();
    CHECK(lost == 3 && clicks == c + 3);

    sample(30,false); sample(-1,false); steps[1].before_sample = disable_physical;
    run();
    CHECK(lv_timer_get_paused(lv_indev_get_read_timer(physical)));
    w = wakes;
    many(-1, 200, false); run();
    CHECK(wakes == w && clicks == c + 3);
    sample(30,false); sample(-1,false); run();
    CHECK(clicks == c + 3);
    lv_indev_enable(physical, true);
    sample(30,false); sample(-1,false); run();
    CHECK(clicks == c + 4);
    unsigned short_before = shorts;
    many(30, 60, true); sample(-1, false); run();
    CHECK(longs == 2 && shorts == short_before);
    w = wakes;
    unsigned reads = physical_reads;
    many(-1, 200, false); run();
    CHECK(wakes == w && physical_reads == reads && virtual_reads == 0);
    periph_touch_stats_t s = periph_touch_get_stats();
    printf("pending_max=%u overflow=%u cancelled=%u max_latency_us=%lld idle_reads=0 virtual_reads=0\n",
           s.high_water, s.overflows, s.cancellations, (long long)s.max_latency_us);
    lv_deinit();
    return 0;
}
