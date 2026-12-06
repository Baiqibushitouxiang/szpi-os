/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Peripherals - 触摸（FT6336 单点采样，LVGL 定向事件投递）
 *
 * 设计：本模块是触摸设备的唯一轮询者。
 *   - 扫描任务保留按下、抬起和折返点，单调移动只交付最新位置。
 *   - LVGL 任务按队列顺序逐个读本设备，按住时由 LVGL 的读定时器处理长按和重复。
 * 这样避免了 LVGL 与触摸任务并发读取同一设备导致丢点。
 *
 * FT6336 为单点触摸；本层不解释系统手势。
 */

#include "periph_common.h"
#include "drv_common.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "esp_lcd_touch.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "periph.touch";

#define TOUCH_SCAN_PERIOD_MS   10
#define LONG_PRESS_TIME_MS     500
#define TOUCH_QUEUE_CAPACITY   32

static esp_lcd_touch_handle_t s_touch = NULL;
static lv_indev_t *s_indev = NULL;
static TaskHandle_t s_task_handle = NULL;
static SemaphoreHandle_t s_mutex = NULL;
typedef enum { DOWN, MOVE, UP, CANCEL } touch_kind_t;
typedef struct {
    periph_touch_point_t point;
    touch_kind_t kind;
    uint32_t tick;
    int64_t us;
} touch_sample_t;

static touch_sample_t s_queue[TOUCH_QUEUE_CAPACITY], s_last, s_delivered;
static unsigned s_head, s_count;
static int s_dx, s_dy;
static bool s_drop_gesture, s_armed, s_sync_release;
static lv_timer_t *s_dispatch_timer;
static periph_touch_stats_t s_stats;

static periph_touch_cb_t s_cb = NULL;
static void *s_user_data = NULL;
static int64_t s_consumed_us;
/* 仅由持 LVGL 锁的代码访问，不占用扫描任务的活动检测回调。 */
static periph_touch_sample_filter_t s_filter;
static void *s_filter_user;

/* 以下队列操作在 s_mutex 内完成。满队列无法还原手势，取消到下一次真实抬手。 */
static void cancel_locked(void)
{
    s_head = s_count = 0;
    if (s_delivered.point.pressed) {
        touch_sample_t cancel = s_delivered;
        cancel.kind = CANCEL;
        cancel.point.pressed = false;
        cancel.us = esp_timer_get_time();
        cancel.tick = lv_tick_get();
        s_queue[s_count++] = cancel;
    }
    ++s_stats.cancellations;
}

static void enqueue_locked(touch_sample_t sample)
{
    if (sample.kind == DOWN) s_dx = s_dy = 0;
    if (sample.kind == MOVE) {
        int dx = (int)sample.point.x - s_last.point.x;
        int dy = (int)sample.point.y - s_last.point.y;
        bool turn = (dx && s_dx && (dx < 0) != (s_dx < 0)) ||
                    (dy && s_dy && (dy < 0) != (s_dy < 0));
        if (dx) s_dx = dx;
        if (dy) s_dy = dy;
        if (s_count && !turn) {
            unsigned tail = (s_head + s_count - 1) % TOUCH_QUEUE_CAPACITY;
            if (s_queue[tail].kind == MOVE) {
                s_queue[tail] = sample;
                ++s_stats.coalesced;
                return;
            }
        }
    }
    if (s_count == TOUCH_QUEUE_CAPACITY) {
        ++s_stats.overflows;
        cancel_locked();
        s_drop_gesture = sample.point.pressed;
        return;
    }
    s_queue[(s_head + s_count++) % TOUCH_QUEUE_CAPACITY] = sample;
    if (s_count > s_stats.high_water) s_stats.high_water = s_count;
}

