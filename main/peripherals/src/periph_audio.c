/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Peripherals - 音频（ES8311 DAC / ES7210 ADC + I2S0）
 *
 * - 控制：ES8311、ES7210 都走 I2C0
 * - 数据：I2S0；MCLK GPIO38 / BCLK GPIO14 / WS GPIO13 / DOUT GPIO45（到 DAC）/ DIN GPIO12（从 ADC）
 * - 录音：ES7210 走接收通道（TDM 2 slot）
 * - 功放：PA_EN 由 PCA9557.BIT1 控制（静音时关闭）
 * - TX / RX 各自按需申请单工通道，会话结束后释放
 */

#include "periph_common.h"
#include "drv_common.h"
#include "esp_log.h"
#include "driver/i2s_std.h"
#include "driver/i2s_tdm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "periph.audio";

#define PERIPH_AUDIO_I2S_PORT    I2S_NUM_0
#define PERIPH_AUDIO_MCLK_GPIO   GPIO_NUM_38
#define PERIPH_AUDIO_BCLK_GPIO   GPIO_NUM_14
#define PERIPH_AUDIO_WS_GPIO     GPIO_NUM_13
#define PERIPH_AUDIO_DOUT_GPIO   GPIO_NUM_45
#define PERIPH_AUDIO_DIN_GPIO    GPIO_NUM_12

/* 会话所有者串行执行 set_format、读写、close；设置可以来自 UI 任务。 */
static SemaphoreHandle_t s_cfg_mux;
static uint8_t s_volume = 80;
static bool s_muted;
static i2s_chan_handle_t s_channel;
static periph_audio_dir_t s_dir;
static uint32_t s_rate;
static bool s_enabled;
static bool s_codec_used;
static bool s_has_pcm;

esp_err_t periph_audio_init(void)
{
    if (s_cfg_mux) return ESP_OK;
    static StaticSemaphore_t mutex_mem;
    s_cfg_mux = xSemaphoreCreateMutexStatic(&mutex_mem);

    /* 主控热复位不一定使 ES7210 断电；即使只进桌面也要明确关闭偏置。
     * PCA9557 初始化已关闭功放。ADC 缺席时 DAC 仍可独立使用。 */
    return drv_es7210_standby();
}

static esp_err_t apply_mute(bool mute)
{
    if (mute) {
        esp_err_t pa = periph_io_exp_set(PERIPH_IO_PA_EN, PERIPH_IO_LEVEL_LOW);
        esp_err_t dac = drv_es8311_set_mute(true);
        return pa != ESP_OK ? pa : dac;
    }
    esp_err_t err = drv_es8311_set_mute(false);
    if (err == ESP_OK) err = periph_io_exp_set(PERIPH_IO_PA_EN, PERIPH_IO_LEVEL_HIGH);
    return err;
}

static esp_err_t close_locked(void)
{
    esp_err_t err = ESP_OK;
    s_rate = 0;
    s_has_pcm = false;
    if (s_codec_used) {
        if (s_dir == PERIPH_AUDIO_DIR_RECORD) {
            err = drv_es7210_standby();
        } else {
            err = periph_io_exp_set(PERIPH_IO_PA_EN, PERIPH_IO_LEVEL_LOW);
            esp_err_t dac = drv_es8311_standby();
            if (dac != ESP_OK) err = dac;
        }
        s_codec_used = err != ESP_OK;
    }
    /* codec 写失败也要停 DMA / 时钟；保留未成功释放的通道，供下次重试。 */
    if (s_enabled) {
        esp_err_t step = i2s_channel_disable(s_channel);
        if (step != ESP_OK) return step;
        s_enabled = false;
    }
    if (s_channel) {
        esp_err_t step = i2s_del_channel(s_channel);
        if (step != ESP_OK) return step;
        s_channel = NULL;
    }
    return err;
}

static esp_err_t close_session_locked(void)
{
    esp_err_t err = close_locked();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "retry audio shutdown: %s", esp_err_to_name(err));
        err = close_locked();
    }
    return err;
}

esp_err_t periph_audio_close(void)
{
    if (!s_cfg_mux) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_cfg_mux, portMAX_DELAY);
    esp_err_t err = close_session_locked();
    xSemaphoreGive(s_cfg_mux);
    if (err != ESP_OK) ESP_LOGE(TAG, "audio close: %s", esp_err_to_name(err));
    return err;
}

static esp_err_t open_channel(periph_audio_dir_t dir, uint32_t rate)
{
    i2s_chan_config_t cfg = I2S_CHANNEL_DEFAULT_CONFIG(PERIPH_AUDIO_I2S_PORT, I2S_ROLE_MASTER);
    cfg.auto_clear = true;
    bool play = dir == PERIPH_AUDIO_DIR_PLAY;
    esp_err_t err = i2s_new_channel(&cfg, play ? &s_channel : NULL, play ? NULL : &s_channel);
    if (err != ESP_OK) return err;
    if (play) {
        i2s_std_config_t tx = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = { .mclk = PERIPH_AUDIO_MCLK_GPIO, .bclk = PERIPH_AUDIO_BCLK_GPIO,
                          .ws = PERIPH_AUDIO_WS_GPIO, .dout = PERIPH_AUDIO_DOUT_GPIO, .din = I2S_GPIO_UNUSED },
        };
        err = i2s_channel_init_std_mode(s_channel, &tx);
    } else {
        i2s_tdm_config_t rx = {
            .clk_cfg = I2S_TDM_CLK_DEFAULT_CONFIG(rate),
            .slot_cfg = I2S_TDM_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO,
                                                            I2S_TDM_SLOT0 | I2S_TDM_SLOT1),
            .gpio_cfg = { .mclk = PERIPH_AUDIO_MCLK_GPIO, .bclk = PERIPH_AUDIO_BCLK_GPIO,
                          .ws = PERIPH_AUDIO_WS_GPIO, .dout = I2S_GPIO_UNUSED, .din = PERIPH_AUDIO_DIN_GPIO },
        };
        err = i2s_channel_init_tdm_mode(s_channel, &rx);
    }
    if (err != ESP_OK) return err;
    err = i2s_channel_enable(s_channel);
    if (err != ESP_OK) return err;
    s_enabled = true;
    s_codec_used = true;
    if (!play) return drv_es7210_init(rate);

    err = drv_es8311_init(rate);
    if (err == ESP_OK) err = drv_es8311_set_volume(s_volume);
    if (err == ESP_OK) err = apply_mute(s_muted);
    return err;
}

