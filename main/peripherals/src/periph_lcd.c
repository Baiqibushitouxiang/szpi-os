/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Peripherals - LCD（LVGL display 集成 + 亮度控制）
 *
 * 职责：
 *   - 基于 drv_st7789 输出的 panel / io handle 初始化 LVGL display
 *   - 背光亮度控制（亮度的持久化由 Services 层 svc_power 负责）
 *
 * 说明：LCD 面板的硬件初始化由 Drivers 层 bsp_init() 完成，
 *       本模块只负责 LVGL 集成与业务级亮度接口。
 */

#include "periph_common.h"
#include "drv_common.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_lvgl_port.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_io.h"
#include "esp_attr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>
#if defined(SZPI_DISPLAY_CHECK) || defined(SZPI_CAM_PRESENT_CHECK)
#include <stdatomic.h>
#endif
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
#include "esp_memory_utils.h"
#include "esp_cache.h"
#include "esp_system.h"
#include "freertos/task.h"
#endif

static const char *TAG = "periph.lcd";

#define PERIPH_LCD_DEFAULT_BRIGHTNESS 80
/* 亮度下限：亮度百分比直接映射成 LEDC duty，0 就是背光全灭（黑屏）。熄屏走的是
 * periph_lcd_set_backlight(false) 那条路，所以亮度本身给一个最小可见值，
 * 免得把滑块拖到 0 之后看不见界面（NVS 里存过 0 的老值也会在这里被抬起来）。 */
#define PERIPH_LCD_MIN_BRIGHTNESS     10

static bool s_initialized = false;
static uint8_t s_brightness = PERIPH_LCD_DEFAULT_BRIGHTNESS;
static lv_display_t *s_disp = NULL;
static esp_lcd_panel_handle_t s_panel = NULL;
static esp_lcd_panel_io_handle_t s_io;
static DMA_ATTR uint16_t s_transfer[DRV_LCD_H_RES * 8];
static periph_lcd_stats_t s_stats;
static bool s_transfer_pending;
static StaticSemaphore_t s_transfer_done_storage;
static SemaphoreHandle_t s_transfer_done;

/* 每次 tx_color 最多使用 5120 字节，小于 SPI 的单笔上限，按序各归还一个完成令牌。
 * 计数上限按整屏逐像素发送预留，也覆盖诊断路径；回收整个队列后才清掉余量。 */
static bool IRAM_ATTR transfer_done_cb(esp_lcd_panel_io_handle_t io,
                                     esp_lcd_panel_io_event_data_t *event, void *user)
{
    (void)io;
    (void)event;
    (void)user;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_transfer_done, &woken);
    /* 当前 SPI 驱动忽略回调返回值，在这里主动唤醒等待槽的 LVGL 任务。 */
    if (woken == pdTRUE) portYIELD_FROM_ISR();
    return woken == pdTRUE;
}

/* 回收失败时保留标记，下次刷新先回收，防止覆盖 SPI 仍在读取的数据。 */
static esp_err_t wait_transfer(void)
{
    if (!s_transfer_pending) return ESP_OK;
    esp_err_t err = esp_lcd_panel_io_tx_param(s_io, -1, NULL, 0);
    if (err == ESP_OK) {
        s_transfer_pending = false;
        /* SDK 已回收全部描述符，此后没有迟到的完成回调。 */
        if (s_transfer_done) while (xSemaphoreTake(s_transfer_done, 0) == pdTRUE) {}
    }
    return err;
}

#ifdef SZPI_DISPLAY_CHECK
static atomic_uint s_mode = 1;
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
enum { DIRECT_BUSY = 1u, CAMERA_ACTIVE = 2u, DIRECT_TIMEOUT_US = 1000000 };
static atomic_uint s_dma_users;
static esp_timer_handle_t s_direct_timer;

static void direct_timeout(void *arg)
{
    (void)arg;
    esp_system_abort("display check: experimental PSRAM TX timed out with LVGL buffer on loan");
}

