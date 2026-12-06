/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Apps - 对弈钟
 */

#include "app_chess_clock.h"
#include "fw_common.h"
#include "fw_icons.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <stdio.h>

static const char *TAG = "app.chess_clock";

#define US_PER_SEC 1000000
static const uint8_t PRESET_MINUTES[] = {1, 3, 5, 10, 15};
static size_t s_preset = 2;

/* 对局独立于界面，换主题重建控件时保留双方用时。 */
static enum { READY, RUNNING, PAUSED, FLAGGED } s_phase;
static unsigned s_turn;
static int64_t s_remaining_us[2];
static int64_t s_last_us;

static bool s_foreground;
static lv_timer_t *s_timer;
static lv_obj_t *s_face[2], *s_player[2], *s_time[2];
static lv_obj_t *s_run_btn, *s_preset_btn;
static char s_digits[2][16];

static void reset_game(void)
{
    s_phase = READY;
    s_turn = 0;
    s_remaining_us[0] = s_remaining_us[1] = (int64_t)PRESET_MINUTES[s_preset] * 60 * US_PER_SEC;
}

/* 用同一时间戳结算旧回合并开始新回合，保留尚未显示出来的零头。 */
static void charge_turn(int64_t now)
{
    int64_t left = s_remaining_us[s_turn] - (now - s_last_us);
    s_last_us = now;
    s_remaining_us[s_turn] = left > 0 ? left : 0;
    if (left <= 0) s_phase = FLAGGED;
}

static void show_time(unsigned side)
{
    unsigned sec = (unsigned)((s_remaining_us[side] + US_PER_SEC - 1) / US_PER_SEC);
    snprintf(s_digits[side], sizeof(s_digits[side]), "%02u:%02u", sec / 60, sec % 60);
    lv_label_set_text_static(s_time[side], s_digits[side]);
}

static void schedule_refresh(void)
{
    if (s_phase != RUNNING) {
        lv_timer_pause(s_timer);
        return;
    }
    /* 只在下一个显示秒边界刷新，切换回合后按该方的余数重新安排。 */
    uint32_t us = (uint32_t)((s_remaining_us[s_turn] - 1) % US_PER_SEC) + 1;
    lv_timer_set_period(s_timer, (us + 999) / 1000);
    lv_timer_reset(s_timer);
    lv_timer_resume(s_timer);
}

static void show_game(void)
{
    for (unsigned side = 0; side < 2; side++) {
        const char *status = "";
        lv_color_t border = fw_theme_color_border();
        if (side == s_turn) {
            switch (s_phase) {
            case READY:   status = "  先手"; break;
            case RUNNING: status = "  换手"; border = fw_theme_color_accent(); break;
            case PAUSED:  status = "  已暂停"; break;
            case FLAGGED: status = "  超时"; border = fw_theme_color_error(); break;
            }
        }
        lv_label_set_text_fmt(s_player[side], "%s%s", side == 0 ? "白方" : "黑方", status);
        lv_obj_set_style_border_color(s_face[side], border, 0);
        lv_obj_set_clickable(s_face[side], s_phase == RUNNING && side == s_turn);
        show_time(side);
    }

    const char *action = s_phase == RUNNING ? "暂停" : (s_phase == PAUSED ? "继续" : "开始");
    lv_label_set_text(lv_obj_get_child(s_run_btn, 1), action);
    lv_image_set_src(lv_obj_get_child(s_run_btn, 0),
                     s_phase == RUNNING ? &icon_ui_pause : &icon_ui_play);
    lv_obj_set_disabled(s_run_btn, s_phase == FLAGGED);
    lv_obj_set_disabled(s_preset_btn, s_phase == RUNNING || s_phase == PAUSED);
    lv_label_set_text_fmt(lv_obj_get_child(s_preset_btn, 1), "%u 分", (unsigned)PRESET_MINUTES[s_preset]);
    schedule_refresh();
}

static void refresh_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_foreground || s_phase != RUNNING) return;
    charge_turn(esp_timer_get_time());
    if (s_phase == FLAGGED) {
        show_game();
    } else {
        show_time(s_turn);
        schedule_refresh();
    }
}

static void handoff_cb(lv_event_t *e)
{
    if (!s_foreground || s_phase != RUNNING || lv_event_get_current_target(e) != s_face[s_turn]) return;
    charge_turn(esp_timer_get_time());
    if (s_phase == RUNNING) s_turn = 1 - s_turn;
    show_game();
}

