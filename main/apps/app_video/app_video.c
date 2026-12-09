/* SPDX-License-Identifier: MIT
 * Apps - 原始 MJPEG 播放原型；所有 UI 回调均在 LVGL 锁内执行。
 */
#include "app_video.h"
#include "fw_common.h"
#include "fw_icons.h"
#include "svc_video.h"
#include "esp_log.h"
#include "src/misc/cache/instance/lv_image_cache.h"
#include <stdlib.h>
#include <string.h>

/* 本原型的源图复用证明绑定当前单线程软件绘制配置。 */
#if LV_USE_OS != 0 || !LV_USE_DRAW_SW
#error Video prototype requires synchronous LVGL software drawing
#endif
static const char *TAG = "app.video";
static lv_obj_t *s_img, *s_status;
static lv_timer_t *s_timer;
static svc_video_t *s_video;
static lv_image_dsc_t s_images[2];
static int s_displayed = -1;
static bool s_active;
static char s_path[256] = "/sdcard/videos/demo.mjpeg";
static unsigned s_fps = 10;

/* 换源后强制完成一次刷新：lv_refr 的 draw_buf_flush 会先排空绘制任务，
 * 才把独立 draw_buf 交给驱动；返回后旧源图不再被任何绘制任务读取。
 * 两个槽各用独立描述符，旧描述符在屏障后退缓存，再归还服务。
 */
static void retire_displayed(void)
{
    if (s_displayed < 0) return;
    lv_image_cache_drop(&s_images[s_displayed]);
    ESP_ERROR_CHECK(svc_video_release_frame(s_video, (unsigned)s_displayed));
    s_images[s_displayed].data = NULL;
    s_displayed = -1;
}
static void stop_playback(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    if (!s_video) return;
    lv_obj_set_hidden(s_img, true);
    lv_image_set_src(s_img, NULL);
    lv_refr_now(lv_obj_get_display(s_img));
    retire_displayed();
    /* 只取消并交回客户端引用；worker 不取 LVGL 锁，完成 I/O 后自行释放。
     * 不持 UI 锁等待任务 join，也不强删正在解码或读卡的任务。
     */
    ESP_ERROR_CHECK(svc_video_close(&s_video));
}
static void poll_frame(lv_timer_t *timer)
{
    (void)timer;
    if (!s_active || !s_video) return;
    svc_video_status_t status;
    if (svc_video_get_status(s_video, &status) != ESP_OK) return;
    svc_video_frame_t next;
    bool updated = false;
    if (svc_video_take_frame(s_video, &next) == ESP_OK) {
        updated = true;
        s_images[next.slot] = (lv_image_dsc_t){
            .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
                       .w = next.width, .h = next.height, .stride = next.width * 2u},
            .data = next.pixels, .data_size = (uint32_t)next.bytes,
        };
        lv_image_set_src(s_img, &s_images[next.slot]);
        lv_obj_set_hidden(s_img, false);
        lv_obj_invalidate(s_img);
        lv_refr_now(lv_obj_get_display(s_img));
        retire_displayed();
        s_displayed = (int)next.slot;
    }
    if (status.error != ESP_OK) {
        lv_label_set_text_fmt(s_status, "播放失败：%s", status.detail);
        lv_timer_pause(s_timer);
    } else if (!status.running && !updated) {
        /* 状态在取帧前采样；worker 已结束且本轮无帧，才能停止轮询。 */
        lv_label_set_text_fmt(s_status, "播放结束  解码 %lu / 丢弃 %lu", (unsigned long)status.decoded,
                              (unsigned long)status.dropped);
        lv_timer_pause(s_timer);
    }
}
static bool read_args(void)
{
    const char *args = fw_app_mgr_get_args();
    if (!args || !*args) return true;
    if (strncmp(args, "path=", 5)) return false;
    const char *path = args + 5;
    size_t size = strcspn(path, "&");
    if (!size || size >= sizeof(s_path)) return false;
    unsigned fps = 10;
    if (path[size]) {
        const char *opt = path + size;
        if (strncmp(opt, "&fps=", 5)) return false;
        char *end;
        unsigned long n = strtoul(opt + 5, &end, 10);
        if (end == opt + 5 || *end || n < 5 || n > 25) return false;
        fps = (unsigned)n;
    }
    memcpy(s_path, path, size); s_path[size] = 0; s_fps = fps;
    return true;
}
static void play(void)
{
    stop_playback();
    if (!read_args()) { lv_label_set_text(s_status, "参数应为 path=路径&fps=5到25"); return; }
    esp_err_t err = svc_video_open(s_path, s_fps, &s_video);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open failed: %d", (int)err);
        lv_label_set_text(s_status, err == ESP_ERR_INVALID_STATE ? "上次任务正在结束，请稍后重试" : "视频打开失败");
        return;
    }
    s_timer = lv_timer_create(poll_frame, 20, NULL);
    if (!s_timer) {
        ESP_ERROR_CHECK(svc_video_close(&s_video));
        lv_label_set_text(s_status, "内存不足"); return;
    }
    lv_label_set_text_fmt(s_status, "%u FPS 上限；无音轨", s_fps);
}
static void play_cb(lv_event_t *event) { (void)event; play(); }
static void stop_cb(lv_event_t *event)
{
    (void)event; stop_playback(); lv_label_set_text(s_status, "已停止");
}
static void *video_create(void)
{
    lv_obj_t *body;
    lv_obj_t *root = fw_ui_page(&body);
    s_img = lv_image_create(body);
    lv_obj_set_width(s_img, lv_pct(100));
    lv_obj_set_flex_grow(s_img, 1);
    lv_image_set_inner_align(s_img, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_set_hidden(s_img, true);
    s_status = lv_label_create(body);
    lv_obj_set_width(s_status, lv_pct(100));
    lv_obj_set_style_text_color(s_status, fw_theme_color_text_primary(), 0);
    lv_obj_set_style_text_font(s_status, fw_asset_font_cn(), 0);
    lv_label_set_text(s_status, "MJPEG 视频原型");
    lv_obj_t *bar = lv_obj_create(body);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, lv_pct(100), 28);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(bar, 8, 0);
    fw_ui_icon_btn(bar, &icon_ui_play, "重播", 88, play_cb, NULL);
    fw_ui_icon_btn(bar, &icon_ui_stop, "停止", 88, stop_cb, NULL);
    (void)read_args();
    return root;
}
static void video_pause(void *ctx)
{
    (void)ctx; s_active = false; stop_playback();
}
static void video_show(void *ctx)
{
    (void)ctx;
    if (s_active) return;
    s_active = true; play();
}
static void video_destroy(void *ctx)
{
    video_pause(ctx);
    lv_obj_delete(ctx); s_img = s_status = NULL;
}
const fw_app_desc_t app_video_desc = {
    .name = "Video", .title = "视频原型", .icon = &icon_home_camera,
    .on_create = video_create, .on_start = video_show, .on_resume = video_show,
    .on_pause = video_pause, .on_destroy = video_destroy,
};