esp_err_t periph_lcd_bench_camera_begin(void)
{
    atomic_fetch_or(&s_dma_users, CAMERA_ACTIVE);
    unsigned experimental = 2;
    atomic_compare_exchange_strong(&s_mode, &experimental, 1);
    int64_t deadline = esp_timer_get_time() + DIRECT_TIMEOUT_US;
    while (atomic_load(&s_dma_users) & DIRECT_BUSY) {
        if (esp_timer_get_time() >= deadline) {
            atomic_fetch_and(&s_dma_users, ~CAMERA_ACTIVE);
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
    return ESP_OK;
}

void periph_lcd_bench_camera_end(void)
{
    atomic_fetch_and(&s_dma_users, ~CAMERA_ACTIVE);
}
#endif

esp_err_t periph_lcd_set_bench_mode(unsigned mode)
{
    if (mode > 2) return ESP_ERR_INVALID_ARG;
    if (mode == 2) {
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
        if (atomic_load(&s_dma_users) & CAMERA_ACTIVE) return ESP_ERR_INVALID_STATE;
        ESP_LOGW(TAG, "experimental PSRAM TX enabled for display check");
#else
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
    atomic_store(&s_mode, mode);
    return ESP_OK;
}
#endif

#if defined(SZPI_DISPLAY_EXPERIMENTAL_DIRECT) && !defined(SZPI_CAM_PRESENT_CHECK)
/* S3 的外部 GDMA 最大突发为 64 字节。4092 字节的 SDK 描述符边界不按 64 对齐。 */
#define LCD_DIRECT_ALIGN 64u
#define LCD_DIRECT_CHUNK 4032u
#define LCD_DIRECT_MIN   8192u

static bool direct_eligible(const uint8_t *p, size_t bytes)
{
    if (bytes < LCD_DIRECT_MIN || !esp_ptr_external_ram(p) || !esp_ptr_dma_ext_capable(p) ||
        !esp_ptr_dma_ext_capable(p + bytes - 1)) return false;
    size_t line = esp_cache_get_line_size_by_addr(p);
    return line && LCD_DIRECT_ALIGN % line == 0 && (((uintptr_t)p | bytes) % LCD_DIRECT_ALIGN) == 0;
}

static esp_err_t flush_direct(const lv_area_t *area, const uint8_t *p, size_t bytes)
{
    /* IDF 的 SPI 排队和回收使用 portMAX_DELAY，由独立定时器任务兜底。 */
    esp_err_t err = esp_timer_start_once(s_direct_timer, DIRECT_TIMEOUT_US);
    if (err != ESP_OK) return err;
    err = drv_st7789_begin_window(area->x1, area->y1, area->x2, area->y2);
    while (bytes && err == ESP_OK) {
        size_t chunk = bytes < LCD_DIRECT_CHUNK ? bytes : LCD_DIRECT_CHUNK;
        err = esp_lcd_panel_io_tx_color(s_io, -1, p, chunk);
        if (err == ESP_OK) {
            s_transfer_pending = true;
        }
        p += chunk;
        bytes -= chunk;
    }
    if (err != ESP_OK || wait_transfer() != ESP_OK)
        esp_system_abort("display check: experimental PSRAM TX failed; DMA ownership uncertain");
    if (esp_timer_stop(s_direct_timer) != ESP_OK)
        esp_system_abort("display check: experimental PSRAM TX deadline expired");
    return ESP_OK;
}
#endif

static esp_err_t flush_window(const lv_area_t *area, const uint8_t *pixels, uint32_t *copy_us,
                              bool full_slot)
{
    esp_err_t err = drv_st7789_begin_window(area->x1, area->y1, area->x2, area->y2);
    if (err != ESP_OK) return err;

    size_t left = (size_t)lv_area_get_width(area) * lv_area_get_height(area) * sizeof(uint16_t);
    const size_t slot_bytes = full_slot || left <= sizeof(s_transfer) ? sizeof(s_transfer) : sizeof(s_transfer) / 2;
    const unsigned slots = (unsigned)(sizeof(s_transfer) / slot_bytes);
    unsigned sent = 0, reclaimed = 0;
    while (left) {
        if (sent - reclaimed == slots) {
            /* FIFO 中最早的一笔完成后，仅复用它的槽，保留另一笔正在进行的 DMA。 */
            if (xSemaphoreTake(s_transfer_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
                err = ESP_ERR_TIMEOUT;
                break;
            }
            ++reclaimed;
        }
        size_t bytes = left < slot_bytes ? left : slot_bytes;
        uint8_t *slot = (uint8_t *)s_transfer + (sent % slots) * slot_bytes;
        int64_t start = esp_timer_get_time();
        memcpy(slot, pixels, bytes);
        *copy_us += (uint32_t)(esp_timer_get_time() - start);
        err = esp_lcd_panel_io_tx_color(s_io, -1, slot, bytes);
        if (err != ESP_OK) break;
        s_transfer_pending = true;
        ++sent;
        pixels += bytes;
        left -= bytes;
    }
    /* 错误和超时也先回收；失败时保留 pending，后续刷新不得覆盖 DMA 缓冲。 */
    esp_err_t drained = wait_transfer();
    return drained == ESP_OK ? err : drained;
}

#ifdef SZPI_PLATFORM_CHECK
/* 调用方持有 LVGL 锁；0 行表示整矩形。默认参数使用日常送屏路径。 */
static unsigned s_band_rows;
static bool s_bottom_first, s_full_slot;

esp_err_t szpi_lcd_screen_load_config(unsigned rows, bool bottom_first, bool full_slot)
{
    if (rows > DRV_LCD_V_RES || (!rows && bottom_first)) return ESP_ERR_INVALID_ARG;
    s_band_rows = rows;
    s_bottom_first = bottom_first;
    s_full_slot = full_slot;
    return ESP_OK;
}

static esp_err_t flush_bands(const lv_area_t *area, const uint8_t *pixels, uint32_t *copy_us)
{
    int height = lv_area_get_height(area), rows = (int)s_band_rows;
    int bands = (height + rows - 1) / rows;
    size_t stride = (size_t)lv_area_get_width(area) * sizeof(*s_transfer);
    for (int i = 0; i < bands; ++i) {
        int y = (s_bottom_first ? bands - 1 - i : i) * rows;
        lv_area_t band = *area;
        band.y1 += y;
        if (height - y > rows) band.y2 = band.y1 + rows - 1;
        esp_err_t err = flush_window(&band, pixels + y * stride, copy_us, s_full_slot);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}
#endif

periph_lcd_stats_t periph_lcd_get_stats(void)
{
    return s_stats;
}

/* 全屏清色（仅供 LVGL 接管前使用，定义在后面） */
static esp_err_t periph_lcd_clear(void);

#ifdef SZPI_CAM_PRESENT_CHECK
static atomic_int s_column_direction;

void szpi_lcd_bench_columns(int direction)
{
    atomic_store(&s_column_direction, direction == 1 || direction == -1 ? direction : 0);
}

static esp_err_t flush_columns(const lv_area_t *area, const uint8_t *pixels, int direction, uint32_t *copy_us)
{
    enum { COLUMN_WIDTH = 32 };
    const int width = lv_area_get_width(area), height = lv_area_get_height(area);
    const int columns = (width + COLUMN_WIDTH - 1) / COLUMN_WIDTH;
    const size_t slot_bytes = sizeof(s_transfer) / 2;
    for (int i = 0; i < columns; ++i) {
        /* 两种方向使用相同的分区；最右侧的尾条也始终写回其原坐标。 */
        int x = (direction > 0 ? i : columns - 1 - i) * COLUMN_WIDTH;
        int w = width - x < COLUMN_WIDTH ? width - x : COLUMN_WIDTH;
        size_t row_bytes = w * sizeof(*s_transfer);
        int rows_per_slot = slot_bytes / row_bytes;
        esp_err_t err = drv_st7789_begin_window(area->x1 + x, area->y1, area->x1 + x + w - 1, area->y2);
        if (err != ESP_OK) return err;

        for (int y = 0; y < height;) {
            for (int slot = 0; slot < 2 && y < height; ++slot) {
                int rows = height - y < rows_per_slot ? height - y : rows_per_slot;
                uint8_t *dst = (uint8_t *)s_transfer + slot * slot_bytes;
                int64_t start = esp_timer_get_time();
                for (int r = 0; r < rows; ++r) {
                    size_t pixel = (size_t)(y + r) * width + x;
                    memcpy(dst + r * row_bytes, pixels + pixel * sizeof(*s_transfer), row_bytes);
                }
                *copy_us += (uint32_t)(esp_timer_get_time() - start);
                err = esp_lcd_panel_io_tx_color(s_io, -1, dst, rows * row_bytes);
                if (err != ESP_OK) break;
                s_transfer_pending = true;
                y += rows;
            }
            /* 第二笔入队失败时也要回收第一笔；成功回收后才复用或换窗。 */
            esp_err_t drained = wait_transfer();
            if (drained != ESP_OK) return drained;
            if (err != ESP_OK) return err;
        }
    }
    return ESP_OK;
}
#elif defined(SZPI_DISPLAY_CHECK)
static esp_err_t flush_stripes(const lv_area_t *area, const uint8_t *px_map, uint32_t *copy_us)
{
    const int width = lv_area_get_width(area);
    const int max_rows = (sizeof(s_transfer) / sizeof(*s_transfer)) / width;
    esp_err_t err = ESP_OK;
    for (int y = area->y1; err == ESP_OK && y <= area->y2;) {
        int rows = area->y2 - y + 1;
        if (rows > max_rows) rows = max_rows;
        size_t bytes = (size_t)rows * width * sizeof(*s_transfer);
        int64_t copy_start = esp_timer_get_time();
        memcpy(s_transfer, px_map, bytes);
        *copy_us += (uint32_t)(esp_timer_get_time() - copy_start);
        err = esp_lcd_panel_draw_bitmap(s_panel, area->x1, y, area->x2 + 1, y + rows, s_transfer);
        if (err == ESP_OK) {
            s_transfer_pending = true;
            err = wait_transfer();
        }
        y += rows;
        px_map += bytes;
    }
    return err;
}
#endif

static esp_err_t flush_area(const lv_area_t *area, const uint8_t *pixels, uint32_t *copy_us)
{
#ifdef SZPI_PLATFORM_CHECK
    if (s_band_rows) return flush_bands(area, pixels, copy_us);
    return flush_window(area, pixels, copy_us, s_full_slot);
#elif defined(SZPI_CAM_PRESENT_CHECK)
    int direction = atomic_load(&s_column_direction);
    if (direction && lv_area_get_width(area) >= DRV_LCD_H_RES / 2 && lv_area_get_height(area) >= DRV_LCD_V_RES / 2)
        return flush_columns(area, pixels, direction, copy_us);
#elif defined(SZPI_DISPLAY_CHECK)
    unsigned mode = atomic_load(&s_mode);
    if (mode == 0) return flush_stripes(area, pixels, copy_us);
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
    if (mode == 2) {
        size_t bytes = (size_t)lv_area_get_width(area) * lv_area_get_height(area) * sizeof(uint16_t);
        unsigned idle = 0;
        if (direct_eligible(pixels, bytes) && atomic_compare_exchange_strong(&s_dma_users, &idle, DIRECT_BUSY)) {
            esp_err_t err = flush_direct(area, pixels, bytes);
            atomic_fetch_and(&s_dma_users, ~DIRECT_BUSY);
            if (err == ESP_OK) ++s_stats.direct_hits;
            return err;
        }
        ++s_stats.direct_fallbacks;
    }
#endif
#endif
    return flush_window(area, pixels, copy_us, false);
}

static void periph_lcd_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    uint32_t copy_us = 0;
    int64_t start = esp_timer_get_time();
    esp_err_t err = wait_transfer();
    if (err == ESP_OK) err = flush_area(area, px_map, &copy_us);
    uint32_t spi_us = (uint32_t)(esp_timer_get_time() - start) - copy_us;
    if (err != ESP_OK) {
        ++s_stats.failures;
        ESP_LOGE(TAG, "flush failed: %s at (%d,%d)", esp_err_to_name(err), (int)area->x1, (int)area->y1);
    }
    if (copy_us > s_stats.max_copy_us) s_stats.max_copy_us = copy_us;
    if (spi_us > s_stats.max_spi_us) s_stats.max_spi_us = spi_us;
    lv_display_flush_ready(disp);
}

esp_err_t periph_lcd_init(void)
{
    if (s_initialized) return ESP_OK;

    /* 1. 取 Drivers 层已初始化的 panel / io handle */
    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_panel_io_handle_t io = NULL;
    ESP_RETURN_ON_ERROR(drv_st7789_get_panel_handle(&panel), TAG, "LCD panel not initialized");
    ESP_RETURN_ON_ERROR(drv_st7789_get_io_handle(&io), TAG, "LCD io not initialized");
    s_panel = panel;
    s_io = io;
    /* 清屏 DMA 必须在注册 LVGL 完成回调前结束，避免它误归还第一帧。 */
    ESP_RETURN_ON_ERROR(periph_lcd_clear(), TAG, "panel clear failed");
    if (!s_transfer_done) {
        s_transfer_done = xSemaphoreCreateCountingStatic(DRV_LCD_H_RES * DRV_LCD_V_RES, 0,
                                                        &s_transfer_done_storage);
        if (!s_transfer_done) return ESP_ERR_NO_MEM;
    }

    /* 每个失效矩形先画完整，再由 SPI 连续传输；小区域刷新仍只传变化的像素。 */
    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_cfg.task_stack = 14 * 1024;
    ESP_RETURN_ON_ERROR(lvgl_port_init(&lvgl_cfg), TAG, "lvgl_port_init failed");

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io,
        .panel_handle = panel,
        .buffer_size = DRV_LCD_H_RES * DRV_LCD_V_RES,
        .double_buffer = false,
        .hres = DRV_LCD_H_RES,
        .vres = DRV_LCD_V_RES,
        .monochrome = false,
        .rotation = {
            .swap_xy = true,
            .mirror_x = true,
            .mirror_y = false,
        },
        .flags = {
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
            /* esp_lvgl_port 在现有单块 PSRAM 帧缓冲的分配上附加 DMA 对齐。 */
            .buff_dma = true,
#else
            .buff_dma = false,
#endif
            .buff_spiram = true,
        },
    };

    lvgl_port_lock(0);
    s_disp = lvgl_port_add_disp(&disp_cfg);
    if (s_disp == NULL) {
        lvgl_port_unlock();
        return ESP_ERR_NO_MEM;
    }
    /* 分段完成不代表整个 LVGL 矩形完成，由 flush 回调在最后统一归还。 */
    const esp_lcd_panel_io_callbacks_t callbacks = {.on_color_trans_done = transfer_done_cb};
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
    const esp_timer_create_args_t timer_args = {.callback = direct_timeout, .name = "lcd_direct"};
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_direct_timer));
#endif
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(io, &callbacks, NULL));
    lv_display_set_flush_cb(s_disp, periph_lcd_flush_cb);
    lv_obj_set_style_bg_color(lv_screen_active(), lv_color_black(), 0);
    lvgl_port_unlock();

    /* 4. 背光：先用默认亮度点亮，Services 层会随后套用持久化的值 */
    drv_ledc_set_brightness(s_brightness);

    s_initialized = true;
    ESP_LOGI(TAG, "initialized, brightness=%d, %ux%u", s_brightness,
             DRV_LCD_H_RES, DRV_LCD_V_RES);
    return ESP_OK;
}

