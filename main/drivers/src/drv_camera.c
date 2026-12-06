/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Drivers - 摄像头（DVP + SCCB，GC0308 / GC2145 由 esp32-camera 按 PID 自动识别）
 *
 * D0~D7 = 16/18/8/17/15/6/4/9，XCLK = 5，PCLK = 7，VSYNC = 3，HREF = 46，
 * SIOC/SIOD 复用 GPIO2/GPIO1（I2C0 的引脚）。PWDN 由 PCA9557.BIT2 控制（低有效），RST 为 NC。
 *
 * SCCB 复用 I2C0 那条总线（与触摸 / IMU / PCA9557 同一条），见下方 pin_sccb_sda = -1 的说明。
 *
 * S3 从 20 MHz 开始识别传感器，GC0308 的 QVGA 双缓冲直写预览默认使用 160/7 MHz 和 25 FPS 时序。
 */

#include "drv_common.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#if defined(SZPI_CAM_PRESENT_CHECK) || defined(SZPI_CAM_OPEN_CHECK)
#include <stdatomic.h>
#endif
#if CONFIG_IDF_TARGET_ESP32S3
#include "soc/lcd_cam_struct.h"
#endif
#ifdef SZPI_CAMERA_RAW_PROBE
#include "camera_probe.h"
#include <inttypes.h>
#include <string.h>
#endif

static const char *TAG = "drv.camera";

#define DRV_CAMERA_PIN_D0      GPIO_NUM_16
#define DRV_CAMERA_PIN_D1      GPIO_NUM_18
#define DRV_CAMERA_PIN_D2      GPIO_NUM_8
#define DRV_CAMERA_PIN_D3      GPIO_NUM_17
#define DRV_CAMERA_PIN_D4      GPIO_NUM_15
#define DRV_CAMERA_PIN_D5      GPIO_NUM_6
#define DRV_CAMERA_PIN_D6      GPIO_NUM_4
#define DRV_CAMERA_PIN_D7      GPIO_NUM_9
#define DRV_CAMERA_PIN_XCLK    GPIO_NUM_5
#define DRV_CAMERA_PIN_PCLK    GPIO_NUM_7
#define DRV_CAMERA_PIN_VSYNC   GPIO_NUM_3
#define DRV_CAMERA_PIN_HREF    GPIO_NUM_46
/* SCCB 与触摸 / IMU / PCA9557 同一条 I2C0（GPIO1/2），这里只作记录：
 * 实际由 .pin_sccb_sda = -1 让 esp32-camera 复用已有总线，不另建一条 */
#define DRV_CAMERA_PIN_SIOC    GPIO_NUM_2
#define DRV_CAMERA_PIN_SIOD    GPIO_NUM_1

#define DRV_CAMERA_XCLK_HZ     20000000
#define DRV_CAMERA_SCCB_PORT   0        /* I2C0：drv_i2c_bus_init() 建的那条 */
#define GC0308_OUTPUT_FORMAT   0x24     /* 第 0 页，位 4:0 为输出模式 */
#define GC0308_MODE_MASK       0x1f
#define GC0308_MODE_RGB565     0x06

static bool s_initialized = false;
/* 服务独占相机会话。只记住本次开机确认过的快档，不保留外设或帧缓冲。 */
static bool s_preview_fast_verified;
#ifdef SZPI_CAM_OPEN_CHECK
static atomic_int s_open_check_mode = 1;

void szpi_cam_open_check_mode(int mode)
{
    atomic_store(&s_open_check_mode, mode);
}
#endif

#define CAM_PLL_HZ          160000000u
#define CAM_FAST_XCLK_HZ    (CAM_PLL_HZ / 7u)
_Static_assert(CAM_PLL_HZ / CAM_FAST_XCLK_HZ == 7u && CAM_PLL_HZ <= 7u * 24000000u,
               "GC0308 XCLK must stay within the board rating");
