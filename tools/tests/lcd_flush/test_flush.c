#ifdef NDEBUG
#undef NDEBUG
#endif
#include "lcd_host.h"
#include <assert.h>
#include <setjmp.h>
#include <string.h>

static _Alignas(64) uint8_t source[320 * 240 * 2 + 64];
static uint8_t received[320 * 240 * 2];
static struct { const uint8_t *p; size_t size; } pending[10];
static size_t used, count;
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
int64_t esp_timer_get_time(void) { static int64_t ticks; return ++ticks; }
void lv_display_set_flush_cb(lv_display_t *d, flush_cb_t cb) { (void)d; flush = cb; }
void lv_display_flush_ready(lv_display_t *d) { (void)d; ++ready; }

static void consume(void)
{
    assert(count);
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
    if (callbacks.on_color_trans_done) callbacks.on_color_trans_done((void *)1, NULL, NULL);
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
    pending[count].p = data;
    pending[count++].size = len;
    return ESP_OK;
}

esp_err_t esp_lcd_panel_io_tx_param(void *io, int cmd, const void *data, size_t len)
{
    (void)io;
    if (cmd == -1) {
        assert(!data && !len);
        if (fail_wait) { --fail_wait; return ESP_FAIL; }
        while (count) consume();
        return ESP_OK;
    }
    assert(!count);
    const uint8_t *p = data;
    if (cmd == LCD_CMD_CASET || cmd == LCD_CMD_RASET) {
        bool x = cmd == LCD_CMD_CASET;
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
    assert(!callbacks.on_color_trans_done);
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
