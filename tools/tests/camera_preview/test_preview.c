#include "camera_host.h"
#include "soc/lcd_cam_struct.h"
#include <stdlib.h>
#include <string.h>
#include "../../../managed_components/espressif__esp32-camera/sensors/private_include/gc0308_settings.h"

lcd_cam_dev_t LCD_CAM;
enum { BASE = 20000000, FAST = 160000000 / 7, MAX_CALLS = 6 };
#ifdef SZPI_CAM_PRESENT_CHECK
void szpi_cam_bench_fast_sensor(bool enable);
void szpi_cam_bench_24plus(bool on);
#endif

const resolution_t resolution[] = {{320, 240}, {640, 480}, {1600, 1200}};
static const char tasks[] = {'a', 'b'};
TaskHandle_t current_task = &tasks[0];
static bool direct, powered, active, held, published, web_hold;
static bool no_first_frame;
static unsigned calls, returns;
static esp_err_t errors[MAX_CALLS];
static camera_config_t attempts[MAX_CALLS];
static int pids[MAX_CALLS];
static unsigned bad_clock_call, short_frame_call, fail_deinit_call, stale_reset_call;
static sensor_t sensor;
static uint8_t sample;
static camera_fb_t fb;
static uint8_t regs[256];
static unsigned writes;
static int fail_reg, ignore_reg;
static bool wrong_blank;
static unsigned latch_after, post_pair_frames;
static bool pair_written;
static uint8_t pending_low, pending_shared;

static int read_mode(sensor_t *s, int reg, int mask)
{
    assert(s == &sensor && active && reg >= 0 && reg < 256);
    return regs[reg] & mask;
}

static int write_reg(sensor_t *s, int reg, int mask, int value)
{
    assert(s == &sensor && active && !held && mask == (reg == 0x0f ? 0x0f : 0xff));
    assert(reg == 0x01 || reg == 0x0f || reg == 0xe3 ||
           reg == 0xe5 || reg == 0xe7 || reg == 0xe9 || reg == 0xeb);
    assert(attempts[calls - 1].xclk_freq_hz == FAST && attempts[calls - 1].fb_count == 2 &&
           sensor.id.PID == GC0308_PID && direct);
    ++writes;
    if (reg == fail_reg) return -1;
    uint8_t updated = (uint8_t)((regs[reg] & ~mask) | (value & mask));
    if (reg == ignore_reg) return 0;
    if (latch_after && reg == 0x01) pending_low = updated;
    else if (latch_after && reg == 0x0f) {
        pending_shared = updated;
        pair_written = true;
    } else regs[reg] = updated;
    return 0;
}

bool esp_camera_get_psram_mode(void) { return direct; }
sensor_t *esp_camera_sensor_get(void) { return active ? &sensor : NULL; }

esp_err_t esp_camera_init(const camera_config_t *cfg)
{
    assert(powered && web_hold && !active && !held && calls < MAX_CALLS);
    if (cfg->xclk_freq_hz != BASE) {
        assert(calls && pids[calls - 1] == GC0308_PID && cfg->xclk_freq_hz == FAST);
        assert(direct && CONFIG_CAMERA_PSRAM_DMA && cfg->fb_count == 2 &&
               cfg->grab_mode == CAMERA_GRAB_LATEST && cfg->pixel_format == PIXFORMAT_RGB565 &&
               cfg->frame_size == FRAMESIZE_QVGA && cfg->fb_location == CAMERA_FB_IN_PSRAM);
    }
    attempts[calls] = *cfg;
    esp_err_t err = errors[calls++];
    if (err != ESP_OK) return err;
    active = true;
    pair_written = false;
    LCD_CAM.cam_ctrl.val = (3u << 29) | ((160000000u / cfg->xclk_freq_hz) << 9);
    if (calls == bad_clock_call) LCD_CAM.cam_ctrl.val |= 1u << 17;
    memset(regs, 0, sizeof(regs));
    unsigned bank = 0;
    for (size_t i = 0; i < sizeof(gc0308_sensor_default_regs)/sizeof(*gc0308_sensor_default_regs); ++i) {
        unsigned reg = gc0308_sensor_default_regs[i][0], val = gc0308_sensor_default_regs[i][1];
        if (reg == 0xfe) bank = val;
        else if (bank == 0) regs[reg] = (uint8_t)val;
    }
    regs[0x24] = 0xa6;
    if (calls == stale_reset_call) regs[0xe5] = 250;
    if (wrong_blank) ++regs[0x02];
    sensor = (sensor_t){.id = {pids[calls - 1]}, .status = {cfg->frame_size},
                        .pixformat = cfg->pixel_format, .get_reg = read_mode, .set_reg = write_reg};
    fb = (camera_fb_t){.buf = &sample, .len = 320u * 240 * 2, .width = 320, .height = 240,
                       .format = PIXFORMAT_RGB565};
    if (calls == short_frame_call) --fb.len;
    return ESP_OK;
}

