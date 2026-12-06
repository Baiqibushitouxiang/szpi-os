#ifdef NDEBUG
#undef NDEBUG
#endif
#include "lcd_host.h"
#include <assert.h>
#include <setjmp.h>
#include <string.h>

#ifdef SZPI_PLATFORM_CHECK
esp_err_t szpi_lcd_screen_load_config(unsigned rows, bool bottom_first, bool full_slot);
#endif

static _Alignas(64) uint8_t source[320 * 240 * 2 + 64];
static uint8_t received[320 * 240 * 2];
static struct { const uint8_t *p; size_t size; uint64_t done_us; } pending[10];
static size_t used, count;
/* 虚拟时钟只量化调度空隙；复制与 SPI 耗时均为明确输入，未模拟板上耗时。 */
static bool model;
static unsigned copy_cost_us, drains;
static uint64_t now_us, wire_idle_us, last_done_us;
static bool immediate_irq, batch_irq, drop_irq, force_timeout, waiting;
static unsigned deferred_irqs, irq_count, yields, copied;
static void advance(uint64_t delta);
static unsigned ready, colors, windows, bitmap_calls, stage, direct_chunks;
static unsigned fail_at, fail_wait;
static bool boot = true, dma_ok = true;
static lv_area_t rect;
static flush_cb_t flush;
static esp_lcd_panel_io_callbacks_t callbacks;
static bool io_direct, draw_dma;
/* 两端哨兵包住模拟 GRAM，DMA 在回收时才读取源指针。 */
static uint8_t gram[sizeof(received) + 2];
static const void *boot_source;
static size_t gram_pos;
static unsigned row_calls, handoffs;
static bool reject_window, reject_last_row;

esp_err_t esp_lcd_new_panel_io_spi(esp_lcd_spi_bus_handle_t bus, const esp_lcd_panel_io_spi_config_t *cfg,
                                   esp_lcd_panel_io_handle_t *out)
{
    (void)bus;
    io_direct = cfg->flags.psram_dma_direct;
    assert(cfg->pclk_hz == 80000000);
    *out = (void *)1;
    return ESP_OK;
}

lv_display_t *lvgl_port_add_disp(const lvgl_port_display_cfg_t *cfg)
{
    assert(cfg->flags.buff_spiram);
    assert(!count && gram[0] == 0x5a && gram[sizeof(gram)-1] == 0x5a);
    for (size_t i = 1; i + 1 < sizeof(gram); ++i) assert(gram[i] == 0);
    ++handoffs;
    draw_dma = cfg->flags.buff_dma;
    return (lv_display_t *)3;
}

#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
static jmp_buf diagnostic_exit;
static const char *fault, *abort_reason;
static bool timer_armed, camera_fail;
static void (*timeout_cb)(void *);

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *timer)
{
    timeout_cb = args->callback;
    *timer = (void *)1;
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us)
{
    assert(t && !timer_armed && us == 1000000);
    timer_armed = true;
    return ESP_OK;
}
esp_err_t esp_timer_stop(esp_timer_handle_t t)
{
    assert(t && timer_armed);
    timer_armed = false;
    return ESP_OK;
}
void esp_system_abort(const char *reason)
{
    assert(fault && timer_armed);
    abort_reason = reason;
    longjmp(diagnostic_exit, 1);
}
const resolution_t resolution[] = {{320,240}, {640,480}, {1600,1200}};
esp_err_t drv_camera_init_preview(void)
{
    assert(periph_lcd_set_bench_mode(2) == ESP_ERR_INVALID_STATE);
    return camera_fail ? ESP_FAIL : ESP_OK;
}
esp_err_t drv_camera_init(pixformat_t fmt, framesize_t size)
{
    (void)fmt; (void)size;
    return drv_camera_init_preview();
}
esp_err_t drv_camera_deinit(void) { return ESP_OK; }
esp_err_t drv_camera_get_frame(camera_fb_t **out) { (void)out; abort(); }
void drv_camera_return_frame(camera_fb_t *fb) { (void)fb; abort(); }
#endif