static void touch_indev_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool cancel = false;
    bool fresh = false;
    if (s_sync_release || s_count) {
        if (s_sync_release) {
            /* reset 保留 prev_state；下一次读时先同步释放，再读队列里的真实按下。 */
            s_delivered.kind = CANCEL;
            s_delivered.point.pressed = false;
            s_delivered.tick = lv_tick_get();
            s_delivered.us = esp_timer_get_time();
            s_sync_release = false;
        } else {
            s_delivered = s_queue[s_head];
            s_head = (s_head + 1) % TOUCH_QUEUE_CAPACITY;
            --s_count;
        }
        fresh = true;
        ++s_stats.dispatched;
        s_stats.last_latency_us = esp_timer_get_time() - s_delivered.us;
        if (s_stats.last_latency_us > s_stats.max_latency_us)
            s_stats.max_latency_us = s_stats.last_latency_us;
        cancel = s_delivered.kind == CANCEL;
    } else if (s_delivered.point.pressed && !s_drop_gesture) {
        /* 长按读沿用最近一次成功采样的时间；失败读不推进手势时钟。 */
        s_delivered = s_last;
    }
    data->point.x = s_delivered.point.x;
    data->point.y = s_delivered.point.y;
    data->state = s_delivered.point.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->timestamp = s_delivered.tick;
    if (s_delivered.point.pressed) s_consumed_us = s_delivered.us;
    const touch_sample_t sample = s_delivered;
    xSemaphoreGive(s_mutex);
    if (s_filter && (fresh || sample.point.pressed)) {
        const periph_touch_sample_kind_t kinds[] = {
            PERIPH_TOUCH_SAMPLE_DOWN, PERIPH_TOUCH_SAMPLE_MOVE,
            PERIPH_TOUCH_SAMPLE_UP, PERIPH_TOUCH_SAMPLE_CANCEL,
        };
        periph_touch_sample_kind_t kind = fresh ? kinds[sample.kind] : PERIPH_TOUCH_SAMPLE_MOVE;
        /* 不在数据锁内调用上层；返回释放配合 wait_release，令原控件收到 PRESS_LOST。 */
        if (s_filter(kind, &sample.point, sample.tick, s_filter_user)) {
            cancel = true;
            data->state = LV_INDEV_STATE_RELEASED;
        }
    }
    if (cancel) lv_indev_wait_release(indev);
}

static void dispatch_pending(lv_timer_t *timer)
{
    lv_timer_pause(timer);
    for (unsigned i = 0; i < TOUCH_QUEUE_CAPACITY; ++i) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        bool pending = s_count != 0;
        uint32_t before = s_stats.dispatched;
        xSemaphoreGive(s_mutex);
        if (!pending) break;
        lv_indev_read(s_indev);  /* event 模式忽略 continue_reading */
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        bool read = before != s_stats.dispatched;
        if (!read) {
            /* LVGL 禁用或切屏时不调用 read_cb。清空旧输入并在锁外重置本指针。 */
            s_head = s_count = 0;
            s_sync_release |= s_delivered.point.pressed;
            s_delivered.point.pressed = false;
            ++s_stats.cancellations;
            if (s_last.point.pressed) s_drop_gesture = true;
        }
        xSemaphoreGive(s_mutex);
        if (!read) {
            if (s_filter) {
                const periph_touch_point_t point = {0};
                s_filter(PERIPH_TOUCH_SAMPLE_CANCEL, &point, lv_tick_get(), s_filter_user);
            }
            lv_timer_pause(lv_indev_get_read_timer(s_indev));
            lv_indev_reset(s_indev, NULL);
            break;
        }
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_armed = false;
    xSemaphoreGive(s_mutex);
}

static void kick_pending(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool pending = s_count && !s_armed;
    xSemaphoreGive(s_mutex);
    /* 先放数据锁再尝试 LVGL 锁；显示繁忙时下一次硬件采样后重试。 */
    if (!pending || !lvgl_port_lock(1)) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    pending = s_count && !s_armed;
    if (pending) {
        s_armed = true;
        ++s_stats.wakeups;
    }
    xSemaphoreGive(s_mutex);
    if (pending) {
        lv_timer_resume(s_dispatch_timer);
        lv_timer_ready(s_dispatch_timer);
        lvgl_port_task_wake(LVGL_PORT_EVENT_USER, NULL);
    }
    lvgl_port_unlock();
}