esp_err_t periph_audio_set_format(periph_audio_dir_t dir, const periph_audio_format_t *fmt)
{
    if (!fmt || !fmt->sample_rate || (dir != PERIPH_AUDIO_DIR_PLAY && dir != PERIPH_AUDIO_DIR_RECORD))
        return ESP_ERR_INVALID_ARG;
    if (fmt->bit_width != 16 || fmt->channels < 1 || fmt->channels > 2)
        return ESP_ERR_NOT_SUPPORTED;
    if (!s_cfg_mux) return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_cfg_mux, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (s_rate && s_dir != dir) {
        err = ESP_ERR_INVALID_STATE;
    } else if (s_rate != (uint32_t)fmt->sample_rate) {
        err = close_session_locked();
        if (err == ESP_OK) {
            s_dir = dir;
            err = open_channel(dir, fmt->sample_rate);
            if (err == ESP_OK) {
                s_rate = fmt->sample_rate;
            } else {
                esp_err_t cleanup = close_session_locked();
                ESP_LOGE(TAG, "audio open failed: %s (cleanup: %s)",
                         esp_err_to_name(err), esp_err_to_name(cleanup));
            }
        }
    }
    xSemaphoreGive(s_cfg_mux);
    return err;
}

esp_err_t periph_audio_set_volume(uint8_t percent)
{
    if (!s_cfg_mux) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_cfg_mux, portMAX_DELAY);
    s_volume = percent > 100 ? 100 : percent;
    esp_err_t err = s_rate && s_dir == PERIPH_AUDIO_DIR_PLAY ? drv_es8311_set_volume(s_volume) : ESP_OK;
    xSemaphoreGive(s_cfg_mux);
    return err;
}

uint8_t periph_audio_get_volume(void)
{
    if (!s_cfg_mux) return s_volume;
    xSemaphoreTake(s_cfg_mux, portMAX_DELAY);
    uint8_t volume = s_volume;
    xSemaphoreGive(s_cfg_mux);
    return volume;
}

esp_err_t periph_audio_set_mute(bool mute)
{
    if (!s_cfg_mux) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_cfg_mux, portMAX_DELAY);
    s_muted = mute;
    esp_err_t err = s_rate && s_dir == PERIPH_AUDIO_DIR_PLAY ? apply_mute(mute) : ESP_OK;
    xSemaphoreGive(s_cfg_mux);
    return err;
}

esp_err_t periph_audio_write(const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (!data || !len) return ESP_ERR_INVALID_ARG;
    if (!s_enabled || s_dir != PERIPH_AUDIO_DIR_PLAY) return ESP_ERR_INVALID_STATE;
    size_t written = 0;
    esp_err_t err = i2s_channel_write(s_channel, data, len, &written, timeout_ms ? timeout_ms : portMAX_DELAY);
    if (written) s_has_pcm = true;
    return err == ESP_OK && written != len ? ESP_FAIL : err;
}

esp_err_t periph_audio_drain(void)
{
    if (!s_has_pcm) return ESP_OK;
    i2s_chan_info_t info;
    esp_err_t err = i2s_channel_get_info(s_channel, &info);
    if (err != ESP_OK) return err;
    static const uint8_t silence[512] = {0};
    size_t left = info.total_dma_buf_size;
    while (left) {
        size_t n = left < sizeof(silence) ? left : sizeof(silence);
        err = periph_audio_write(silence, n, 250);
        if (err != ESP_OK) return err;
        left -= n;
    }
    return ESP_OK;
}

esp_err_t periph_audio_read(uint8_t *data, size_t len, size_t *bytes_read, uint32_t timeout_ms)
{
    if (bytes_read) *bytes_read = 0;
    if (!data || !len) return ESP_ERR_INVALID_ARG;
    if (!s_enabled || s_dir != PERIPH_AUDIO_DIR_RECORD) return ESP_ERR_INVALID_STATE;
    size_t rd = 0;
    esp_err_t err = i2s_channel_read(s_channel, data, len, &rd, timeout_ms ? timeout_ms : portMAX_DELAY);
    if (bytes_read) *bytes_read = rd;
    return err;
}

esp_err_t periph_audio_rx_restart(void)
{
    if (!s_channel || s_dir != PERIPH_AUDIO_DIR_RECORD) return ESP_ERR_INVALID_STATE;
    if (s_enabled) {
        esp_err_t err = i2s_channel_disable(s_channel);
        if (err != ESP_OK) return err;
        s_enabled = false;
    }
    esp_err_t err = i2s_channel_enable(s_channel);
    s_enabled = err == ESP_OK;
    return err;
}