esp_err_t esp_lcd_panel_io_register_event_callbacks(void *io, const esp_lcd_panel_io_callbacks_t *cb, void *ctx)
{
    (void)io;
    (void)ctx;
    callbacks = *cb;
    return ESP_OK;
}

bool esp_ptr_external_ram(const void *p)
{
    uintptr_t addr = (uintptr_t)p;
    return addr >= (uintptr_t)source && addr < (uintptr_t)source + sizeof(source);
}
bool esp_ptr_dma_ext_capable(const void *p) { return dma_ok && esp_ptr_external_ram(p); }
size_t esp_cache_get_line_size_by_addr(const void *p) { (void)p; return 64; }
int64_t esp_timer_get_time(void) { static int64_t ticks; return model ? (int64_t)now_us : ++ticks; }
void lv_display_set_flush_cb(lv_display_t *d, flush_cb_t cb) { (void)d; flush = cb; }
void lv_display_flush_ready(lv_display_t *d) { (void)d; ++ready; }

static void consume(void)
{
    assert(count);
    if (model && now_us < pending[0].done_us) now_us = pending[0].done_us;
    if (boot) {
        assert(gram_pos + pending[0].size <= sizeof(received) && pending[0].p == boot_source);
        memcpy(gram + 1 + gram_pos, pending[0].p, pending[0].size);
        gram_pos += pending[0].size;
    } else {
        assert(used + pending[0].size <= sizeof(received));
        memcpy(received + used, pending[0].p, pending[0].size);
        used += pending[0].size;
    }
    --count;
    memmove(pending, pending + 1, count * sizeof(*pending));
    if (callbacks.on_color_trans_done && !drop_irq) {
        ++deferred_irqs;
        if (!batch_irq || !count) {
            while (deferred_irqs) {
                --deferred_irqs;
                ++irq_count;
                callbacks.on_color_trans_done((void *)1, NULL, NULL);
            }
        }
    }
}

SemaphoreHandle_t xSemaphoreCreateCountingStatic(unsigned maximum, unsigned initial, StaticSemaphore_t *storage)
{
    assert(maximum && initial <= maximum && storage);
    storage->count = initial;
    storage->maximum = maximum;
    return storage;
}

BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t semaphore, BaseType_t *woken)
{
    assert(semaphore && semaphore->count < semaphore->maximum);
    ++semaphore->count;
    *woken = waiting ? pdTRUE : pdFALSE;
    return pdTRUE;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, unsigned ticks)
{
    assert(semaphore);
    if (ticks && force_timeout) return pdFALSE;
    if (ticks && !semaphore->count) {
        waiting = true;
        while (count && !semaphore->count) consume();
        waiting = false;
    }
    if (!semaphore->count) return pdFALSE;
    --semaphore->count;
    return pdTRUE;
}

void lcd_host_yield(void) { assert(waiting); ++yields; }

static void advance(uint64_t delta)
{
    const uint64_t end = now_us + delta;
    while (count && pending[0].done_us <= end) consume();
    now_us = end;
}

void *lcd_host_copy(void *dst, const void *src, size_t bytes)
{
    ++copied;
    if (model) advance(0);
    const uintptr_t begin = (uintptr_t)dst, end = begin + bytes;
    /* 即便 SPI 在 memcpy 内结束，进入复制时也必须已经归还目标槽。 */
    for (size_t i = 0; i < count; ++i) {
        const uintptr_t dma_begin = (uintptr_t)pending[i].p;
        assert(end <= dma_begin || begin >= dma_begin + pending[i].size);
    }
    if (model) advance(((uint64_t)bytes * copy_cost_us + 2559) / 2560);
    return memcpy(dst, src, bytes);
}

void vTaskDelay(unsigned t) { assert(t && count); consume(); }