/* 显示刷新开始时取最近一次已被 LVGL 消费的真实触摸样本。 */
int64_t periph_touch_consumed_us(void)
{
    if (!s_mutex) return 0;
    int64_t result;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    result = s_consumed_us;
    xSemaphoreGive(s_mutex);
    return result;
}

periph_touch_stats_t periph_touch_get_stats(void)
{
    if (!s_mutex) return (periph_touch_stats_t){0};
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    periph_touch_stats_t stats = s_stats;
    xSemaphoreGive(s_mutex);
    return stats;
}

static bool publish_sample(periph_touch_point_t pt, bool interrupted)
{
    touch_sample_t sample = {.point = pt, .us = esp_timer_get_time(), .tick = lv_tick_get()};
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool suppressed = s_drop_gesture || interrupted;
    if (interrupted) {
        if (s_last.point.pressed && !s_drop_gesture) {
            cancel_locked();
            s_drop_gesture = true;
        }
    } else {
        if (s_drop_gesture) {
            if (!pt.pressed && s_last.point.pressed) s_drop_gesture = false;
        } else if (pt.pressed != s_last.point.pressed) {
            /* 队列积压期间长按后抬手，先交付最后的真实按住时间。 */
            if (!pt.pressed && s_last.us > s_delivered.us &&
                s_last.kind == MOVE && (!s_count ||
                s_queue[(s_head + s_count - 1) % TOUCH_QUEUE_CAPACITY].us != s_last.us)) {
                enqueue_locked(s_last);
            }
            sample.kind = pt.pressed ? DOWN : UP;
            if (!s_drop_gesture) enqueue_locked(sample);
            suppressed |= s_drop_gesture;
            if (!pt.pressed) s_drop_gesture = false;
        } else if (pt.pressed) {
            sample.kind = MOVE;
            if (pt.x != s_last.point.x || pt.y != s_last.point.y) enqueue_locked(sample);
        }
        s_last = sample;
    }
    suppressed |= s_drop_gesture;
    xSemaphoreGive(s_mutex);
    kick_pending();
    return suppressed;
}

static void touch_scan_task(void *arg)
{
    (void)arg;

    bool was_pressed = false;
    bool long_sent = false;
    uint64_t press_start = 0;
    uint16_t last_x = 0, last_y = 0;
    unsigned failures = 0;
    bool wait_release = false;
    bool suppress_tap = false;

    while (true) {
        esp_lcd_touch_point_data_t pts[1] = { 0 };
        uint8_t cnt = 0;

        if (s_touch != NULL) {
            esp_err_t rerr = esp_lcd_touch_read_data(s_touch);
            if (rerr == ESP_OK) rerr = esp_lcd_touch_get_data(s_touch, pts, &cnt, 1);
            if (rerr != ESP_OK) {
                if (failures < 3) ++failures;
                if (failures < 3) {
                    kick_pending();
                    vTaskDelay(pdMS_TO_TICKS(TOUCH_SCAN_PERIOD_MS));
                    continue;
                }
                if (!wait_release) ESP_LOGW(TAG, "touch stream interrupted: %s", esp_err_to_name(rerr));
                if (!wait_release) publish_sample((periph_touch_point_t){0}, true);
                wait_release = true;
                long_sent = true;
                cnt = 0;
            } else {
                failures = 0;
                if (!cnt) wait_release = false;
                if (wait_release) cnt = 0;
            }
        }
        if (cnt > 0) {
            last_x = pts[0].x;
            last_y = pts[0].y;
        }

        periph_touch_point_t pt = {
            .x = last_x,
            .y = last_y,
            .pressed = (cnt > 0),
        };

        if (!wait_release) suppress_tap |= publish_sample(pt, false);
        else kick_pending();

        uint64_t now_ms = esp_timer_get_time() / 1000;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        periph_touch_cb_t cb = s_cb;
        void *user = s_user_data;
        xSemaphoreGive(s_mutex);

        if (pt.pressed) {
            if (!was_pressed) {
                press_start = now_ms;
                long_sent = false;
                was_pressed = true;
                if (cb) cb(PERIPH_TOUCH_EVT_PRESS, &pt, user);
            } else if (!long_sent && (now_ms - press_start) >= LONG_PRESS_TIME_MS) {
                long_sent = true;
                if (!suppress_tap && cb) cb(PERIPH_TOUCH_EVT_LONG_PRESS, &pt, user);
            }
        } else if (was_pressed) {
            uint64_t dur = now_ms - press_start;
            was_pressed = false;
            if (cb) cb(PERIPH_TOUCH_EVT_RELEASE, &pt, user);

            /* 长按阈值内抬起才算点击 */
            if (!suppress_tap && !long_sent && dur < LONG_PRESS_TIME_MS && cb) {
                cb(PERIPH_TOUCH_EVT_TAP, &pt, user);
            }
        }
        if (!pt.pressed) suppress_tap = false;

        vTaskDelay(pdMS_TO_TICKS(TOUCH_SCAN_PERIOD_MS));
    }
}