lv_display_t *periph_lcd_get_disp(void)
{
    return s_disp;
}

esp_err_t periph_lcd_set_brightness(uint8_t percent)
{
    if (percent > 100) percent = 100;
    if (percent < PERIPH_LCD_MIN_BRIGHTNESS) percent = PERIPH_LCD_MIN_BRIGHTNESS;
    s_brightness = percent;
    return drv_ledc_set_brightness(percent);
}

uint8_t periph_lcd_get_brightness(void)
{
    return s_brightness;
}

esp_err_t periph_lcd_set_backlight(bool on)
{
    return drv_ledc_set_brightness(on ? s_brightness : 0);
}

static esp_err_t clear_rows(void)
{
    esp_err_t err = ESP_OK;
    for (int y = 0; y < DRV_LCD_V_RES; ++y) {
        err = esp_lcd_panel_draw_bitmap(s_panel, 0, y, DRV_LCD_H_RES, y + 1, s_transfer);
        if (err != ESP_OK) break;
        s_transfer_pending = true;
    }
    esp_err_t drained = wait_transfer();
    return drained == ESP_OK ? err : drained;
}

static esp_err_t periph_lcd_clear(void)
{
    ESP_RETURN_ON_ERROR(wait_transfer(), TAG, "previous clear still pending");
    memset(s_transfer, 0, sizeof(s_transfer));
#ifdef SZPI_PLATFORM_CHECK
    int64_t old_start = esp_timer_get_time();
    esp_err_t old_err = clear_rows();
    ESP_LOGI(TAG, "boot_clear rows_us=%lld result=%s", (long long)(esp_timer_get_time() - old_start),
             esp_err_to_name(old_err));
    if (old_err != ESP_OK) return old_err;
#endif
    int64_t start = esp_timer_get_time();
    esp_err_t err = drv_st7789_begin_window(0, 0, DRV_LCD_H_RES - 1, DRV_LCD_V_RES - 1);
    /* 直至整个队列回收，同一块内部 DMA 缓冲保持全黑，允许多笔事务引用它。 */
    size_t left = (size_t)DRV_LCD_H_RES * DRV_LCD_V_RES * sizeof(*s_transfer);
    while (err == ESP_OK && left) {
        size_t bytes = left < sizeof(s_transfer) ? left : sizeof(s_transfer);
        err = esp_lcd_panel_io_tx_color(s_io, -1, s_transfer, bytes);
        if (err == ESP_OK) {
            s_transfer_pending = true;
            left -= bytes;
        }
    }
    ESP_RETURN_ON_ERROR(wait_transfer(), TAG, "boot_clear window drain failed");
    ESP_LOGI(TAG, "boot_clear window_us=%lld result=%s", (long long)(esp_timer_get_time() - start),
             esp_err_to_name(err));
    if (err == ESP_OK) return ESP_OK;

    ESP_LOGW(TAG, "boot_clear retrying all rows");
    err = clear_rows();
    ESP_LOGI(TAG, "boot_clear fallback_total_us=%lld result=%s", (long long)(esp_timer_get_time() - start),
             esp_err_to_name(err));
    return err;
}