static void run_cb(lv_event_t *e)
{
    (void)e;
    if (!s_foreground || s_phase == FLAGGED) return;
    int64_t now = esp_timer_get_time();
    if (s_phase == RUNNING) {
        charge_turn(now);
        if (s_phase == RUNNING) s_phase = PAUSED;
    } else {
        s_last_us = now;
        s_phase = RUNNING;
    }
    show_game();
}

static void preset_cb(lv_event_t *e)
{
    (void)e;
    if (!s_foreground || (s_phase != READY && s_phase != FLAGGED)) return;
    s_preset = (s_preset + 1) % (sizeof(PRESET_MINUTES) / sizeof(PRESET_MINUTES[0]));
    reset_game();
    show_game();
}

static void reset_cb(lv_event_t *e)
{
    (void)e;
    if (!s_foreground) return;
    reset_game();
    show_game();
}

static void *chess_clock_on_create(void)
{
    /* 管理器在持有 LVGL 锁时调用所有生命周期回调。 */
    s_timer = lv_timer_create(refresh_cb, 1000, NULL);
    if (s_timer == NULL) {
        ESP_LOGE(TAG, "cannot allocate refresh timer");
        return NULL;
    }
    lv_timer_pause(s_timer);
    if (s_phase == READY) reset_game();

    lv_obj_t *body;
    lv_obj_t *root = fw_ui_page(&body);
    lv_obj_set_scrollable(body, false);
    for (unsigned side = 0; side < 2; side++) {
        lv_obj_t *face = fw_ui_card(body, 64);
        s_face[side] = face;
        lv_obj_set_style_border_width(face, 2, 0);
        lv_obj_add_event_cb(face, handoff_cb, LV_EVENT_SHORT_CLICKED, NULL);
        s_player[side] = lv_label_create(face);
        lv_obj_set_style_text_font(s_player[side], fw_asset_font_cn_large(), 0);
        lv_obj_set_style_text_color(s_player[side], fw_theme_color_text_primary(), 0);
        lv_obj_align(s_player[side], LV_ALIGN_LEFT_MID, 0, 0);
        s_time[side] = lv_label_create(face);
        lv_obj_set_style_text_font(s_time[side], fw_asset_font_32(), 0);
        lv_obj_set_style_text_color(s_time[side], fw_theme_color_text_primary(), 0);
        lv_obj_align(s_time[side], LV_ALIGN_RIGHT_MID, 0, 0);
    }

    lv_obj_t *bar = lv_obj_create(body);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, lv_pct(100), 44);
    lv_obj_set_scrollable(bar, false);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(bar, 8, 0);
    s_preset_btn = fw_ui_action_btn(bar, &icon_ui_clock, "", 0, preset_cb, NULL);
    s_run_btn = fw_ui_action_btn(bar, &icon_ui_play, "开始", 0, run_cb, NULL);
    fw_ui_action_btn(bar, &icon_ui_refresh, "复位", 0, reset_cb, NULL);
    return root;
}

static void chess_clock_on_resume(void *ctx)
{
    (void)ctx;
    if (s_foreground) return;
    s_foreground = true;
    if (s_phase == RUNNING) charge_turn(esp_timer_get_time());
    show_game();
}

static void chess_clock_on_pause(void *ctx)
{
    (void)ctx;
    s_foreground = false;
    lv_timer_pause(s_timer);
    if (s_phase == RUNNING && !fw_app_mgr_is_foreground("ChessClock")) {
        charge_turn(esp_timer_get_time());
        if (s_phase == RUNNING) s_phase = PAUSED;
    }
}

static void chess_clock_on_destroy(void *ctx)
{
    s_foreground = false;
    lv_timer_delete(s_timer);
    s_timer = NULL;
    lv_obj_delete(ctx);
}

const fw_app_desc_t app_chess_clock_desc = {
    .name = "ChessClock",
    .title = "对弈钟",
    .icon = &icon_home_stopwatch,
    .on_create = chess_clock_on_create,
    .on_start = chess_clock_on_resume,
    .on_resume = chess_clock_on_resume,
    .on_pause = chess_clock_on_pause,
    .on_destroy = chess_clock_on_destroy,
    .release_on_pause = true,
};