esp_err_t periph_touch_init(void)
{
    if (s_task_handle != NULL) return ESP_OK;

    ESP_RETURN_ON_ERROR(drv_ft6336_get_touch_handle(&s_touch), TAG, "touch not initialized");

    /* 注册 LVGL input device（回调只读缓存）；先确认显示已就绪，再分配互斥量 */
    lv_display_t *disp = periph_lcd_get_disp();
    ESP_RETURN_ON_FALSE(disp != NULL, ESP_ERR_INVALID_STATE, TAG, "LCD display not ready");

    s_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");

    if (lvgl_port_lock(0)) {
        s_indev = lv_indev_create();
        if (s_indev && !lv_indev_get_read_timer(s_indev)) {
            lv_indev_delete(s_indev);
            s_indev = NULL;
        }
        if (s_indev != NULL) {
            lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
            lv_indev_set_read_cb(s_indev, touch_indev_read_cb);
            lv_indev_set_display(s_indev, disp);
            lv_timer_set_period(lv_indev_get_read_timer(s_indev), 15);
            lv_indev_set_mode(s_indev, LV_INDEV_MODE_EVENT);
            s_dispatch_timer = lv_timer_create(dispatch_pending, 1, NULL);
            if (s_dispatch_timer) lv_timer_pause(s_dispatch_timer);
            else {
                lv_indev_delete(s_indev);
                s_indev = NULL;
            }
        }
        lvgl_port_unlock();
    }
    if (!s_indev) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ret = xTaskCreatePinnedToCore(
        touch_scan_task,
        "touch_scan_task",
        4096,
        NULL,
        4,
        &s_task_handle,
        0);
    if (ret != pdPASS) {
        lvgl_port_lock(0);
        lv_timer_delete(s_dispatch_timer);
        lv_indev_delete(s_indev);
        s_dispatch_timer = NULL;
        s_indev = NULL;
        lvgl_port_unlock();
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "initialized");
    return ESP_OK;
}

esp_err_t periph_touch_register_callback(periph_touch_cb_t cb, void *user)
{
    if (s_mutex) xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_cb = cb;
    s_user_data = user;
    if (s_mutex) xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t periph_touch_set_sample_filter(periph_touch_sample_filter_t filter, void *user)
{
    if (!s_indev) return ESP_ERR_INVALID_STATE;
    lvgl_port_lock(0);
    if (s_filter) {
        const periph_touch_point_t point = {0};
        s_filter(PERIPH_TOUCH_SAMPLE_CANCEL, &point, lv_tick_get(), s_filter_user);
    }
    s_filter = filter;
    s_filter_user = user;
    lvgl_port_unlock();
    return ESP_OK;
}

esp_err_t periph_touch_drop_next_gesture(void)
{
    if (!s_mutex) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (!s_drop_gesture && (s_count || s_delivered.point.pressed)) cancel_locked();
    s_drop_gesture = true;
    xSemaphoreGive(s_mutex);
    kick_pending();
    return ESP_OK;
}