esp_err_t esp_lcd_panel_io_tx_color(void *io, int cmd, const void *data, size_t len)
{
    (void)io;
    assert(cmd == -1 && stage == 3 && len);
    if (boot) {
        assert(len == 5120);
        if (!boot_source) boot_source = data;
        assert(data == boot_source);
    }
    if (++colors == fail_at) return ESP_FAIL;
    if (count == 10) consume();
    if (esp_ptr_external_ram(data)) {
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
        assert(timer_armed);
        if (fault && !strcmp(fault, "stall")) timeout_cb(NULL);
#endif
        assert(((uintptr_t)data % 64) == 0 && len % 64 == 0 && len <= 4092);
        ++direct_chunks;
    }
    if (model) {
        advance(0);
        const uint64_t start = count ? pending[count - 1].done_us : now_us;
        if (!count && colors > 1) wire_idle_us += start - last_done_us;
        pending[count].done_us = start + (len + 9) / 10;
        last_done_us = pending[count].done_us;
    }
    pending[count].p = data;
    pending[count++].size = len;
    if (immediate_irq) consume();
    return ESP_OK;
}

esp_err_t esp_lcd_panel_io_tx_param(void *io, int cmd, const void *data, size_t len)
{
    (void)io;
    if (cmd == -1) {
        assert(!data && !len);
        if (model) ++drains;
        if (fail_wait) { --fail_wait; return ESP_FAIL; }
        while (count) consume();
        return ESP_OK;
    }
    assert(!count);
    const uint8_t *p = data;
    if (cmd == LCD_CMD_CASET || cmd == LCD_CMD_RASET) {
        bool x = cmd == LCD_CMD_CASET;
        if (x && !boot) used = 0;
        if (boot && x && reject_window) return ESP_FAIL;
        assert(len == 4 && stage == (x ? 0u : 1u));
        assert((p[0] * 256 + p[1]) == (x ? rect.x1 : rect.y1));
        assert((p[2] * 256 + p[3]) == (x ? rect.x2 : rect.y2));
        stage++;
    } else {
        assert(cmd == LCD_CMD_RAMWR && stage == 2 && !data && !len);
        ++windows;
        stage = 3;
        if (boot) gram_pos = 0;
    }
    return ESP_OK;
}

esp_err_t esp_lcd_panel_draw_bitmap(void *panel, int x1, int y1, int x2, int y2, const void *buf)
{
    (void)panel;
    if (boot) {
        /* IDF 的下一行 CASET 会先回收上一行。回退必须从完整的第一行重新开始。 */
        if (y1 == 0) assert(!count);
        while (count) consume();
        assert(x1 == 0 && x2 == 320 && y1 == (int)(row_calls % 240) && y2 == y1+1);
        ++row_calls;
        if (reject_last_row && y1 == 239) return ESP_FAIL;
        if (!boot_source) boot_source = buf;
        assert(buf == boot_source);
        gram_pos = (size_t)y1 * 640;
        pending[0].p = buf;
        pending[0].size = 640;
        count = 1;
        return ESP_OK;
    }
    assert(!count && x1 == rect.x1 && x2 == rect.x2 + 1);
    assert(y1 == rect.y1 + (int)(used / (2 * (x2 - x1))) && y2 <= rect.y2 + 1);
    ++bitmap_calls;
    pending[count].p = buf;
    pending[count++].size = (size_t)(x2 - x1) * (y2 - y1) * 2;
    return ESP_OK;
}

static void run(lv_area_t area, unsigned offset, bool success)
{
    rect = area;
    unsigned before = ready;
    windows = colors = bitmap_calls = direct_chunks = stage = 0;
    used = 0;
    flush((lv_display_t *)3, &rect, source + offset);
    assert(ready == before + 1);
    if (success) {
        assert(!count && used == (size_t)lv_area_get_width(&rect) * lv_area_get_height(&rect) * 2);
        assert(!memcmp(source + offset, received, used));
    }
}

