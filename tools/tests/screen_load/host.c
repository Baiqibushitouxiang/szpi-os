#ifdef NDEBUG
#undef NDEBUG
#endif
#include "host.h"
#include "periph_lcd.h"
#include <assert.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

void screen_load_check(void);
esp_err_t szpi_lcd_screen_load_config(unsigned rows, bool bottom, bool full_slot);
static lv_display_t *disp;
static _Alignas(64) uint8_t draw[320*240*2];
static bool oom, fault, wrong_row, finished, passed;
static bool worker_oom, worker_live;
static bool immediate_irq, batch_irq, in_isr;
static unsigned summaries, pos, queued, win_pixels;
static unsigned completed, callback_calls, yields, checked_flushes, ready_calls, copied;
static void *shadow;
static SemaphoreHandle_t counting_sem, waiting_sem;
static esp_lcd_panel_io_callbacks_t io_callbacks;
static void *io_user;
static lv_display_flush_cb_t production_flush;
static struct { const uint8_t *src; size_t bytes; uint32_t hash; } q[2];
static void complete_oldest(void);
unsigned stack_bytes=16384;
int xTaskCreatePinnedToCoreWithCaps(void (*fn)(void *), const char *name, unsigned bytes, void *arg,
                                   int pri, TaskHandle_t *task, int core, unsigned caps)
{
    (void)name; (void)pri; (void)core;
    assert(!worker_live && bytes>=16384 && (caps & MALLOC_CAP_SPIRAM));
    if (worker_oom) return 0;
    worker_live=true;
    *task=&worker_live;
    fn(arg);
    return pdPASS;
}
SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *storage)
{
    *storage=(StaticSemaphore_t){.maximum=1};
    return storage;
}
SemaphoreHandle_t xSemaphoreCreateCountingStatic(unsigned maximum, unsigned initial, StaticSemaphore_t *storage)
{
    assert(maximum && initial<=maximum && !counting_sem);
    *storage=(StaticSemaphore_t){.count=initial,.maximum=maximum,.counting=true};
    counting_sem=storage;
    return storage;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s)
{
    assert(s && s->count < s->maximum);
    ++s->count;
    return pdTRUE;
}
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken)
{
    assert(in_isr && s && s->counting && woken);
    BaseType_t result=xSemaphoreGive(s);
    if (waiting_sem==s) { *woken=pdTRUE; waiting_sem=NULL; }
    return result;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, int ticks)
{
    assert(s);
    if (!s->counting) {
        /* 保留原 worker binary 断言，区别于 LCD 的计数完成信号。 */
        assert(ticks==portMAX_DELAY && s->count==1);
    } else {
        assert(ticks==0 || ticks==pdMS_TO_TICKS(1000));
        if (!s->count && ticks) {
            waiting_sem=s;
            if (batch_irq) while (queued) complete_oldest();
            else if (queued) complete_oldest();
            waiting_sem=NULL;
        }
    }
    if (!s->count) return pdFALSE;
    --s->count;
    return pdTRUE;
}
void host_yield_from_isr(void) { assert(in_isr); ++yields; }
void vTaskDeleteWithCaps(TaskHandle_t task) { assert(task==&worker_live && worker_live); worker_live=false; }
void vSemaphoreDelete(SemaphoreHandle_t s) { assert(s && !s->count && !s->counting); }
static uint32_t checksum(const uint8_t *p, size_t n)
{
    uint32_t hash=2166136261u;
    while (n--) hash=(hash ^ *p++)*16777619u;
    return hash;
}
static esp_lcd_panel_io_t io;
static void complete_oldest(void)
{
    assert(queued && !in_isr);
    /* DMA 在读完源内容后才回调。完成前维持原指针、长度和提交时校验值。 */
    assert(checksum(q[0].src,q[0].bytes)==q[0].hash);
    memmove(q,q+1,(queued-1)*sizeof(q[0]));
    --queued;
    ++completed;
    if (io_callbacks.on_color_trans_done) {
        esp_lcd_panel_io_event_data_t event={0};
        in_isr=true;
        ++callback_calls;
        /* 与当前 SDK 一样忽略 bool 返回值；唤醒由回调内显式 yield 执行。 */
        (void)io_callbacks.on_color_trans_done(&io,&event,io_user);
        in_isr=false;
    }
}
static esp_err_t param(esp_lcd_panel_io_t *panel_io, int cmd, const void *p, size_t n)
{
    (void)panel_io; (void)p; (void)n;
    if (cmd == -1) {
        for (unsigned i=0; i<queued; ++i) assert(checksum(q[i].src,q[i].bytes)==q[i].hash);
        while (queued) complete_oldest();
    } else assert(!queued);
    return ESP_OK;
}
static esp_err_t color(esp_lcd_panel_io_t *panel_io, int cmd, const void *p, size_t n)
{
    (void)panel_io;
    assert(cmd==-1 && n && pos+n/2<=win_pixels);
    if (!disp) { pos+=n/2; return ESP_OK; }
    assert(queued<2);
    assert((uintptr_t)p < (uintptr_t)draw || (uintptr_t)p >= (uintptr_t)draw + sizeof(draw));
    if (fault && queued==1) { fault=false; return ESP_FAIL; }
    pos+=n/2;
    q[queued].src=p; q[queued].bytes=n; q[queued++].hash=checksum(p,n);
    if (immediate_irq) complete_oldest();
    return ESP_OK;
}
static esp_lcd_panel_io_t io={param,color};
esp_err_t esp_lcd_panel_io_register_event_callbacks(esp_lcd_panel_io_handle_t panel_io,
                                                  const esp_lcd_panel_io_callbacks_t *callbacks, void *user)
{
    assert(panel_io==&io && callbacks && !queued);
    io_callbacks=*callbacks;
    io_user=user;
    return ESP_OK;
}
esp_err_t drv_st7789_get_io_handle(esp_lcd_panel_io_t **out) { *out=&io; return ESP_OK; }
esp_err_t drv_st7789_get_panel_handle(void **out) { *out=&io; return ESP_OK; }
esp_err_t drv_st7789_begin_window(int x, int y, int right, int bottom)
{
    if (wrong_row) { ++y; ++bottom; wrong_row=false; }
    const uint8_t col[]={x>>8,x&255,right>>8,right&255}, row[]={y>>8,y&255,bottom>>8,bottom&255};
    win_pixels=(right-x+1)*(bottom-y+1);
    pos=0;
    io.tx_param(&io,LCD_CMD_CASET,col,4);
    io.tx_param(&io,LCD_CMD_RASET,row,4);
    return io.tx_param(&io,LCD_CMD_RAMWR,NULL,0);
}
lv_display_t *lvgl_port_add_disp(const lvgl_port_display_cfg_t *cfg)
{
    disp=lv_display_create(cfg->hres,cfg->vres);
    lv_display_set_color_format(disp,LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(disp,draw,NULL,sizeof(draw),LV_DISPLAY_RENDER_MODE_PARTIAL);
    return disp;
}
static void checked_flush(lv_display_t *d, const lv_area_t *a, uint8_t *pixels)
{
    unsigned before=ready_calls;
    production_flush(d,a,pixels);
    assert(ready_calls==before+1);
    ++checked_flushes;
}
void host_set_flush_cb(lv_display_t *d, lv_display_flush_cb_t cb)
{
    assert(cb && !production_flush);
    production_flush=cb;
    lv_display_set_flush_cb(d,checked_flush);
}
void host_flush_ready(lv_display_t *d) { ++ready_calls; lv_display_flush_ready(d); }
void *host_copy(void *dest, const void *src, size_t bytes)
{
    uintptr_t begin=(uintptr_t)dest, end=begin+bytes;
    for (unsigned i=0; i<queued; ++i) {
        uintptr_t active=(uintptr_t)q[i].src;
        assert(end<=active || begin>=active+q[i].bytes);
    }
    ++copied;
    return memcpy(dest,src,bytes);
}
int64_t esp_timer_get_time(void) { static int64_t now; return ++now; }
void vTaskDelay(unsigned ms) { lv_tick_inc(ms); }
void *heap_caps_malloc(size_t size, unsigned caps)
{
    assert(caps & MALLOC_CAP_SPIRAM);
    assert(!shadow);
    shadow=oom?NULL:malloc(size);
    return shadow;
}
void host_free(void *ptr) { assert(ptr==shadow); free(ptr); shadow=NULL; }
void host_log(const char *fmt, ...)
{
    char line[512]; va_list a;
    va_start(a,fmt); vsnprintf(line,sizeof(line),fmt,a); va_end(a);
    puts(line);
    if (strstr(line,"end_p95_us=")) ++summaries;
    if (!strncmp(line,"complete pass=",14)) { finished=true; passed=strstr(line,"pass=1")!=NULL; }
}
int main(int argc, char **argv)
{
    assert(argc==2);
    immediate_irq=!strcmp(argv[1],"repeat_immediate_irq");
    batch_irq=!strcmp(argv[1],"repeat_batch_irq");
    lv_init();
    assert(periph_lcd_init()==ESP_OK);
    lv_display_flush_cb_t original=lv_display_get_flush_cb(disp);
    esp_lcd_panel_io_color_trans_done_cb_t original_callback=io_callbacks.on_color_trans_done;
    unsigned children=lv_obj_get_child_count(lv_layer_top());
    oom=!strcmp(argv[1],"no_memory");
    bool repeat=!strcmp(argv[1],"repeat") || immediate_irq || batch_irq;
    bool small_stack=!strcmp(argv[1],"small_stack");
    worker_oom=!strcmp(argv[1],"worker_oom");
    if (small_stack || worker_oom) stack_bytes=3584;
    assert(szpi_lcd_screen_load_config(0,true,false)==ESP_ERR_INVALID_ARG);
    assert(szpi_lcd_screen_load_config(241,false,false)==ESP_ERR_INVALID_ARG);
    for (unsigned i=0;i<(repeat?2u:1u);++i) {
        fault=!strcmp(argv[1],"queue_error");
        wrong_row=!strcmp(argv[1],"wrong_row");
        finished=passed=false; summaries=0;
        screen_load_check();
        assert(finished && passed==(repeat || small_stack) && !queued && !worker_live);
        if (passed) assert(summaries==14);
        assert(lv_display_get_flush_cb(disp)==original && io.tx_param==param && io.tx_color==color);
        assert(lv_obj_get_child_count(lv_layer_top())==children);
        assert(!shadow && !waiting_sem && !in_isr);
        assert(!counting_sem || !counting_sem->count);
        assert(io_callbacks.on_color_trans_done==original_callback && !io_user);
    }
    assert(ready_calls==checked_flushes);
    if (!worker_oom) assert(checked_flushes);
    else assert(!checked_flushes);
    assert(!counting_sem || callback_calls==completed);
    if (counting_sem && !immediate_irq && (repeat || small_stack)) assert(yields);
    printf("fixture checked_flushes=%u ready=%u copied=%u completed=%u callbacks=%u yields=%u\n",
           checked_flushes,ready_calls,copied,completed,callback_calls,yields);
    lv_deinit();
    return 0;
}