#ifdef SZPI_CAM_PRESENT_CHECK
/* 前台诊断显式选择下一次预览的基线或高档，随后恢复日常策略。 */
static atomic_bool s_fast_next_preview = true;
static atomic_bool s_next_24plus = true;
static struct {
    bool active, candidate;
    uint32_t frames, repeats;
    uint64_t first_us, last_us;
} s_timing;

void szpi_cam_bench_fast_sensor(bool enable)
{
    atomic_store(&s_fast_next_preview, enable);
}

void szpi_cam_bench_24plus(bool on)
{
    atomic_store(&s_next_24plus, on);
}
#endif

static int gc0308_u12(sensor_t *s, int high)
{
    int hi = s->get_reg(s, high, 0x0f);
    int lo = s->get_reg(s, high + 1, 0xff);
    return hi < 0 || lo < 0 ? -1 : hi * 256 + lo;
}

/* GC0308 手册第 9、25、26 页。第 0 页，VGA 窗口先读出再做 1/2 抽样。
 * 行长 = HB + 42 + 648 + 4，帧长至少 488 + 12 行。914 个像素时钟时，
 * RGB565 的 125 行约为 10 ms；曝光级 250/500 行对应约 20/40 ms。 */
static const struct { uint8_t reg, base, fast; } timing[] = {
    {0xe2, 0, 0}, {0xe3, 120, 125}, {0xe4, 0, 0}, {0xe5, 254, 250},
    {0xe6, 1, 1}, {0xe7, 224, 244}, {0xe8, 1, 1}, {0xe9, 224, 244},
    {0xea, 1, 1}, {0xeb, 224, 244}, {0x01, 0x32, 0xdc}, {0x0f, 0x01, 0x00}
};

static esp_err_t verify_timing_table(sensor_t *s, bool fast)
{
    for (size_t i = 0; i < sizeof(timing) / sizeof(*timing); ++i) {
        int reg = timing[i].reg;
        /* 曝光级和步长的高字节仅低四位有效。0x0f 的两个半字节均有效。 */
        int mask = reg >= 0xe2 && !(reg & 1) ? 0x0f : 0xff;
        int expected = fast ? timing[i].fast : timing[i].base;
        int value = s->get_reg(s, reg, mask);
        if (value != expected) {
            ESP_LOGW(TAG, "timing24 reg=%02x read=%02x expected=%02x", reg, value, expected);
            return ESP_ERR_INVALID_RESPONSE;
        }
    }
    return ESP_OK;
}

