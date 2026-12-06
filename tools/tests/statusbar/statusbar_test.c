#include "fw_common.h"
#include "fw_icons.h"
#include "esp_lvgl_port.h"
#include "svc_common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); exit(1); } } while (0)

static uint32_t ticks;
static int64_t epoch = 13 * 3600 + 59;
static bool synced, use_24h = true, central, camera, sd;
static svc_bt_state_t bt;
static svc_audio_state_t audio;
static unsigned format_reads, wifi_reads, camera_reads, sd_reads, central_reads, audio_reads;
static unsigned locks;
static bool rebuild_before_lock;
static svc_event_handler_t handlers[SVC_EVENT_AUDIO_MEETING_FINISHED + 1];

const lv_font_t *fw_asset_font_14(void) { return LV_FONT_DEFAULT; }
lv_color_t fw_theme_color_accent(void) { return lv_color_white(); }
lv_color_t fw_theme_color_text_disabled(void) { return lv_color_black(); }
lv_color_t fw_theme_color_bg_card(void) { return lv_color_black(); }
lv_color_t fw_theme_color_border(void) { return lv_color_black(); }
lv_color_t fw_theme_color_bg_secondary(void) { return lv_color_black(); }
lv_color_t fw_theme_color_text_primary(void) { return lv_color_white(); }
esp_err_t fw_app_mgr_back(void) { return ESP_OK; }
esp_err_t fw_app_mgr_back_to_home(void) { return ESP_OK; }

bool lvgl_port_lock(uint32_t ms)
{
    (void)ms;
    if (rebuild_before_lock) {
        rebuild_before_lock = false;
        CHECK(!locks && fw_statusbar_rebuild() == ESP_OK);
    }
    ++locks;
    return true;
}

void lvgl_port_unlock(void) { CHECK(locks); --locks; }
bool svc_time_is_synced(void) { return synced; }
int64_t svc_time_now(void) { return epoch + ticks / 1000; }
bool svc_time_get_24h(void) { ++format_reads; return use_24h; }
esp_err_t svc_time_format(int64_t ts, const char *fmt, char *buf, size_t size)
{
    unsigned h = (unsigned)(ts / 3600 % 24), m = (unsigned)(ts / 60 % 60);
    if (!strcmp(fmt, "%H:%M")) snprintf(buf, size, "%02u:%02u", h, m);
    else {
        CHECK(!strcmp(fmt, "%I:%M %p"));
        snprintf(buf, size, "%02u:%02u %s", h % 12 ? h % 12 : 12, m, h < 12 ? "AM" : "PM");
    }
    return ESP_OK;
}
esp_err_t svc_net_get_status(svc_net_status_t *net) { ++wifi_reads; net->wifi_connected = false; return ESP_OK; }
svc_bt_state_t svc_bt_get_state(void) { return bt; }
bool svc_bt_central_is_connected(void) { ++central_reads; return central; }
svc_audio_state_t svc_audio_get_state(void) { ++audio_reads; return audio; }
bool svc_camera_is_open(void) { ++camera_reads; return camera; }
esp_err_t svc_storage_get_info(svc_storage_type_t type, svc_storage_info_t *out)
{
    (void)out;
    CHECK(type == SVC_STORAGE_TF_CARD);
    ++sd_reads;
    return sd ? ESP_OK : ESP_ERR_INVALID_STATE;
}
esp_err_t svc_event_bus_subscribe(svc_event_id_t id, svc_event_handler_t handler, void *user)
{
    CHECK((unsigned)id < sizeof(handlers) / sizeof(handlers[0]) && !handlers[id] && !user);
    handlers[id] = handler;
    return ESP_OK;
}
static void emit(svc_event_id_t id)
{
    const svc_event_t event = { .id = id };
    CHECK(handlers[id]);
    handlers[id](&event, NULL);
    CHECK(!locks);
}

