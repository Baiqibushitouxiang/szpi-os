/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#include "camera_audio_load.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "svc_audio.h"
#include "svc_event_bus.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *TAG = "check.cam_audio";
enum { RATE = 48000, CHANNELS = 2, SECONDS = 35, CHUNK = 4096, DATA = RATE * CHANNELS * 2 * SECONDS };
static char folder[48], path[64];
static bool own_folder, own_file, subscribed;
static atomic_uint errors;
static int64_t activated;

static void on_error(const svc_event_t *event, void *arg)
{
    (void)event;
    (void)arg;
    atomic_fetch_add(&errors, 1);
}

static bool audio_idle(void)
{
    return svc_audio_get_state() == SVC_AUDIO_STATE_IDLE && !xTaskGetHandle("svc_audio");
}

bool camera_audio_load_cleanup(void)
{
    if (!audio_idle()) return false;
    if (subscribed) svc_event_bus_unsubscribe(SVC_EVENT_AUDIO_PLAYBACK_ERROR, on_error);
    subscribed = false;
    if (own_file && unlink(path)) return false;
    own_file = false;
    if (own_folder && rmdir(folder)) return false;
    own_folder = false;
    return true;
}

/* 文件是静音 PCM，测真实读卡及 I2S 路径，不改变用户音量设置。 */
bool camera_audio_load_prepare(void)
{
    if (!audio_idle()) return false;
    for (unsigned i = 1; i <= 99; ++i) {
        snprintf(folder, sizeof(folder), "/sdcard/.cam-audio-check-%02u", i);
        if (!mkdir(folder, 0700)) { own_folder = true; break; }
        if (errno != EEXIST) return false;
    }
    if (!own_folder) return false;
    snprintf(path, sizeof(path), "%s/load.wav", folder);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    own_file = true;
#define LE16(x) ((x) & 255), (((x) >> 8) & 255)
#define LE32(x) LE16(x), LE16((x) >> 16)
    const uint8_t hdr[] = {
        'R','I','F','F', LE32(DATA + 36), 'W','A','V','E', 'f','m','t',' ',
        LE32(16), LE16(1), LE16(CHANNELS), LE32(RATE), LE32(RATE * CHANNELS * 2),
        LE16(CHANNELS * 2), LE16(16), 'd','a','t','a', LE32(DATA)
    };
#undef LE16
#undef LE32
    uint8_t *zero = heap_caps_aligned_calloc(64, 1, CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    bool ok = zero && write(fd, hdr, sizeof(hdr)) == sizeof(hdr);
    for (size_t left = DATA; ok && left;) {
        size_t n = left < CHUNK ? left : CHUNK;
        ok = write(fd, zero, n) == (ssize_t)n;
        left -= n;
    }
    heap_caps_free(zero);
    if (ok) ok = !fsync(fd);
    if (close(fd)) ok = false;
    subscribed = ok && svc_event_bus_subscribe(SVC_EVENT_AUDIO_PLAYBACK_ERROR, on_error, NULL) == ESP_OK;
    ESP_LOGI(TAG, "fixture ready=%d rate=%d channels=%d secs=%d payload=%d path=%s",
             subscribed, RATE, CHANNELS, SECONDS, DATA, path);
    return subscribed;
}

bool camera_audio_load_active(void)
{
    return svc_audio_get_state() == SVC_AUDIO_STATE_PLAYING && atomic_load(&errors) == 0;
}

bool camera_audio_load_start(void)
{
    if (!subscribed || !audio_idle()) return false;
    atomic_store(&errors, 0);
    activated = 0;
    const svc_audio_source_t src = { .type = SVC_AUDIO_SRC_FILE, .uri = path };
    if (svc_audio_play(&src) != ESP_OK) return false;
    for (unsigned i = 0; i < 100 && !camera_audio_load_active(); ++i) {
        if (audio_idle() || atomic_load(&errors)) return false;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!camera_audio_load_active()) return false;
    activated = esp_timer_get_time();
    return true;
}

bool camera_audio_load_end(void)
{
    const int64_t deadline = activated ? activated + (SECONDS + 4LL) * 1000000 : 0;
    while (!audio_idle() && esp_timer_get_time() < deadline)
        vTaskDelay(pdMS_TO_TICKS(25));
    bool natural = audio_idle();
    int64_t elapsed = activated ? esp_timer_get_time() - activated : 0;
    if (!natural) {
        svc_audio_stop();
        for (unsigned i = 0; !audio_idle() && i < 100; ++i)
            vTaskDelay(pdMS_TO_TICKS(25));
    }
    /* 给总线处理最后的播放错误；不单凭 IDLE 判断播放完成。 */
    vTaskDelay(pdMS_TO_TICKS(50));
    unsigned failed = atomic_load(&errors);
    bool ok = natural && !failed && elapsed >= (SECONDS - 1LL) * 1000000 &&
              elapsed < (SECONDS + 4LL) * 1000000;
    ESP_LOGI(TAG, "playback natural=%d idle=%d errors=%u observed_ms=%lld pass=%d",
             natural, audio_idle(), failed, (long long)(elapsed/1000), ok);
    return ok;
}