static esp_err_t apply_24plus(sensor_t *s)
{
    int vb = s->get_reg(s, 0x02, 0xff), sh = s->get_reg(s, 0x12, 0xff);
    int width = gc0308_u12(s, 0x0b), height = gc0308_u12(s, 0x09);
    int aec = s->get_reg(s, 0xd2, 0xff), div = s->get_reg(s, 0x28, 0xff);
    const size_t count = sizeof(timing) / sizeof(*timing);
    if (vb != 12 || sh != 42 || width != 648 || height != 488 || aec != 0x90 || div != 0) {
        ESP_LOGW(TAG, "timing24 unexpected window=%dx%d vb_lo=%d sh=%d d2=%02x div28=%02x",
                 width, height, vb, sh, aec, div);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (verify_timing_table(s, false) != ESP_OK) return ESP_ERR_INVALID_RESPONSE;
    for (size_t i = 0; i < count; ++i) {
        if (timing[i].base == timing[i].fast) continue;
        int reg = timing[i].reg;
        int rc = s->set_reg(s, reg, reg == 0x0f ? 0x0f : 0xff, timing[i].fast);
        if (rc) {
            ESP_LOGW(TAG, "timing24 reg=%02x write_rc=%d expected=%02x", reg, rc, timing[i].fast);
            return ESP_ERR_INVALID_RESPONSE;
        }
    }
    /* 先归还至多两帧旧数据；允许最多六帧观察跨帧锁存，不重写寄存器。 */
    for (unsigned frames = 1; frames <= 6; ++frames) {
        camera_fb_t *warm = esp_camera_fb_get();
        if (!warm) return ESP_ERR_TIMEOUT;
        bool valid = warm->buf && warm->format == PIXFORMAT_RGB565 && warm->width == 320 &&
                     warm->height == 240 && warm->len == 320u * 240 * 2;
        esp_camera_fb_return(warm);
        if (!valid) return ESP_ERR_INVALID_SIZE;
        if (frames < 2) continue;
        int lo = s->get_reg(s, 0x01, 0xff);
        int shared = s->get_reg(s, 0x0f, 0xff);
        if (frames == 2 || frames == 6 || (lo == 0xdc && shared == 0))
            ESP_LOGI(TAG, "timing24 hb frames=%u reg01=%02x reg0f=%02x target=dc/00", frames, lo, shared);
        if (lo == 0xdc && shared == 0) break;
        if (frames == 6) return ESP_ERR_INVALID_RESPONSE;
    }
    if (s->get_reg(s, 0x02, 0xff) != vb || s->get_reg(s, 0xd2, 0xff) != aec)
        return ESP_ERR_INVALID_RESPONSE;
    return verify_timing_table(s, true);
}

#ifdef SZPI_CAM_PRESENT_CHECK
static void start_timing_probe(sensor_t *s, bool candidate)
{
    int hb = s->get_reg(s, 0x0f, 0x0f) * 256 + s->get_reg(s, 0x01, 0xff);
    ESP_LOGI(TAG, "timing24 candidate=%d hb=%d step=%d levels=%d/%d/%d/%d", candidate, hb,
             gc0308_u12(s, 0xe2), gc0308_u12(s, 0xe4), gc0308_u12(s, 0xe6),
             gc0308_u12(s, 0xe8), gc0308_u12(s, 0xea));
    s_timing.active = true;
    s_timing.candidate = candidate;
    s_timing.frames = s_timing.repeats = 0;
    s_timing.first_us = s_timing.last_us = 0;
}
#endif

#if CONFIG_IDF_TARGET_ESP32S3
static bool verify_preview_xclk(const camera_config_t *cfg)
{
    /* 取一次寄存器快照。S3 的 sel=3 是 PLL_F160M，当前 HAL 只写整数分频。 */
    const lcd_cam_cam_ctrl_reg_t ctrl = {.val = LCD_CAM.cam_ctrl.val};
    unsigned div = ctrl.cam_clkm_div_num;
    unsigned hz = ctrl.cam_clk_sel == 3 && div >= 2 && !ctrl.cam_clkm_div_a && !ctrl.cam_clkm_div_b
                      ? CAM_PLL_HZ / div : 0;
    ESP_LOGI(TAG, "xclk requested_hz=%u register_hz=%u sel=%u div=%u a=%u b=%u fb=%u",
             (unsigned)cfg->xclk_freq_hz, hz, (unsigned)ctrl.cam_clk_sel, div,
             (unsigned)ctrl.cam_clkm_div_a, (unsigned)ctrl.cam_clkm_div_b, (unsigned)cfg->fb_count);
    return hz == (unsigned)cfg->xclk_freq_hz;
}
#endif

#ifdef SZPI_CAMERA_RAW_PROBE
static struct {
    unsigned frames, pairs, changed, row_changed[2];
    uint16_t changed_bits;
    bool have_previous;
    int64_t pattern_seen_us;
    camera_probe_sample_t previous;
} s_probe;

static void probe_raw_frame(const camera_fb_t *fb)
{
    sensor_t *s = esp_camera_sensor_get();
    if (!s || s->id.PID != GC0308_PID || fb->format != PIXFORMAT_RGB565 ||
        fb->width != CAM_PROBE_W || fb->height != CAM_PROBE_H || s_probe.frames >= 96) return;
    camera_probe_sample_t now;
    if (!camera_probe_sample(fb->buf, fb->len, &now)) return;
    unsigned n = ++s_probe.frames;
    int64_t us = (int64_t)fb->timestamp.tv_sec * 1000000 + fb->timestamp.tv_usec;
    if (n == 1 || n % 8 == 0) {
        /* 前台探针只在第 0 页开测试图。仅读寄存器，不与它竞争页选择。 */
        int pattern = s->get_reg(s, 0x2e, 0xff);
        int format = s->get_reg(s, GC0308_OUTPUT_FORMAT, 0xff);
        int sync = s->get_reg(s, 0x26, 0xff);
        int clock_div = s->get_reg(s, 0x28, 0xff);
        ESP_LOGI(TAG, "raw n=%u direct=%d reg24=%02x reg26=%02x reg28=%02x reg2e=%02x",
                 n, esp_camera_get_psram_mode(), (unsigned)format, (unsigned)sync,
                 (unsigned)clock_div, (unsigned)pattern);
        if ((pattern & 3) == 1 && (format & GC0308_MODE_MASK) == GC0308_MODE_RGB565) {
            if (!s_probe.pattern_seen_us) s_probe.pattern_seen_us = us;
        } else {
            s_probe.pattern_seen_us = 0;
            s_probe.have_previous = false;
        }
    }
    bool settled = s_probe.pattern_seen_us && us - s_probe.pattern_seen_us >= 500000;
    uint16_t delta = 0;
    if (settled && s_probe.have_previous) {
        for (unsigned i = 0; i < CAM_PROBE_POINTS; ++i)
            delta |= now.pixels[i] ^ s_probe.previous.pixels[i];
        ++s_probe.pairs;
        s_probe.changed += delta != 0;
        s_probe.changed_bits |= delta;
        for (unsigned i = 0; i < 2; ++i)
            s_probe.row_changed[i] += now.row_hash[i] != s_probe.previous.row_hash[i];
    }
    if (n == 1 || n % 8 == 0 || (delta && s_probe.changed <= 3)) {
        ESP_LOGI(TAG, "raw n=%u ts=%" PRId64 " settled=%d words=%04x %04x %04x %04x %04x %04x %04x %04x "
                 "xor=%04x row119/120=%08" PRIx32 "/%08" PRIx32, n, us, settled,
                 now.pixels[0], now.pixels[1], now.pixels[2], now.pixels[3], now.pixels[4],
                 now.pixels[5], now.pixels[6], now.pixels[7], delta, now.row_hash[0], now.row_hash[1]);
    }
    s_probe.previous = now;
    s_probe.have_previous = settled;
}
#endif

static esp_err_t check_capture(const camera_config_t *cfg, bool preview)
{
    sensor_t *s = esp_camera_sensor_get();
    if (!s || s->status.framesize != cfg->frame_size || s->pixformat != cfg->pixel_format)
        return ESP_ERR_NOT_SUPPORTED;
    if (cfg->xclk_freq_hz == CAM_FAST_XCLK_HZ &&
        (s->id.PID != GC0308_PID || !esp_camera_get_psram_mode())) return ESP_ERR_NOT_SUPPORTED;
    /* HAL 先填 pixformat，只有读回寄存器才能区分等长的 YUV422 和 RGB565。 */
    if (s->id.PID == GC0308_PID && cfg->pixel_format == PIXFORMAT_RGB565 &&
        s->get_reg(s, GC0308_OUTPUT_FORMAT, GC0308_MODE_MASK) != GC0308_MODE_RGB565)
        return ESP_ERR_INVALID_RESPONSE;
#if CONFIG_IDF_TARGET_ESP32S3
    if (preview && !verify_preview_xclk(cfg)) return ESP_ERR_INVALID_RESPONSE;
#else
    (void)preview;
#endif
    if (cfg->fb_count == 2) {
        camera_fb_t *first = esp_camera_fb_get();
        if (!first) return ESP_ERR_TIMEOUT;
        bool valid = first->buf && first->format == PIXFORMAT_RGB565 && first->width == 320 &&
                     first->height == 240 && first->len == 320u * 240 * 2;
        esp_camera_fb_return(first);
        if (!valid) return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

static esp_err_t init_capture(camera_config_t *cfg, bool preview, bool try_fast, bool try_24plus,
                              bool hinted)
{
    bool retry_readback = true;
    bool restore_table = false;
    for (;;) {
        bool use_24plus = try_24plus && preview && cfg->xclk_freq_hz == CAM_FAST_XCLK_HZ &&
                          cfg->fb_count == 2 && cfg->fb_location == CAMERA_FB_IN_PSRAM &&
                          cfg->pixel_format == PIXFORMAT_RGB565 && cfg->frame_size == FRAMESIZE_QVGA &&
                          esp_camera_get_psram_mode();
        esp_err_t err = esp_camera_init(cfg);
        const bool opened = err == ESP_OK;
        if (opened) err = check_capture(cfg, preview);
#ifdef SZPI_CAM_OPEN_CHECK
        if (hinted && err == ESP_OK && atomic_load(&s_open_check_mode) == 2) {
            ESP_LOGI(TAG, "open_check injected fast validation failure");
            err = ESP_ERR_INVALID_RESPONSE;
        }
#endif
        sensor_t *s = opened ? esp_camera_sensor_get() : NULL;
        if (opened && (!s || s->id.PID != GC0308_PID || !esp_camera_get_psram_mode())) use_24plus = false;
        if (hinted && err == ESP_OK && !use_24plus) err = ESP_ERR_NOT_SUPPORTED;
        if (err == ESP_OK && use_24plus) err = apply_24plus(s);
        if (err == ESP_OK && restore_table && s->id.PID == GC0308_PID)
            err = verify_timing_table(s, false);
        if (err == ESP_OK) {
            if (!try_fast || cfg->fb_count != 2 || s->id.PID != GC0308_PID || !esp_camera_get_psram_mode()) {
                if (use_24plus) s_preview_fast_verified = true;
                ESP_LOGI(TAG, "initialized (PID 0x%02x, format %d, %ux%u, XCLK %u Hz, %u fb in PSRAM, %s, direct=%d, timing24=%d)",
                         s->id.PID, (int)cfg->pixel_format, (unsigned)resolution[cfg->frame_size].width,
                         (unsigned)resolution[cfg->frame_size].height, (unsigned)cfg->xclk_freq_hz,
                         (unsigned)cfg->fb_count, cfg->grab_mode == CAMERA_GRAB_LATEST ? "latest" : "when_empty",
                         esp_camera_get_psram_mode(), use_24plus);
#ifdef SZPI_CAM_PRESENT_CHECK
                if (preview && cfg->xclk_freq_hz == CAM_FAST_XCLK_HZ) start_timing_probe(s, use_24plus);
#endif
                return ESP_OK;
            }
        }
        if (preview && cfg->xclk_freq_hz == CAM_FAST_XCLK_HZ && err != ESP_OK)
            s_preview_fast_verified = false;
        /* 仅释放成功打开的 HAL。清理失败时不再开机；首帧已由 check_capture 归还。 */
        if (opened) {
            esp_err_t closed = esp_camera_deinit();
            if (closed != ESP_OK) return closed;
        }
        try_fast = false;
        if (hinted) {
            /* 提示失效后本次直接回安全档，不再尝试高档。 */
            ESP_LOGW(TAG, "verified preview unavailable (%s), retrying at 20 MHz", esp_err_to_name(err));
            cfg->xclk_freq_hz = DRV_CAMERA_XCLK_HZ;
            hinted = false;
        } else if (err == ESP_OK) {
            cfg->xclk_freq_hz = CAM_FAST_XCLK_HZ;
        } else if (use_24plus) {
            /* 复位会重新装载原厂表。保持 /7 和双缓冲，下一轮读回基线后才发布。 */
            ESP_LOGW(TAG, "timing24 failed (%s), reopening /7 with baseline timing", esp_err_to_name(err));
            try_24plus = false;
            restore_table = true;
        } else if (cfg->xclk_freq_hz == CAM_FAST_XCLK_HZ) {
            ESP_LOGW(TAG, "fast preview failed (%s), retrying at 20 MHz", esp_err_to_name(err));
            cfg->xclk_freq_hz = DRV_CAMERA_XCLK_HZ;
        } else if (cfg->fb_count == 2 && (err == ESP_ERR_NO_MEM || err == ESP_FAIL ||
                   err == ESP_ERR_TIMEOUT || err == ESP_ERR_INVALID_SIZE)) {
            ESP_LOGW(TAG, "preview 2 fb startup failed (%s), retrying 1 fb", esp_err_to_name(err));
            cfg->fb_count = 1;
            cfg->grab_mode = CAMERA_GRAB_WHEN_EMPTY;
        } else if (opened && err == ESP_ERR_INVALID_RESPONSE && retry_readback) {
            retry_readback = false;
            ESP_LOGW(TAG, "camera register readback failed, retrying at 20 MHz");
        } else {
            return err;
        }
    }
}

static esp_err_t init_camera(pixformat_t format, framesize_t size, bool preview)
{
    if (s_initialized) return ESP_ERR_INVALID_STATE;
    bool try_fast = preview;
    bool try_24plus = preview;
#ifdef SZPI_CAM_PRESENT_CHECK
    if (preview) try_24plus = atomic_exchange(&s_next_24plus, true);
    if (preview) try_fast = atomic_exchange(&s_fast_next_preview, true);
#endif

    /* PWDN 低有效：先给摄像头模块上电 */
    esp_err_t err = drv_pca9557_set_pin(DRV_PCA9557_DVP_PWDN, 0);
    if (err != ESP_OK) {
        return err;
    }

    camera_config_t cfg = {
        .pin_pwdn = -1,                 /* 由 PCA9557.BIT2 控制，不占 GPIO */
        .pin_reset = -1,                /* RST 为 NC */
        .pin_xclk = DRV_CAMERA_PIN_XCLK,
        /* sda 传 -1：esp32-camera 会走 SCCB_Use_Port()，用 sccb_i2c_port 上已有的
         * 总线（i2c_master_get_bus_handle），既不另建 I2C1、也不会把 GPIO1/2 从 I2C0
         * 手里抢走。若照默认传引脚，它会新建一条总线并接管 GPIO1/2 —— 相机一开，
         * 触摸（FT6336）、IMU（QMI8658）、IO 扩展（PCA9557）就全部失联，而且退出
         * App 也不恢复（I2C0 的引脚路由已经丢了） */
        .pin_sccb_sda = -1,
        .pin_sccb_scl = -1,
        .sccb_i2c_port = DRV_CAMERA_SCCB_PORT,
        .pin_d7 = DRV_CAMERA_PIN_D7,
        .pin_d6 = DRV_CAMERA_PIN_D6,
        .pin_d5 = DRV_CAMERA_PIN_D5,
        .pin_d4 = DRV_CAMERA_PIN_D4,
        .pin_d3 = DRV_CAMERA_PIN_D3,
        .pin_d2 = DRV_CAMERA_PIN_D2,
        .pin_d1 = DRV_CAMERA_PIN_D1,
        .pin_d0 = DRV_CAMERA_PIN_D0,
        .pin_vsync = DRV_CAMERA_PIN_VSYNC,
        .pin_href = DRV_CAMERA_PIN_HREF,
        .pin_pclk = DRV_CAMERA_PIN_PCLK,
        .xclk_freq_hz = DRV_CAMERA_XCLK_HZ,
        .ledc_timer = LEDC_TIMER_1,     /* 避开背光的 TIMER_0 */
        .ledc_channel = LEDC_CHANNEL_1, /* 避开背光的 CHANNEL_0 */
        .pixel_format = format,
        .frame_size = size,
        .jpeg_quality = 12,
        .fb_count = 1,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = CAMERA_GRAB_WHEN_EMPTY,
    };

    /* 两个缓存都独占对齐的缓存行；对应的 S3 DMA 兼容代码仅在此配置下链接。 */
#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_CAMERA_PSRAM_DMA
    if (preview && esp_camera_get_psram_mode()) {
        cfg.fb_count = 2;
        cfg.grab_mode = CAMERA_GRAB_LATEST;
    }
#else
    (void)preview;
#endif

    ESP_LOGI(TAG, "before init: dma-internal free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));

    bool hinted = s_preview_fast_verified && try_fast && try_24plus && cfg.fb_count == 2;
#if defined(SZPI_CAM_OPEN_CHECK)
    int mode = atomic_load(&s_open_check_mode);
    hinted = hinted && mode != 0;
    if (preview) ESP_LOGI(TAG, "open_check learned=%d direct=%d mode=%d",
                          s_preview_fast_verified, hinted, mode);
#elif defined(SZPI_CAM_PRESENT_CHECK)
    /* 保留既有诊断的阶段次序。 */
    hinted = false;
#endif
    if (hinted) cfg.xclk_freq_hz = CAM_FAST_XCLK_HZ;
    err = init_capture(&cfg, preview, try_fast && !hinted, try_24plus, hinted);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "camera init failed: %s", esp_err_to_name(err));
        drv_pca9557_set_pin(DRV_PCA9557_DVP_PWDN, 1);   /* 失败就掉电 */
        return err;
    }

    s_initialized = true;
#ifdef SZPI_CAMERA_RAW_PROBE
    memset(&s_probe, 0, sizeof(s_probe));
#endif
    return ESP_OK;
}

esp_err_t drv_camera_init(pixformat_t format, framesize_t size)
{
    return init_camera(format, size, false);
}

esp_err_t drv_camera_init_preview(void)
{
    return init_camera(PIXFORMAT_RGB565, FRAMESIZE_QVGA, true);
}

esp_err_t drv_camera_get_frame(camera_fb_t **out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    if (!s_initialized) return ESP_ERR_INVALID_STATE;

    *out = esp_camera_fb_get();
#ifdef SZPI_CAM_PRESENT_CHECK
    if (s_timing.active && *out && (*out)->buf && (*out)->format == PIXFORMAT_RGB565 &&
        (*out)->width == 320 && (*out)->height == 240 && (*out)->len == 320u * 240 * 2) {
        uint64_t us = (uint64_t)(*out)->timestamp.tv_sec * 1000000 + (*out)->timestamp.tv_usec;
        if (!s_timing.frames || us > s_timing.last_us) {
            if (!s_timing.frames) s_timing.first_us = us;
            s_timing.last_us = us;
            ++s_timing.frames;
        } else {
            ++s_timing.repeats;
        }
    }
#endif
#ifdef SZPI_CAMERA_RAW_PROBE
    if (*out) probe_raw_frame(*out);
#endif
    return (*out != NULL) ? ESP_OK : ESP_FAIL;
}

void drv_camera_return_frame(camera_fb_t *frame)
{
    if (frame != NULL) {
        esp_camera_fb_return(frame);
    }
}

esp_err_t drv_camera_deinit(void)
{
    if (!s_initialized) return ESP_OK;

#ifdef SZPI_CAM_PRESENT_CHECK
    if (s_timing.active) {
        sensor_t *s = esp_camera_sensor_get();
        uint64_t span = s_timing.last_us - s_timing.first_us;
        ESP_LOGI(TAG, "timing24 candidate=%d unique=%u nonmonotonic=%u span_us=%llu delivered_mfps=%u"
                 " exposure_lines=%d mean_y=%d", s_timing.candidate, (unsigned)s_timing.frames,
                 (unsigned)s_timing.repeats, (unsigned long long)span,
                 span ? (unsigned)((s_timing.frames - 1ULL) * 1000000000ULL / span) : 0u,
                 gc0308_u12(s, 0x03), s->get_reg(s, 0xd4, 0xff));
        s_timing.active = false;
    }
#endif
#ifdef SZPI_CAMERA_RAW_PROBE
    ESP_LOGI(TAG, "raw summary frames=%u settled_pairs=%u changed=%u xor=%04x row119/120_changed=%u/%u",
             s_probe.frames, s_probe.pairs, s_probe.changed, s_probe.changed_bits,
             s_probe.row_changed[0], s_probe.row_changed[1]);
#endif
    esp_err_t err = esp_camera_deinit();
    esp_err_t down = drv_pca9557_set_pin(DRV_PCA9557_DVP_PWDN, 1);   /* 掉电 */
    if (err != ESP_OK || down != ESP_OK) s_preview_fast_verified = false;
    s_initialized = false;
    return err;
}