esp_err_t esp_camera_deinit(void)
{
    assert(active && !held);
    active = false;
    return calls == fail_deinit_call ? ESP_FAIL : ESP_OK;
}

camera_fb_t *esp_camera_fb_get(void)
{
    assert(active && !held);
    if (no_first_frame) {
        no_first_frame = false;
        return NULL;
    }
    held = true;
    if (pair_written && ++post_pair_frames == latch_after) {
        regs[0x01] = pending_low;
        regs[0x0f] = pending_shared;
        pair_written = false;
    }
    fb.timestamp.tv_usec += 40000;
    return &fb;
}

void esp_camera_fb_return(camera_fb_t *p)
{
    assert(active && held && p == &fb);
    ++returns;
    held = false;
}

esp_err_t drv_pca9557_set_pin(int pin, int level)
{
    assert(pin == DRV_PCA9557_DVP_PWDN && !active);
    powered = !level;
    return ESP_OK;
}

void svc_event_bus_publish(int type, const void *value, size_t len)
{
    assert(type == SVC_EVENT_CAMERA_STATE_CHANGED && len == sizeof(bool));
    assert(*(const bool *)value != published);
    published = *(const bool *)value;
}

void svc_web_set_hold(bool hold) { assert(web_hold != hold); web_hold = hold; }
esp_err_t svc_storage_mkdir(const char *p) { (void)p; abort(); }
esp_err_t svc_time_format(int64_t t, const char *fmt, char *p, size_t n)
{
    (void)t; (void)fmt; (void)p; (void)n;
    abort();
}

static void setup(bool dma, esp_err_t error1, esp_err_t error2)
{
    assert(!svc_camera_is_open() && !powered && !web_hold && !active && !held && !published);
    calls = returns = 0;
    no_first_frame = false;
    writes = 0;
    fail_reg = ignore_reg = -1;
    wrong_blank = false;
    latch_after = post_pair_frames = 0;
    pair_written = false;
    bad_clock_call = short_frame_call = fail_deinit_call = stale_reset_call = 0;
    for (unsigned i = 0; i < MAX_CALLS; ++i) {
        errors[i] = ESP_OK;
        pids[i] = GC0308_PID;
    }
    direct = dma;
    errors[0] = error1;
    errors[1] = error2;
}

static void check_attempt(unsigned i, unsigned count, framesize_t size)
{
    assert(i < calls);
    const camera_config_t *cfg = &attempts[i];
    assert(cfg->fb_count == count && cfg->fb_location == CAMERA_FB_IN_PSRAM);
    assert(cfg->grab_mode == (count == 2 ? CAMERA_GRAB_LATEST : CAMERA_GRAB_WHEN_EMPTY));
    assert(cfg->pixel_format == PIXFORMAT_RGB565 && cfg->frame_size == size);
}

static void check_frame_ownership(void)
{
    unsigned startup_returns = returns;
    svc_camera_frame_t frame;
    assert(svc_camera_open_preview() == ESP_ERR_INVALID_STATE);
    assert(svc_camera_open_exclusive(SVC_CAMERA_FMT_RGB565, SVC_CAMERA_SIZE_QVGA) == ESP_ERR_INVALID_STATE);
    fb.len--;
    assert(svc_camera_capture(&frame) == ESP_ERR_INVALID_SIZE && !held && !frame.data);
    fb.len++;
    assert(svc_camera_capture(&frame) == ESP_OK && frame.data == &sample && held);
    current_task = &tasks[1];
    assert(svc_camera_open(SVC_CAMERA_FMT_RGB565, SVC_CAMERA_SIZE_QVGA) == ESP_ERR_INVALID_STATE);
    assert(svc_camera_close() == ESP_ERR_INVALID_STATE);
    svc_camera_release();
    assert(held && svc_camera_capture(&frame) == ESP_ERR_INVALID_STATE);
    current_task = &tasks[0];
    svc_camera_release();
    assert(!held && returns == startup_returns + 2);
    assert(svc_camera_capture(&frame) == ESP_OK && held);
    assert(svc_camera_close() == ESP_OK && !held && returns == startup_returns + 3);
}