int main(int argc, char **argv)
{
    for (size_t i = 0; i < sizeof(source); ++i)
        source[i] = (uint8_t)((i >> 8) * 43 + i);
    memset(gram, 0x5a, sizeof(gram));
    rect = (lv_area_t){0,0,319,239};
    bool boot_case = argc == 2 && !strncmp(argv[1], "boot_", 5);
    if (boot_case) {
        reject_window = !strcmp(argv[1],"boot_window") || !strcmp(argv[1],"boot_row_failure");
        if (!strcmp(argv[1],"boot_partial")) fail_at = 12;
        if (!strcmp(argv[1],"boot_drain")) fail_wait = 1;
        reject_last_row = !strcmp(argv[1],"boot_row_failure");
    }
    assert(drv_st7789_init() == ESP_OK);
    esp_err_t init = periph_lcd_init();
    if (boot_case && (!strcmp(argv[1],"boot_drain") || reject_last_row)) {
        assert(init == ESP_FAIL && !flush && !handoffs);
        if (reject_last_row) {
            assert(!count && row_calls == 240 && gram[sizeof(gram)-2] == 0x5a);
        } else {
            assert(count && !row_calls);
            stage = 0;
            assert(periph_lcd_init() == ESP_OK && !count && handoffs == 1);
        }
        return 0;
    }
    assert(init == ESP_OK && flush && handoffs == 1 && !count && !ready);
    if (boot_case) {
        assert(row_calls == 240);
        assert(reject_window ? windows == 0 : (windows == 1 && colors == 12));
        return 0;
    }
    assert(windows == 1 && colors == 30);
#ifdef SZPI_PLATFORM_CHECK
    assert(row_calls == 240);
#else
    assert(!row_calls);
#endif
    assert(periph_lcd_init() == ESP_OK && colors == 30 && handoffs == 1);
    boot = false;
    const lv_area_t full = {0,0,319,239}, odd = {257,20,287,190}, single = {319,239,319,239};
    if (argc == 2 && !strcmp(argv[1], "pipeline")) {
        static const unsigned costs[] = {0, 8, 32, 64, 128, 384};
        model = true;
        for (size_t i = 0; i < sizeof(costs) / sizeof(costs[0]); ++i) {
            copy_cost_us = costs[i];
            now_us = wire_idle_us = last_done_us = drains = 0;
            run(full, 0, true);
            printf("MODEL copy_2560_us=%u elapsed_us=%llu wire_idle_us=%llu drains=%u chunks=%u\n",
                   copy_cost_us, (unsigned long long)now_us, (unsigned long long)wire_idle_us, drains, colors);
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "completion")) {
        assert(callbacks.on_color_trans_done);
        static const lv_area_t boundaries[] = {
            {0, 0, 318, 3}, {0, 0, 319, 3}, {0, 0, 60, 20},
            {0, 0, 254, 9}, {0, 0, 319, 7}, {0, 0, 12, 196}
        };
        for (unsigned mode = 0; mode < 3; ++mode) {
            immediate_irq = mode == 1;
            batch_irq = mode == 2;
            unsigned before = irq_count;
            run(full, 0, true);
            assert(irq_count - before == 60 && !deferred_irqs);
            run(odd, 0, true);
            run(single, 0, true);
            for (size_t i = 0; i < sizeof(boundaries) / sizeof(boundaries[0]); ++i)
                run(boundaries[i], 0, true);
#ifdef SZPI_PLATFORM_CHECK
            assert(szpi_lcd_screen_load_config(0, false, true) == ESP_OK);
            run(full, 0, true);
            assert(colors == 30);
            assert(szpi_lcd_screen_load_config(0, false, false) == ESP_OK);
#endif
        }
        immediate_irq = batch_irq = false;
        static const unsigned failures[] = {1, 2, 9, 10, 11, 59, 60};
        for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
            fail_at = failures[i];
            unsigned before = periph_lcd_get_stats().failures;
            run(full, 0, false);
            assert(!count && periph_lcd_get_stats().failures == before + 1);
            fail_at = 0;
            run(full, 0, true);
        }
        /* 超时只放弃本矩形，SDK 回收后仍能恢复；不提前复用未归还的槽。 */
        drop_irq = true;
        unsigned before = periph_lcd_get_stats().failures;
        run(full, 0, false);
        assert(!count && periph_lcd_get_stats().failures == before + 1);
        drop_irq = false;
        run(full, 0, true);
        /* 超时且回收失败时，两个槽仍在 DMA 中，后续失败也不得复制或重新排队。 */
        force_timeout = true;
        fail_wait = 2;
        before = periph_lcd_get_stats().failures;
        unsigned copies_before = copied;
        run(full, 0, false);
        assert(count == 2 && colors == 2 && copied == copies_before + 2);
        assert(periph_lcd_get_stats().failures == before + 1);
        copies_before = copied;
        force_timeout = false;
        run(single, 0, false);
        assert(count == 2 && !colors && copied == copies_before);
        assert(periph_lcd_get_stats().failures == before + 2);
        run(full, 0, true);
        /* 最后的回收失败也保留 DMA，SDK 确认回收后才能开始下一帧。 */
        fail_wait = 2;
        run(full, 0, false);
        assert(count == 2);
        copies_before = copied;
        run(full, 0, false);
        assert(count == 2 && !colors && copied == copies_before);
        run(full, 0, true);
        assert(!count && yields);
        return 0;
    }
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
    assert(io_direct && draw_dma);
    if (argc == 2) {
        fault = argv[1];
        if (!strcmp(fault, "enqueue")) fail_at = 12;
        if (!strcmp(fault, "recycle")) fail_wait = 1;
        assert(periph_lcd_set_bench_mode(2) == ESP_OK);
        if (!setjmp(diagnostic_exit)) {
            run(full, 0, false);
            abort();
        }
        assert(!ready && strstr(abort_reason, !strcmp(fault, "stall") ? "timed out" : "TX failed"));
        return 0;
    }