static uint32_t tick(void) { return ticks; }
static void advance(unsigned ms)
{
    for (unsigned i = 0; i < ms; i += 10) {
        ticks += 10;
        lv_timer_handler();
    }
}
static void flush(lv_display_t *d, const lv_area_t *area, uint8_t *pixels)
{
    (void)area; (void)pixels;
    lv_display_flush_ready(d);
}
static lv_obj_t *bar(void) { return lv_obj_get_child(lv_layer_top(), 0); }
static const char *clock_text(void) { return lv_label_get_text(lv_obj_get_child(bar(), 2)); }
static bool lit(const lv_image_dsc_t *icon)
{
    for (unsigned i = 0; i < lv_obj_get_child_count(bar()); ++i) {
        lv_obj_t *child = lv_obj_get_child(bar(), (int32_t)i);
        if (lv_obj_check_type(child, &lv_image_class) && lv_image_get_src(child) == icon)
            return lv_color_eq(lv_obj_get_style_image_recolor(child, 0), fw_theme_color_accent());
    }
    CHECK(false);
    return false;
}

int main(void)
{
    lv_init();
    lv_tick_set_cb(tick);
    lv_display_t *display = lv_display_create(320, 240);
    static uint32_t buffer[320 * 24];
    lv_display_set_buffers(display, buffer, NULL, sizeof(buffer), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    CHECK(fw_statusbar_init() == ESP_OK && !strcmp(clock_text(), "--:--"));
    synced = true;
    emit(SVC_EVENT_TIME_SYNCED);
    CHECK(!strcmp(clock_text(), "13:00"));
    advance(1000);
    CHECK(!strcmp(clock_text(), "13:01"));
    use_24h = false;
    emit(SVC_EVENT_TIME_CHANGED);
    CHECK(!strcmp(clock_text(), "01:01 PM"));
    use_24h = true;
    emit(SVC_EVENT_TIME_CHANGED);
    CHECK(!strcmp(clock_text(), "13:01"));
    epoch += 3600;
    emit(SVC_EVENT_TIMEZONE_CHANGED);
    CHECK(!strcmp(clock_text(), "14:01"));

    unsigned settings = format_reads, bt0 = central_reads, audio0 = audio_reads;
    advance(60000);
    CHECK(!strcmp(clock_text(), "14:02"));
    CHECK(format_reads == settings && wifi_reads == 1 && camera_reads == 1 && sd_reads == 1);
    CHECK(central_reads - bt0 == 12 && audio_reads - audio0 == 12);

    central = true;
    audio = SVC_AUDIO_STATE_PLAYING;
    emit(SVC_EVENT_AUDIO_PLAYBACK_STARTED);
    CHECK(lit(&icon_status_sound));
    audio = SVC_AUDIO_STATE_PAUSED;
    advance(5000);
    CHECK(lit(&icon_status_bt) && !lit(&icon_status_sound));
    central = false;
    audio = SVC_AUDIO_STATE_PLAYING;
    advance(5000);
    CHECK(!lit(&icon_status_bt) && lit(&icon_status_sound));
    audio = SVC_AUDIO_STATE_RECORDING;
    emit(SVC_EVENT_AUDIO_RECORD_STARTED);
    CHECK(lit(&icon_status_record) && !lit(&icon_status_sound));
    bt = SVC_BT_STATE_ADVERTISING;
    emit(SVC_EVENT_BT_STATE_CHANGED);
    CHECK(lit(&icon_status_bt));
    camera = true;
    emit(SVC_EVENT_CAMERA_STATE_CHANGED);
    CHECK(lit(&icon_status_camera));
    sd = true;
    emit(SVC_EVENT_SD_MOUNTED);
    CHECK(lit(&icon_status_sd));

    rebuild_before_lock = true;
    emit(SVC_EVENT_WIFI_CONNECTED);
    CHECK(!rebuild_before_lock && lit(&icon_status_wifi));
    CHECK(lit(&icon_status_camera) && lit(&icon_status_sd) && lit(&icon_status_record));
    CHECK(!strcmp(clock_text(), "14:02") && wifi_reads == 2 && sd_reads == 2);
    bt = SVC_BT_STATE_READY;
    unsigned after_build = audio_reads;
    advance(5000);
    CHECK(audio_reads == after_build + 1 && !lit(&icon_status_bt));
    lv_deinit();
    puts("PASS: minute rollover, clock events, idle query counts, BLE/audio fallback, rebuild during event");
    return 0;
}