int main(void)
{
    assert(svc_camera_init() == ESP_OK);
    for (unsigned dma = 0; dma < 2; ++dma) {
        setup(dma != 0, ESP_OK, ESP_OK);
        assert(svc_camera_open_preview() == ESP_OK && published && web_hold);
        check_attempt(0, dma && CONFIG_CAMERA_PSRAM_DMA ? 2 : 1, FRAMESIZE_QVGA);
        assert(calls == (dma && CONFIG_CAMERA_PSRAM_DMA ? 2u : 1u));
        assert(attempts[0].xclk_freq_hz == BASE);
        assert(attempts[calls-1].xclk_freq_hz == (dma && CONFIG_CAMERA_PSRAM_DMA ? FAST : BASE));
        assert(returns == (dma && CONFIG_CAMERA_PSRAM_DMA ? 4u : 0u));
        assert(writes == (dma && CONFIG_CAMERA_PSRAM_DMA ? 7u : 0u));
        check_frame_ownership();
    }
    setup(true, ESP_OK, ESP_OK);
    assert(svc_camera_open_exclusive(SVC_CAMERA_FMT_RGB565, SVC_CAMERA_SIZE_QVGA) == ESP_OK);
    assert(returns == 0);
    check_attempt(0, 1, FRAMESIZE_QVGA);
    assert(svc_camera_close() == ESP_OK);
    setup(true, ESP_OK, ESP_OK);
    assert(svc_camera_open(SVC_CAMERA_FMT_RGB565, SVC_CAMERA_SIZE_VGA) == ESP_OK);
    check_attempt(0, 1, FRAMESIZE_VGA);
    assert(svc_camera_close() == ESP_OK);
    const esp_err_t alloc_errors[] = {ESP_ERR_NO_MEM, ESP_FAIL};
    for (unsigned i = 0; i < 2; ++i) {
        setup(true, alloc_errors[i], ESP_OK);
#if CONFIG_CAMERA_PSRAM_DMA
        assert(svc_camera_open_preview() == ESP_OK && calls == 2);
        check_attempt(0, 2, FRAMESIZE_QVGA);
        check_attempt(1, 1, FRAMESIZE_QVGA);
        check_frame_ownership();
#else
        assert(svc_camera_open_preview() == alloc_errors[i] && calls == 1);
#endif
    }
    setup(true, ESP_ERR_NO_MEM, ESP_ERR_NO_MEM);
    assert(svc_camera_open_preview() == ESP_ERR_NO_MEM);
    assert(calls == (CONFIG_CAMERA_PSRAM_DMA ? 2u : 1u));
    setup(true, ESP_ERR_NOT_SUPPORTED, ESP_OK);
    assert(svc_camera_open_preview() == ESP_ERR_NOT_SUPPORTED && calls == 1);
#if CONFIG_CAMERA_PSRAM_DMA
    setup(true, ESP_OK, ESP_OK);
    pids[0] = 0x2145;
    assert(svc_camera_open_preview() == ESP_OK && calls == 1 && attempts[0].xclk_freq_hz == BASE);
    check_frame_ownership();
    for (unsigned fault = 0; fault < 4; ++fault) {
        setup(true, ESP_OK, fault == 0 ? ESP_ERR_NO_MEM : ESP_OK);
        if (fault == 1) bad_clock_call = 2;
        if (fault == 2) short_frame_call = 2;
        if (fault == 3) pids[1] = 0x2145;
        assert(svc_camera_open_preview() == ESP_OK && calls == 3);
        assert(attempts[1].xclk_freq_hz == FAST && attempts[2].xclk_freq_hz == (fault == 3 ? BASE : FAST));
        assert(attempts[2].fb_count == 2);
        check_frame_ownership();
    }
    setup(true, ESP_OK, ESP_FAIL);
    errors[2] = ESP_ERR_NO_MEM;
    errors[3] = ESP_ERR_NO_MEM;
    assert(svc_camera_open_preview() == ESP_OK && calls == 5);
    assert(attempts[2].xclk_freq_hz == FAST && attempts[3].xclk_freq_hz == BASE);
    assert(attempts[4].xclk_freq_hz == BASE && attempts[4].fb_count == 1);
    check_frame_ownership();
    setup(true, ESP_OK, ESP_OK);
    fail_deinit_call = 1;
    assert(svc_camera_open_preview() == ESP_FAIL && calls == 1 && !held);
    setup(true, ESP_OK, ESP_OK);
    bad_clock_call = 1;
    assert(svc_camera_open_preview() == ESP_OK && calls == 2 && attempts[1].xclk_freq_hz == BASE);
    check_frame_ownership();
    setup(true, ESP_OK, ESP_OK);
    assert(svc_camera_open_preview() == ESP_OK && attempts[1].xclk_freq_hz == FAST);
    assert(writes == 7 && regs[0x01] == 220 && regs[0x0f] == 0 && regs[0x02] == 12);
    assert(regs[0xe3] == 125 && regs[0xe5] == 250 && regs[0xe7] == 244 &&
           regs[0xe9] == 244 && regs[0xeb] == 244 && regs[0xd2] == 0x90);
    check_frame_ownership();
    setup(true, ESP_OK, ESP_OK);
    latch_after = 3;
    assert(svc_camera_open_preview() == ESP_OK && post_pair_frames == 3 && writes == 7);
    assert(regs[0x01] == 0xdc && regs[0x0f] == 0 && regs[0x02] == 12);
    check_frame_ownership();
    setup(true, ESP_OK, ESP_OK);
    latch_after = 7;
    assert(svc_camera_open_preview() == ESP_OK && calls == 3 && post_pair_frames == 6);
    assert(attempts[2].xclk_freq_hz == FAST && writes == 7 && regs[0x01] == 50 &&
           regs[0x0f] == 1 && regs[0xe3] == 120 && regs[0xe7] == 224);
    check_frame_ownership();
    for (unsigned fault = 0; fault < 3; ++fault) {
        setup(true, ESP_OK, ESP_OK);
        wrong_blank = fault == 0;
        if (fault == 1) fail_reg = 0xe9;
        if (fault == 2) ignore_reg = 0x0f;
        assert(svc_camera_open_preview() == ESP_OK && calls == 3 && attempts[2].xclk_freq_hz == FAST);
        assert(regs[0x01] == 0x32 && regs[0x0f] == 1 && regs[0xe3] == 120 && regs[0xe5] == 254);
        if (!fault) assert(!writes);
        check_frame_ownership();
    }
    setup(true, ESP_OK, ESP_OK);
    fail_reg = 0xe9;
    stale_reset_call = 3;
    assert(svc_camera_open_preview() == ESP_OK && calls == 4);
    assert(attempts[2].xclk_freq_hz == FAST && attempts[3].xclk_freq_hz == BASE);
    assert(regs[0xe5] == 254);
    check_frame_ownership();
    setup(true, ESP_OK, ESP_OK);
    fail_reg = 0xe9;
    fail_deinit_call = 2;
    assert(svc_camera_open_preview() == ESP_FAIL && calls == 2 && !held && !published && !web_hold);
    setup(true, ESP_OK, ESP_OK);
    fail_reg = 0xe9;
    errors[2] = errors[3] = errors[4] = ESP_ERR_NO_MEM;
    assert(svc_camera_open_preview() == ESP_ERR_NO_MEM && calls == 5);
    assert(attempts[2].xclk_freq_hz == FAST && attempts[2].fb_count == 2);
    assert(attempts[3].xclk_freq_hz == BASE && attempts[3].fb_count == 2);
    assert(attempts[4].xclk_freq_hz == BASE && attempts[4].fb_count == 1);
    assert(!active && !held && !powered && !published && !web_hold);
#ifdef SZPI_CAM_PRESENT_CHECK
    setup(false, ESP_OK, ESP_OK);
    szpi_cam_bench_24plus(true);
    assert(svc_camera_open_preview() == ESP_OK && !writes && attempts[0].xclk_freq_hz == BASE);
    check_frame_ownership();
    setup(true, ESP_OK, ESP_OK);
    szpi_cam_bench_24plus(false);
    assert(svc_camera_open_preview() == ESP_OK && !writes && attempts[1].xclk_freq_hz == FAST);
    check_frame_ownership();
    setup(true, ESP_OK, ESP_OK);
    assert(svc_camera_open_preview() == ESP_OK && writes == 7 && calls == 2);
    check_frame_ownership();
    setup(true, ESP_OK, ESP_OK);
    szpi_cam_bench_fast_sensor(false);
    assert(svc_camera_open_preview() == ESP_OK && calls == 1 && attempts[0].xclk_freq_hz == BASE);
    check_frame_ownership();
    setup(true, ESP_OK, ESP_OK);
    assert(svc_camera_open_preview() == ESP_OK && calls == 2 && attempts[1].xclk_freq_hz == FAST);
    check_frame_ownership();
#endif
    setup(true, ESP_OK, ESP_OK);
    no_first_frame = true;
    assert(svc_camera_open_preview() == ESP_OK && calls == 2 && returns == 0);
    check_attempt(0, 2, FRAMESIZE_QVGA);
    check_attempt(1, 1, FRAMESIZE_QVGA);
    check_frame_ownership();
#endif
    setup(true, ESP_OK, ESP_OK);
    assert(svc_camera_open_preview() == ESP_OK && svc_camera_close() == ESP_OK);
    setup(false, ESP_OK, ESP_OK);
    return 0;
}