#else
    (void)argc; (void)argv;
    assert(!io_direct && !draw_dma);
#endif
    run(full, 0, true);
    assert(windows == 1 && !bitmap_calls && !direct_chunks && colors == 60);
#ifdef SZPI_DISPLAY_CHECK
    assert(periph_lcd_set_bench_mode(0) == ESP_OK);
    run(full, 0, true);
    assert(bitmap_calls == 30 && !windows);
    assert(periph_lcd_set_bench_mode(1) == ESP_OK);
#endif
    run(full, 0, true);
    assert(windows == 1 && !bitmap_calls && !direct_chunks && colors == 60);
    run(odd, 0, true);
    run(single, 0, true);
    assert(windows == 1 && colors == 1);
    fail_at = 2;
    run(full, 0, false);
    assert(!count && periph_lcd_get_stats().failures == 1);
    fail_at = 0;
    run(full, 0, true);
#ifdef SZPI_DISPLAY_EXPERIMENTAL_DIRECT
    assert(periph_lcd_set_bench_mode(2) == ESP_OK && periph_lcd_set_bench_mode(3) == ESP_ERR_INVALID_ARG);
    run(full, 0, true);
    assert(direct_chunks == 39 && windows == 1 && periph_lcd_get_stats().direct_hits == 1);
    run(full, 2, true);
    assert(!direct_chunks);
    run(odd, 0, true);
    assert(!direct_chunks);
    run(single, 0, true);
    assert(!direct_chunks);
    dma_ok = false;
    run(full, 0, true);
    assert(!direct_chunks && periph_lcd_get_stats().direct_fallbacks == 4);
    dma_ok = true;
    assert(periph_camera_init_preview() == ESP_OK);
    assert(periph_lcd_set_bench_mode(2) == ESP_ERR_INVALID_STATE);
    run(full, 0, true);
    assert(windows == 1 && colors == 60 && !direct_chunks);
    assert(periph_camera_deinit() == ESP_OK);
    run(full, 0, true);
    assert(!direct_chunks);
    assert(periph_lcd_set_bench_mode(2) == ESP_OK);
    camera_fail = true;
    assert(periph_camera_init(PERIPH_CAMERA_FMT_RGB565, PERIPH_CAMERA_RES_QVGA) == ESP_FAIL);
    assert(periph_lcd_set_bench_mode(2) == ESP_OK);
    run(full, 0, true);
    assert(direct_chunks == 39);
#elif defined(SZPI_DISPLAY_CHECK)
    assert(periph_lcd_set_bench_mode(2) == ESP_ERR_NOT_SUPPORTED);
#endif
    return 0;
}
