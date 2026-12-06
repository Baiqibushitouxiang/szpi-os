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
void xSemaphoreTake(SemaphoreHandle_t s, int ticks) { assert(ticks==portMAX_DELAY && *s==1); --*s; }
void vTaskDeleteWithCaps(TaskHandle_t task) { assert(task==&worker_live && worker_live); worker_live=false; }
void vSemaphoreDelete(SemaphoreHandle_t s) { assert(!*s); }
static unsigned summaries, pos, queued, win_pixels;
static struct { const uint8_t *src; size_t bytes; uint32_t hash; } q[2];
static uint32_t checksum(const uint8_t *p, size_t n)
{
    uint32_t hash=2166136261u;
    while (n--) hash=(hash ^ *p++)*16777619u;
    return hash;
}
static esp_err_t param(esp_lcd_panel_io_t *io, int cmd, const void *p, size_t n)
{
    (void)io; (void)p; (void)n;
    if (cmd == -1) {
        for (unsigned i=0; i<queued; ++i) assert(checksum(q[i].src,q[i].bytes)==q[i].hash);
        queued=0;
    } else assert(!queued);
    return ESP_OK;
}
static esp_err_t color(esp_lcd_panel_io_t *io, int cmd, const void *p, size_t n)
{
    (void)io;
    assert(cmd==-1 && n && pos+n/2<=win_pixels);
    if (!disp) { pos+=n/2; return ESP_OK; }
    assert(queued<2);
    assert((uintptr_t)p < (uintptr_t)draw || (uintptr_t)p >= (uintptr_t)draw + sizeof(draw));
    if (fault && queued==1) { fault=false; return ESP_FAIL; }
    pos+=n/2;
    q[queued].src=p; q[queued].bytes=n; q[queued++].hash=checksum(p,n);
    return ESP_OK;
}
static esp_lcd_panel_io_t io={param,color};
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
int64_t esp_timer_get_time(void) { static int64_t now; return ++now; }
void vTaskDelay(unsigned ms) { lv_tick_inc(ms); }
void *heap_caps_malloc(size_t size, unsigned caps) { assert(caps & MALLOC_CAP_SPIRAM); return oom?NULL:malloc(size); }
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
    lv_init();
    assert(periph_lcd_init()==ESP_OK);
    lv_display_flush_cb_t original=lv_display_get_flush_cb(disp);
    unsigned children=lv_obj_get_child_count(lv_layer_top());
    oom=!strcmp(argv[1],"no_memory");
    bool repeat=!strcmp(argv[1],"repeat");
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
    }
    lv_deinit();
    return 0;
}
