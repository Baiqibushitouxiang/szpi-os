/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Services - 音频实现（播放 / 录音 / 音量）
 *
 * play_task 串行处理播放 / 录音请求：
 *   WAV（PCM 16-bit，单 / 双声道）→ periph_audio_write
 *   MP3（helix 解码）            → periph_audio_write
 *   HTTP(S) 链接（边下边播 MP3）  → esp_http_client 读 → helix 解码 → periph_audio_write
 *   TONE                        → 正弦波合成
 *   录音（ES7210）               → periph_audio_read 写入 WAV 文件
 *
 * 外部 PCM 流（SVC_AUDIO_SRC_STREAM）不经过本任务：调用方用
 * svc_audio_stream_start / svc_audio_write / svc_audio_stream_stop 直接借用播放通路。
 */

#include "svc_common.h"
#include "record_file.h"
#include "esp_heap_caps.h"
#include "freertos/idf_additions.h"
#include "esp_random.h"
#include <dirent.h>
#include <stdatomic.h>
#include "periph_common.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "mp3dec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_timer.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <math.h>

static const char *TAG = "svc.audio";

#define AUDIO_NS            "sys"
#define AUDIO_VOL_KEY       "volume"
#define AUDIO_MUTE_KEY      "muted"
/* 栈必须放内部 RAM（任务会写 NVS / TF 卡，flash 操作期间 cache 关闭，PSRAM 栈会崩），
 * 所以开不大：内部 RAM 要留给相机 DVP 的 7680 字节连续 DMA。链接播放的 TLS 握手因此
 * 另起临时任务，见 play_url()。 */
#define AUDIO_TASK_STACK    4096
#define AUDIO_TASK_PRIO     6
#define AUDIO_TASK_CORE     1
#define AUDIO_CHUNK         4096     /* 单次读取字节数 */
#define AUDIO_REC_READ_RETRY 5       /* 录音读失败的重试次数（每轮 200 ms 超时，约 1 s 余量） */
#define AUDIO_URI_MAX       256
#define AUDIO_SR_DEFAULT    SVC_AUDIO_SR_16K
#define AUDIO_PI            3.14159265f
#define AUDIO_HTTP_TIMEOUT_MS   10000   /* 链接播放：连接 / 单次读超时 */
#define AUDIO_STREAM_WAIT_MS    1000    /* 打开流时等待上一条播放退出 */
#define AUDIO_RECORD_MAX_SEC    3600    /* 单次录音时长上限 */
#define AUDIO_WRITE_TIMEOUT_MS  1000    /* 单次写 I2S 的超时：卡住时尽快收尾，不无限等 */
#define AUDIO_AMP_SETTLE_MS     150     /* 功放启动斜坡：PA_EN 拉高后要等这么久才出声 */

typedef struct {
    svc_audio_src_type_t type;
    char uri[AUDIO_URI_MAX];
    uint16_t tone_freq;
    uint32_t tone_duration_ms;
    bool record;             /* 本次请求是录音（uri 为目标文件，max_seconds 为时长上限） */
    uint32_t max_seconds;
    uint32_t session_id;
    bool test_tone;
} audio_msg_t;

/* 单槽命令和任务生灭都由 s_submit 保护。直接 PCM 流与该任务互斥。 */
static audio_msg_t s_pending;
static bool s_has_pending;
static bool s_worker;
static bool s_recording_job;
static SemaphoreHandle_t s_submit;
static SemaphoreHandle_t s_stream_io;
static bool s_stream_opening;
static bool s_cancel_open;
static atomic_bool s_stream_active;
static atomic_uint s_stream_generation;
static EventGroupHandle_t s_events;
#define AUDIO_WORKER_IDLE BIT0
#define AUDIO_RUN         BIT1
static portMUX_TYPE s_status_lock = portMUX_INITIALIZER_UNLOCKED;
static svc_meeting_status_t s_meeting;
_Static_assert(sizeof(svc_meeting_status_t) <= SVC_EVENT_DATA_MAX, "meeting event size");
static _Atomic svc_audio_state_t s_state = SVC_AUDIO_STATE_IDLE;
static atomic_bool s_stop_req;
static atomic_uchar s_volume = 80;
static atomic_bool s_muted;
static bool s_ready;

#define AUDIO_VOL_SAVE_US   1000000
static esp_timer_handle_t s_vol_timer;

static void vol_save_flush(void *arg)
{
    (void)arg;
    esp_err_t err = svc_settings_set_u8(AUDIO_NS, AUDIO_VOL_KEY, s_volume);
    if (err != ESP_OK) ESP_LOGW(TAG, "volume save: %s", esp_err_to_name(err));
}

/* ------------------------------ 状态 ------------------------------ */

static void enter_state(svc_audio_state_t st)
{
    s_state = st;
}

/* 记录连接准备错误，由任务统一收尾并发布事件。 */
static esp_err_t playback_fail(const char *what, const char *uri, esp_err_t err)
{
    ESP_LOGE(TAG, "%s failed: %s (%s)", what, (uri != NULL) ? uri : "-", esp_err_to_name(err));
    return err;
}

/* -------------------------------- WAV 解析 -------------------------------- */

typedef struct {
    uint32_t sample_rate;
    uint16_t channels;
    uint32_t data_size;
} wav_info_t;

static bool wav_parse(FILE *f, wav_info_t *info)
{
    uint8_t hdr[12];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) return false;
    if (memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) return false;

    uint8_t chunk[8];
    while (fread(chunk, 1, sizeof(chunk), f) == sizeof(chunk)) {
        uint32_t size = (uint32_t)chunk[4] | ((uint32_t)chunk[5] << 8)
                      | ((uint32_t)chunk[6] << 16) | ((uint32_t)chunk[7] << 24);

        if (memcmp(chunk, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (size < sizeof(fmt) || fread(fmt, 1, sizeof(fmt), f) != sizeof(fmt)) return false;

            uint16_t audio_format = (uint16_t)(fmt[0] | (fmt[1] << 8));
            info->channels = (uint16_t)(fmt[2] | (fmt[3] << 8));
            info->sample_rate = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8)
                              | ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            uint16_t bits = (uint16_t)(fmt[14] | (fmt[15] << 8));

            if (audio_format != 1 || bits != 16) return false;   /* 仅 PCM 16-bit */
            if (size > sizeof(fmt)) fseek(f, (long)(size - sizeof(fmt)), SEEK_CUR);
        } else if (memcmp(chunk, "data", 4) == 0) {
            info->data_size = size;
            return true;
        } else {
            fseek(f, (long)(size + (size & 1)), SEEK_CUR);        /* 块按偶数字节对齐 */
        }
    }
    return false;
}

/* -------------------------------- MP3 播放 -------------------------------- */

#define MP3_IN_BUF          (8 * 1024)                          /* 输入缓冲 */
#define MP3_OUT_SAMPLES     (MAX_NCHAN * MAX_NGRAN * MAX_NSAMP)  /* 单帧最大 PCM 样点数 */
#define MP3_REFILL_WATER    4096                                /* 缓冲低于此值就补数据 */

static bool has_suffix(const char *path, const char *suffix)
{
    size_t lp = strlen(path);
    size_t ls = strlen(suffix);
    if (lp < ls) return false;

    for (size_t i = 0; i < ls; i++) {
        char a = path[lp - ls + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

/* MP3 输入来源：本地文件或 HTTP(S) 边下边播 */
typedef struct {
    FILE *f;                          /* 文件来源（HTTP 时为 NULL） */
    esp_http_client_handle_t http;    /* HTTP 来源（文件时为 NULL） */
    bool eof;
} mp3_src_t;

/* 从输入来源读最多 max 字节，返回实际读到的字节数；读完 / 出错都置 eof */
static size_t mp3_src_read(mp3_src_t *s, uint8_t *dst, size_t max)
{
    if (s->http != NULL) {
        int rd = esp_http_client_read(s->http, (char *)dst, (int)max);
        if (rd <= 0) {
            if (rd < 0) ESP_LOGW(TAG, "http read error: %d", rd);
            s->eof = true;
            return 0;
        }
        return (size_t)rd;
    }

    size_t rd = fread(dst, 1, max, s->f);
    if (rd == 0) s->eof = true;
    return rd;
}

/* helix 解码 → 16-bit PCM → periph_audio_write；单声道帧复制成双声道。
 * 文件与 HTTP 链接共用这条通路，label 仅用于日志。 */
static esp_err_t mp3_play_core(mp3_src_t *src, const char *label)
{
    HMP3Decoder dec = MP3InitDecoder();
    uint8_t *in = malloc(MP3_IN_BUF);
    int16_t *out = malloc(MP3_OUT_SAMPLES * sizeof(int16_t));
    if (dec == NULL || in == NULL || out == NULL) {
        ESP_LOGE(TAG, "mp3 buffer alloc failed");
        if (dec != NULL) MP3FreeDecoder(dec);
        free(in);
        free(out);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = ESP_OK;
    uint8_t *p = in;                 /* 当前解析位置 */
    int left = 0;                    /* 缓冲中剩余字节 */
    int cur_rate = 0;
    uint32_t samples_out = 0;

    ESP_LOGI(TAG, "playing mp3 %s", label);
    enter_state(SVC_AUDIO_STATE_PLAYING);
    svc_event_bus_publish(SVC_EVENT_AUDIO_PLAYBACK_STARTED, NULL, 0);


    while (!s_stop_req) {
        xEventGroupWaitBits(s_events, AUDIO_RUN, pdFALSE, pdTRUE, portMAX_DELAY);
        if (s_stop_req) break;

        /* 补数据：把还没解析的部分搬到缓冲开头，再读满 */
        if (left < MP3_REFILL_WATER && !src->eof) {
            if (left > 0) memmove(in, p, (size_t)left);
            size_t rd = mp3_src_read(src, in + left, MP3_IN_BUF - (size_t)left);
            left += (int)rd;
            p = in;
        }
        if (left <= 0) break;                          /* 数据读完 */

        int off = MP3FindSyncWord(p, left);
        if (off < 0) {
            left = 0;                                  /* 没有同步字：整段丢掉继续读 */
            if (src->eof) break;
            continue;
        }
        p += off;
        left -= off;

        int err = MP3Decode(dec, &p, &left, out, 0);
        if (err == ERR_MP3_INDATA_UNDERFLOW) {
            if (src->eof) break;
            continue;                                  /* 补数据后再解 */
        }
        if (err != ERR_MP3_NONE) {
            /* 坏帧：往后挪一字节，避免下一次又找到同一帧原地打转 */
            if (left > 0) {
                p += 1;
                left -= 1;
            }
            continue;
        }

        MP3FrameInfo info;
        MP3GetLastFrameInfo(dec, &info);
        if (info.samprate <= 0 || info.nChans <= 0) continue;

        /* 采样率变了就重配 I2S + ES8311（44.1 k / 48 k / 16 k 都支持） */
        if (info.samprate != cur_rate) {
            periph_audio_format_t fmt = {
                .sample_rate = (periph_audio_sample_rate_t)info.samprate,
                .bit_width = 16,
                .channels = (uint8_t)(info.nChans == 1 ? 1 : 2),
            };
            esp_err_t ferr = periph_audio_set_format(PERIPH_AUDIO_DIR_PLAY, &fmt);
            if (ferr != ESP_OK) {
                ESP_LOGW(TAG, "mp3 %d Hz not supported: %s", info.samprate, esp_err_to_name(ferr));
                ret = ferr;
                break;
            }
            cur_rate = info.samprate;
        }

        int frames = info.outputSamps / info.nChans;
        if (info.nChans == 1) {
            for (int i = frames; i > 0; i--) {
                int16_t s = out[i - 1];
                out[2 * (i - 1)] = s;
                out[2 * (i - 1) + 1] = s;
            }
        }

        if (periph_audio_write((const uint8_t *)out,
                               (size_t)frames * 2 * sizeof(int16_t), AUDIO_WRITE_TIMEOUT_MS) != ESP_OK) {
            ret = ESP_FAIL;
            break;
        }
        samples_out += (uint32_t)frames;
    }

    free(out);
    free(in);
    MP3FreeDecoder(dec);

    ESP_LOGI(TAG, "mp3 %s: %u samples", (ret == ESP_OK) ? "done" : "aborted", (unsigned)samples_out);
    return ret;
}

static esp_err_t play_mp3(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "open failed: %s", path);
        return ESP_ERR_NOT_FOUND;
    }

    mp3_src_t src = { .f = f };
    esp_err_t ret = mp3_play_core(&src, path);
    fclose(f);
    return ret;
}

/* 链接的 TLS 握手（esp-tls / mbedTLS）栈开销大，而音频任务只有 4 KB 栈，所以握手丢给一个
 * 临时任务（6 KB，用完即退），音频任务只负责后续的流式读取 —— 栈开销回到本地文件那一档。 */
#define AUDIO_HTTP_TASK_STACK 6144

typedef struct {
    const char *url;
    esp_http_client_handle_t client;
    esp_err_t err;
    TaskHandle_t waiter;
} url_open_job_t;

static void url_open(url_open_job_t *job)
{

    const esp_http_client_config_t cfg = {
        .url = job->url,
        .timeout_ms = AUDIO_HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,   /* https 走内置证书 bundle */
    };

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        job->err = ESP_FAIL;
        return;
    }

    job->err = esp_http_client_open(c, 0);
    if (job->err != ESP_OK) {
        esp_http_client_cleanup(c);
        return;
    }

    if (esp_http_client_fetch_headers(c) < 0) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        job->err = ESP_FAIL;
        return;
    }

    const int status = esp_http_client_get_status_code(c);
    if (status < 200 || status >= 300) {
        ESP_LOGW(TAG, "http %d: %s", status, job->url);
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        job->err = ESP_ERR_INVALID_RESPONSE;
        return;
    }

    job->client = c;             /* 交给音频任务继续流式读取 */
    job->err = ESP_OK;
}

static void url_open_task(void *arg)
{
    url_open_job_t *job = arg;
    TaskHandle_t waiter = job->waiter;
    url_open(job);
    xTaskNotifyGive(waiter);
    vTaskDelete(NULL);
}

/* HTTP(S) 链接：临时任务打开连接，音频任务流式读取 → 同一个 MP3 解码通路 */
static esp_err_t play_url(const char *url)
{
    url_open_job_t job = { .url = url, .client = NULL, .waiter = xTaskGetCurrentTaskHandle() };

    if (xTaskCreate(url_open_task, "audio.http", AUDIO_HTTP_TASK_STACK, &job,
                    AUDIO_TASK_PRIO, NULL) != pdPASS) {
        return playback_fail("http task", url, ESP_ERR_NO_MEM);
    }

    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    if (job.client == NULL) {
        return playback_fail("http open", url, job.err);
    }

    ESP_LOGI(TAG, "streaming %s", url);
    mp3_src_t src = { .http = job.client };
    const esp_err_t err = mp3_play_core(&src, url);

    esp_http_client_close(job.client);
    esp_http_client_cleanup(job.client);
    return err;
}

static esp_err_t play_file(const char *path)
{
    if (has_suffix(path, ".mp3")) {
        return play_mp3(path);
    }

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "open failed: %s", path);
        return ESP_ERR_NOT_FOUND;
    }

    wav_info_t wav = { 0 };
    if (!wav_parse(f, &wav) || wav.data_size == 0) {
        ESP_LOGE(TAG, "unsupported WAV (need PCM 16-bit): %s", path);
        fclose(f);
        return ESP_ERR_INVALID_ARG;
    }

    periph_audio_format_t fmt = {
        .sample_rate = (periph_audio_sample_rate_t)wav.sample_rate,
        .bit_width = 16,
        .channels = (uint8_t)(wav.channels == 1 ? 1 : 2),
    };
    esp_err_t err = periph_audio_set_format(PERIPH_AUDIO_DIR_PLAY, &fmt);
    if (err != ESP_OK) {
        fclose(f);
        return err;
    }

    uint8_t *buf = malloc(AUDIO_CHUNK * 2);
    if (buf == NULL) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }


    ESP_LOGI(TAG, "playing %s (%u Hz, %u ch)", path, (unsigned)wav.sample_rate, wav.channels);
    enter_state(SVC_AUDIO_STATE_PLAYING);
    svc_event_bus_publish(SVC_EVENT_AUDIO_PLAYBACK_STARTED, NULL, 0);

    uint32_t remaining = wav.data_size;
    bool ok = true;

    while (remaining > 0 && !s_stop_req) {
        xEventGroupWaitBits(s_events, AUDIO_RUN, pdFALSE, pdTRUE, portMAX_DELAY);
        if (s_stop_req) break;

        size_t want = (remaining > AUDIO_CHUNK) ? AUDIO_CHUNK : remaining;
        size_t rd = fread(buf, 1, want, f);
        if (rd == 0) break;
        remaining -= (uint32_t)rd;

        size_t out_len = rd;
        if (wav.channels == 1) {
            size_t frames = rd / 2;
            for (size_t i = frames; i > 0; i--) {
                int16_t s = ((int16_t *)buf)[i - 1];
                ((int16_t *)buf)[2 * (i - 1)] = s;
                ((int16_t *)buf)[2 * (i - 1) + 1] = s;
            }
            out_len = frames * 4;
        }

        if (periph_audio_write(buf, out_len, AUDIO_WRITE_TIMEOUT_MS) != ESP_OK) {
            ok = false;
            break;
        }
    }

    free(buf);
    fclose(f);


    return ok ? ESP_OK : ESP_FAIL;
}

static esp_err_t play_tone(uint16_t freq, uint32_t ms)
{
    if (freq == 0) freq = 1000;
    if (ms == 0) ms = 200;

    periph_audio_format_t fmt = {
        .sample_rate = (periph_audio_sample_rate_t)AUDIO_SR_DEFAULT, .bit_width = 16, .channels = 2,
    };
    esp_err_t err = periph_audio_set_format(PERIPH_AUDIO_DIR_PLAY, &fmt);
    if (err != ESP_OK) return err;

    uint8_t *buf = malloc(AUDIO_CHUNK * 2);
    if (buf == NULL) return ESP_ERR_NO_MEM;


    /* 功放（NS4150B）从 PA_EN 拉高到真正出声有几百毫秒的启动斜坡：提示音很短，不等这段
     * 就会被斜坡整段吃掉（表现是"响了但听不到"）。等够再写 PCM，和开机提示音一个做法。 */
    vTaskDelay(pdMS_TO_TICKS(AUDIO_AMP_SETTLE_MS));

    enter_state(SVC_AUDIO_STATE_PLAYING);
    svc_event_bus_publish(SVC_EVENT_AUDIO_PLAYBACK_STARTED, NULL, 0);

    const uint32_t sr = (uint32_t)AUDIO_SR_DEFAULT;
    uint32_t total = (uint32_t)((uint64_t)sr * ms / 1000);
    int16_t *pcm = (int16_t *)buf;
    uint32_t done = 0;

    bool ok = true;
    while (done < total && !s_stop_req) {
        xEventGroupWaitBits(s_events, AUDIO_RUN, pdFALSE, pdTRUE, portMAX_DELAY);
        if (s_stop_req) break;
        uint32_t n = total - done;
        if (n > AUDIO_CHUNK / 4) n = AUDIO_CHUNK / 4;

        for (uint32_t i = 0; i < n; i++) {
            int16_t v = (int16_t)(sinf(2.0f * AUDIO_PI * (float)freq * (float)(done + i) / (float)sr) * 10000.0f);
            pcm[2 * i] = v;
            pcm[2 * i + 1] = v;
        }

        if (periph_audio_write(buf, n * 4, AUDIO_WRITE_TIMEOUT_MS) != ESP_OK) {
            ok = false;
            break;
        }
        done += n;
    }

    free(buf);
    return ok ? ESP_OK : ESP_FAIL;
}

/* ------------------------------ 录音（ES7210） ------------------------------ */

#define AUDIO_REC_RING_SIZE   (64 * 1024)
#define AUDIO_REC_WRITE_STACK 4096
#define AUDIO_REC_WRITE_CORE  ((AUDIO_TASK_CORE == 0) ? 1 : 0)

typedef struct {
    uint8_t *buf;
    atomic_uint head;
    atomic_uint tail;
    atomic_bool done;
    atomic_bool writer_done;
    atomic_int write_error;
    svc_record_error_t capture_error;
    record_file_t file;
} rec_ring_t;

static rec_ring_t s_rec_ring;

svc_meeting_status_t svc_audio_meeting_status(void)
{
    portENTER_CRITICAL(&s_status_lock);
    svc_meeting_status_t status = s_meeting;
    portEXIT_CRITICAL(&s_status_lock);
    return status;
}

static bool meeting_active(svc_meeting_state_t state)
{
    return state == SVC_MEETING_STARTING || state == SVC_MEETING_RECORDING ||
           state == SVC_MEETING_SAVING;
}

esp_err_t svc_audio_meeting_stop(uint32_t session_id)
{
    portENTER_CRITICAL(&s_status_lock);
    bool match = session_id == s_meeting.session_id && meeting_active(s_meeting.state);
    if (match) s_meeting.state = SVC_MEETING_SAVING;
    portEXIT_CRITICAL(&s_status_lock);
    return match ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t svc_audio_meeting_recover(const char *root, unsigned *recovered,
                                    svc_record_error_t *failure)
{
    if (!root || !recovered || !failure ||
        (strcmp(root, "/sdcard") && strcmp(root, "/internal"))) return ESP_ERR_INVALID_ARG;
    *recovered = 0;
    *failure = SVC_REC_OK;
    DIR *dir = opendir(root);
    if (!dir) return ESP_ERR_NOT_FOUND;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) *failure = SVC_REC_IO;
            break;
        }
        uint32_t id;
        if (!record_part_id(entry->d_name, &id)) continue;
        svc_meeting_status_t status = svc_audio_meeting_status();
        if (id == status.session_id && meeting_active(status.state)) continue;
        svc_record_error_t err = record_file_recover(root, entry->d_name);
        if (err) {
            *failure = err;
            ESP_LOGW(TAG, "recover %s/%s: %d", root, entry->d_name, err);
        } else {
            ++*recovered;
        }
    }
    if (closedir(dir) < 0) *failure = SVC_REC_IO;
    return *failure ? ESP_FAIL : ESP_OK;
}

/* 同名会议可能来自另一次启动；即使第一段被删，也不能与留下的段混在一起。 */
static svc_record_error_t meeting_prepare(record_file_t *file)
{
    svc_storage_info_t info;
    file->path = "/sdcard";
    esp_err_t err = svc_storage_get_info(SVC_STORAGE_TF_CARD, &info);
    if (!file->test_tone && err == ESP_ERR_INVALID_STATE) {
        file->path = "/internal";
        err = svc_storage_get_info(SVC_STORAGE_INTERNAL_FLASH, &info);
    }
    if (err != ESP_OK) return SVC_REC_IO;
    portENTER_CRITICAL(&s_status_lock);
    s_meeting.free_at_start = info.free_bytes;
    portEXIT_CRITICAL(&s_status_lock);
    if (info.free_bytes < 48) return SVC_REC_NO_SPACE;
    DIR *dir = opendir(file->path);
    if (!dir) return SVC_REC_IO;
    char prefix[16];
    snprintf(prefix, sizeof(prefix), "REC_%c%08X_", file->test_tone ? 'T' : 'M',
             (unsigned)file->session_id);
    svc_record_error_t result = SVC_REC_OK;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) result = SVC_REC_IO;
            break;
        }
        if (strncasecmp(entry->d_name, prefix, strlen(prefix)) == 0) {
            result = SVC_REC_IO;
            break;
        }
    }
    if (closedir(dir) < 0) result = SVC_REC_IO;
    return result;
}

/* 单生产者与单消费者各自推进一个位置；发布前写完 PCM，回收前写完文件。 */
static bool rec_ring_push(rec_ring_t *r, const uint8_t *data, size_t len)
{
    unsigned head = atomic_load(&r->head);
    unsigned used = head - atomic_load(&r->tail);
    if (len > AUDIO_REC_RING_SIZE - used) return false;
    size_t idx = head % AUDIO_REC_RING_SIZE;
    size_t first = AUDIO_REC_RING_SIZE - idx;
    if (first > len) first = len;
    memcpy(r->buf + idx, data, first);
    memcpy(r->buf, data + first, len - first);
    atomic_store(&r->head, head + len);
    return true;
}

static void rec_write_task(void *arg)
{
    rec_ring_t *r = arg;
    const bool tf = strncmp(r->file.path, "/sdcard", 7) == 0 &&
                    (r->file.path[7] == '/' || r->file.path[7] == '\0');
    svc_record_error_t err = SVC_REC_OK;
    while (!err) {
        /* 先看 done 再取 head，保证最后一块入环后才退出。 */
        bool done = atomic_load(&r->done);
        unsigned tail = atomic_load(&r->tail);
        unsigned used = atomic_load(&r->head) - tail;
        if (used == 0) {
            if (done) break;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        size_t idx = tail % AUDIO_REC_RING_SIZE;
        size_t first = AUDIO_REC_RING_SIZE - idx;
        if (first > used) first = used;
        uint32_t segments = r->file.segments;
        err = record_file_append(&r->file, r->buf + idx, first);
        atomic_store(&r->tail, tail + first);
        if (r->file.session_id && segments != r->file.segments) {
            portENTER_CRITICAL(&s_status_lock);
            s_meeting.segments = r->file.segments;
            s_meeting.committed_bytes = r->file.committed;
            portEXIT_CRITICAL(&s_status_lock);
        }
    }
    if (!err && (!r->file.session_id || !r->capture_error)) {
        err = record_file_finish(&r->file);
    }
    record_file_abort(&r->file);
    atomic_store(&r->write_error, err);
    atomic_store(&r->writer_done, true);
    if (tf) vTaskDeleteWithCaps(NULL);
    else vTaskDelete(NULL);
}

static svc_record_error_t record_wav(const audio_msg_t *msg, rec_ring_t *ring)
{
    record_file_t *file = &ring->file;
    *file = (record_file_t){ .fd = -1, .path = msg->uri, .session_id = msg->session_id,
                             .test_tone = msg->test_tone };
    bool meeting = msg->session_id != 0;
    if (meeting) {
        if (svc_audio_meeting_status().state == SVC_MEETING_SAVING) return SVC_REC_EMPTY;
        svc_record_error_t err = meeting_prepare(file);
        if (err) return err;
    }
    periph_audio_format_t fmt = {
        .sample_rate = (periph_audio_sample_rate_t)AUDIO_SR_DEFAULT, .bit_width = 16, .channels = 2,
    };
    bool capturing = false;

    uint8_t *buf = malloc(AUDIO_CHUNK);
    ring->buf = malloc(AUDIO_REC_RING_SIZE);
    svc_record_error_t err = SVC_REC_MEMORY;
    if (!buf || !ring->buf) goto cleanup;
    if (!msg->test_tone) {
        if (s_stop_req || (meeting && svc_audio_meeting_status().state == SVC_MEETING_SAVING)) {
            err = SVC_REC_EMPTY;
            goto cleanup;
        }
        if (periph_audio_set_format(PERIPH_AUDIO_DIR_RECORD, &fmt) != ESP_OK) {
            err = SVC_REC_CAPTURE;
            goto cleanup;
        }
        capturing = true;
    }
    err = record_file_open(file);
    if (err) goto cleanup;
    atomic_store(&ring->head, 0);
    atomic_store(&ring->tail, 0);
    atomic_store(&ring->done, false);
    atomic_store(&ring->writer_done, false);
    atomic_store(&ring->write_error, SVC_REC_OK);
    ring->capture_error = SVC_REC_OK;
    const bool tf = strncmp(file->path, "/sdcard", 7) == 0 &&
                    (file->path[7] == '/' || file->path[7] == '\0');
    BaseType_t writer = tf ?
        xTaskCreatePinnedToCoreWithCaps(rec_write_task, "audio.wr", AUDIO_REC_WRITE_STACK, ring,
                                       AUDIO_TASK_PRIO - 1, NULL, AUDIO_REC_WRITE_CORE,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) :
        xTaskCreatePinnedToCore(rec_write_task, "audio.wr", AUDIO_REC_WRITE_STACK, ring,
                               AUDIO_TASK_PRIO - 1, NULL, AUDIO_REC_WRITE_CORE);
    if (writer != pdPASS) {
        err = SVC_REC_MEMORY;
        goto cleanup;
    }

    if (meeting) {
        portENTER_CRITICAL(&s_status_lock);
        if (s_meeting.state == SVC_MEETING_STARTING) s_meeting.state = SVC_MEETING_RECORDING;
        portEXIT_CRITICAL(&s_status_lock);
    }
    enter_state(SVC_AUDIO_STATE_RECORDING);
    svc_event_bus_publish(SVC_EVENT_AUDIO_RECORD_STARTED, NULL, 0);

    uint64_t limit = (meeting && !msg->test_tone) ? UINT64_MAX :
                     (uint64_t)REC_BYTES_PER_SEC * msg->max_seconds;
    TickType_t tone_tick = xTaskGetTickCount();
    /* 每 50 ms 恰好 800 帧、50 个周期；重复使用同一块，跨段相位连续。 */
    const unsigned tone_chunk = REC_BYTES_PER_SEC / 20;
    if (msg->test_tone) {
        static const int16_t sine[16] = {0,3135,5793,7568,8192,7568,5793,3135,
                                         0,-3135,-5793,-7568,-8192,-7568,-5793,-3135};
        int16_t *pcm = (int16_t *)buf;
        for (unsigned i = 0; i < tone_chunk / 4; ++i)
            pcm[2*i] = pcm[2*i+1] = sine[i % 16];
    }
    uint64_t total = 0;
    unsigned fails = 0;
    bool dropped = false;
    while (!s_stop_req && !atomic_load(&ring->writer_done) && total < limit) {
        if (meeting && svc_audio_meeting_status().state == SVC_MEETING_SAVING) break;
        size_t rd = 0;
        size_t want = limit - total < AUDIO_CHUNK ? (size_t)(limit - total) : AUDIO_CHUNK;
        if (msg->test_tone) {
            vTaskDelayUntil(&tone_tick, pdMS_TO_TICKS(50));
            rd = want < tone_chunk ? want : tone_chunk;
        } else {
            periph_audio_read(buf, want, &rd, 200);
        }
        if (rd) {
            fails = 0;
            if (!rec_ring_push(ring, buf, rd)) {
                dropped = true;
                if (meeting) break;
            }
            total += rd;
            if (meeting) {
                portENTER_CRITICAL(&s_status_lock);
                s_meeting.seconds = (uint32_t)(total / REC_BYTES_PER_SEC);
                portEXIT_CRITICAL(&s_status_lock);
            }
        } else if (!s_stop_req && !(meeting && svc_audio_meeting_status().state == SVC_MEETING_SAVING)) {
            if (++fails > AUDIO_REC_READ_RETRY) {
                err = SVC_REC_CAPTURE;
                break;
            }
            periph_audio_rx_restart();
        }
    }
    if (capturing) {
        if (periph_audio_close() != ESP_OK) err = SVC_REC_CAPTURE;
        capturing = false;
    }
    if (dropped) err = SVC_REC_OVERRUN;
    if (msg->test_tone && !err && total < limit) err = SVC_REC_CANCELLED;
    if (meeting) svc_audio_meeting_stop(msg->session_id);
    ring->capture_error = err;
    atomic_store(&ring->done, true);
    while (!atomic_load(&ring->writer_done)) vTaskDelay(pdMS_TO_TICKS(10));
    if (atomic_load(&ring->write_error)) err = atomic_load(&ring->write_error);
    enter_state(SVC_AUDIO_STATE_IDLE);
    svc_event_bus_publish(SVC_EVENT_AUDIO_RECORD_FINISHED, NULL, 0);

cleanup:
    if (capturing && periph_audio_close() != ESP_OK) err = SVC_REC_CAPTURE;
    record_file_abort(file);
    free(buf);
    free(ring->buf);
    return err;
}

static void run_recording(const audio_msg_t *msg)
{
    svc_record_error_t err = record_wav(msg, &s_rec_ring);
    if (err) ESP_LOGW(TAG, "record %08X failed (%d)", (unsigned)msg->session_id, err);
    if (msg->session_id) {
        portENTER_CRITICAL(&s_status_lock);
        s_meeting.error = err;
        s_meeting.segments = s_rec_ring.file.segments;
        s_meeting.committed_bytes = s_rec_ring.file.committed;
        s_meeting.state = err ? SVC_MEETING_FAILED : SVC_MEETING_SAVED;
        svc_meeting_status_t result = s_meeting;
        portEXIT_CRITICAL(&s_status_lock);
        svc_event_bus_publish(SVC_EVENT_AUDIO_MEETING_FINISHED, &result, sizeof(result));
    }
}
/* -------------------------------- play_task -------------------------------- */

static void audio_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_submit, portMAX_DELAY);
        if (!s_has_pending) {
            s_worker = false;
            s_recording_job = false;
            xEventGroupSetBits(s_events, AUDIO_WORKER_IDLE);
            xSemaphoreGive(s_submit);
            vTaskDelete(NULL);
            return;
        }
        audio_msg_t msg = s_pending;
        s_has_pending = false;
        s_stop_req = false;
        s_recording_job = msg.record;
        xEventGroupSetBits(s_events, AUDIO_RUN);
        xSemaphoreGive(s_submit);

        if (msg.record) {
            run_recording(&msg);
            continue;
        }
        esp_err_t err;
        if (msg.type == SVC_AUDIO_SRC_FILE) err = play_file(msg.uri);
        else if (msg.type == SVC_AUDIO_SRC_URL) err = play_url(msg.uri);
        else err = play_tone(msg.tone_freq, msg.tone_duration_ms);

        bool started = s_state != SVC_AUDIO_STATE_IDLE;
        if (started && !s_stop_req && err == ESP_OK) err = periph_audio_drain();
        esp_err_t closed = periph_audio_close();
        enter_state(SVC_AUDIO_STATE_IDLE);
        if (err != ESP_OK || closed != ESP_OK) svc_event_bus_publish(SVC_EVENT_AUDIO_PLAYBACK_ERROR, NULL, 0);
        if (started) svc_event_bus_publish(SVC_EVENT_AUDIO_PLAYBACK_FINISHED, NULL, 0);
    }
}

/* 持有 s_submit；只有创建成功才提交命令，空队列时任务自行退出。 */
static esp_err_t enqueue_locked(const audio_msg_t *msg)
{
    if (!s_worker) {
        if (xTaskCreatePinnedToCore(audio_task, "svc_audio", AUDIO_TASK_STACK, NULL,
                                    AUDIO_TASK_PRIO, NULL, AUDIO_TASK_CORE) != pdPASS)
            return ESP_ERR_NO_MEM;
        s_worker = true;
        xEventGroupClearBits(s_events, AUDIO_WORKER_IDLE);
    }
    s_pending = *msg;
    s_has_pending = true;
    s_stop_req = true;
    xEventGroupSetBits(s_events, AUDIO_RUN);
    return ESP_OK;
}

static esp_err_t stream_close_locked(bool drain)
{
    s_stream_active = false;
    ++s_stream_generation;
    xEventGroupSetBits(s_events, AUDIO_RUN);
    xSemaphoreTake(s_stream_io, portMAX_DELAY);
    esp_err_t err = drain ? periph_audio_drain() : ESP_OK;
    esp_err_t closed = periph_audio_close();
    xSemaphoreGive(s_stream_io);
    enter_state(SVC_AUDIO_STATE_IDLE);
    svc_event_bus_publish(SVC_EVENT_AUDIO_PLAYBACK_FINISHED, NULL, 0);
    return err != ESP_OK ? err : closed;
}

static esp_err_t submit_audio(const audio_msg_t *msg)
{
    xSemaphoreTake(s_submit, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (!s_stream_opening && !meeting_active(svc_audio_meeting_status().state) &&
        !(msg->record && (s_stream_active || s_recording_job || (s_has_pending && s_pending.record)))) {
        err = s_stream_active ? stream_close_locked(false) : ESP_OK;
        if (err == ESP_OK) err = enqueue_locked(msg);
    }
    xSemaphoreGive(s_submit);
    return err;
}

static esp_err_t start_meeting(uint32_t *session_id, bool test_tone)
{
    if (!session_id) return ESP_ERR_INVALID_ARG;
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_submit, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (!s_stream_active && !s_stream_opening && !s_recording_job && !(s_has_pending && s_pending.record) &&
        !meeting_active(svc_audio_meeting_status().state)) {
        uint32_t id = esp_random();
        uint32_t previous = svc_audio_meeting_status().session_id;
        if (!id || id == previous) id = previous == UINT32_MAX ? 1 : previous + 1;
        audio_msg_t msg = { .record = true, .session_id = id, .test_tone = test_tone,
                            .max_seconds = test_tone ? 3600 : 0 };
        portENTER_CRITICAL(&s_status_lock);
        s_meeting = (svc_meeting_status_t){ .session_id = id, .state = SVC_MEETING_STARTING };
        portEXIT_CRITICAL(&s_status_lock);
        err = enqueue_locked(&msg);
        if (err == ESP_OK) {
            *session_id = id;
        } else {
            portENTER_CRITICAL(&s_status_lock);
            s_meeting.state = SVC_MEETING_FAILED;
            s_meeting.error = SVC_REC_MEMORY;
            portEXIT_CRITICAL(&s_status_lock);
        }
    }
    xSemaphoreGive(s_submit);
    return err;
}

esp_err_t svc_audio_meeting_start(uint32_t *session_id)
{
    return start_meeting(session_id, false);
}

esp_err_t svc_audio_meeting_test_tone_start(uint32_t *session_id)
{
    return start_meeting(session_id, true);
}

esp_err_t svc_audio_init(void)
{
    if (s_ready) return ESP_OK;
    static StaticSemaphore_t submit_mem, io_mem;
    static StaticEventGroup_t events_mem;
    s_submit = xSemaphoreCreateMutexStatic(&submit_mem);
    s_stream_io = xSemaphoreCreateMutexStatic(&io_mem);
    s_events = xEventGroupCreateStatic(&events_mem);
    xEventGroupSetBits(s_events, AUDIO_WORKER_IDLE | AUDIO_RUN);
    const esp_timer_create_args_t timer = { .callback = vol_save_flush, .name = "audio.vol" };
    esp_err_t err = esp_timer_create(&timer, &s_vol_timer);
    if (err != ESP_OK) return err;

    uint8_t vol, muted;
    svc_settings_get_u8(AUDIO_NS, AUDIO_VOL_KEY, &vol, 80);
    svc_settings_get_u8(AUDIO_NS, AUDIO_MUTE_KEY, &muted, 0);
    s_volume = vol > 100 ? 100 : vol;
    s_muted = muted != 0;
    periph_audio_set_volume(s_volume);
    periph_audio_set_mute(s_muted);

    s_ready = true;
    ESP_LOGI(TAG, "initialized (volume=%u%%, mute=%d)", (unsigned)s_volume, (int)s_muted);
    return ESP_OK;
}

esp_err_t svc_audio_play(const svc_audio_source_t *src)
{
    if (src == NULL) return ESP_ERR_INVALID_ARG;
    if (!s_ready) return ESP_ERR_INVALID_STATE;

    if (src->type == SVC_AUDIO_SRC_STREAM) {
        /* 外部 PCM 流：svc_audio_source_t 不带格式，用默认 16 kHz 双声道打开，
         * 需要别的采样率请直接调 svc_audio_stream_start(&fmt)。 */
        svc_audio_format_t fmt = {
            .sample_rate = AUDIO_SR_DEFAULT, .bit_width = 16, .channels = 2,
        };
        return svc_audio_stream_start(&fmt);
    }

    if (src->type != SVC_AUDIO_SRC_FILE && src->type != SVC_AUDIO_SRC_URL &&
        src->type != SVC_AUDIO_SRC_TONE) {
        ESP_LOGW(TAG, "source type %d not supported", src->type);
        return ESP_ERR_NOT_SUPPORTED;
    }
    if ((src->type == SVC_AUDIO_SRC_FILE || src->type == SVC_AUDIO_SRC_URL) && src->uri == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    audio_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.type = src->type;
    msg.tone_freq = src->tone_freq;
    msg.tone_duration_ms = src->tone_duration_ms;
    if (src->uri != NULL) {
        strlcpy(msg.uri, src->uri, sizeof(msg.uri));
    }

    return submit_audio(&msg);
}

esp_err_t svc_audio_pause(void)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_submit, portMAX_DELAY);
    svc_audio_state_t expected = SVC_AUDIO_STATE_PLAYING;
    bool changed = !s_stop_req && atomic_compare_exchange_strong(&s_state, &expected, SVC_AUDIO_STATE_PAUSED);
    if (changed) xEventGroupClearBits(s_events, AUDIO_RUN);
    xSemaphoreGive(s_submit);
    return changed ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t svc_audio_resume(void)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_submit, portMAX_DELAY);
    svc_audio_state_t expected = SVC_AUDIO_STATE_PAUSED;
    bool changed = atomic_compare_exchange_strong(&s_state, &expected, SVC_AUDIO_STATE_PLAYING);
    if (changed) xEventGroupSetBits(s_events, AUDIO_RUN);
    xSemaphoreGive(s_submit);
    return changed ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t svc_audio_stop(void)
{
    if (!s_ready) return ESP_OK;
    xSemaphoreTake(s_submit, portMAX_DELAY);
    svc_audio_meeting_stop(svc_audio_meeting_status().session_id);
    if (s_has_pending && !s_pending.session_id) s_has_pending = false;
    if (s_stream_opening) s_cancel_open = true;
    s_stop_req = true;
    xEventGroupSetBits(s_events, AUDIO_RUN);
    esp_err_t err = s_stream_active ? stream_close_locked(false) : ESP_OK;
    xSemaphoreGive(s_submit);
    return err;
}

/* ---------------------------- 外部 PCM 流（STREAM） ---------------------------- */

esp_err_t svc_audio_stream_start(const svc_audio_format_t *fmt)
{
    if (!fmt || !fmt->sample_rate || fmt->bit_width != 16 || !fmt->channels || fmt->channels > 2)
        return ESP_ERR_INVALID_ARG;
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_submit, portMAX_DELAY);
    if (s_stream_active || s_stream_opening || s_recording_job ||
        (s_has_pending && s_pending.record) || meeting_active(svc_audio_meeting_status().state)) {
        xSemaphoreGive(s_submit);
        return ESP_ERR_INVALID_STATE;
    }
    s_stream_opening = true;
    s_cancel_open = false;
    if (s_worker) {
        s_has_pending = false;
        s_stop_req = true;
        xEventGroupSetBits(s_events, AUDIO_RUN);
        xSemaphoreGive(s_submit);
        xEventGroupWaitBits(s_events, AUDIO_WORKER_IDLE, pdFALSE, pdTRUE, pdMS_TO_TICKS(AUDIO_STREAM_WAIT_MS));
        xSemaphoreTake(s_submit, portMAX_DELAY);
    }
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (!s_worker && !s_cancel_open) {
        periph_audio_format_t pfmt = {
            .sample_rate = (periph_audio_sample_rate_t)fmt->sample_rate,
            .bit_width = fmt->bit_width, .channels = fmt->channels,
        };
        err = periph_audio_set_format(PERIPH_AUDIO_DIR_PLAY, &pfmt);
        if (err == ESP_OK) {
            s_stop_req = false;
            s_stream_active = true;
            xEventGroupSetBits(s_events, AUDIO_RUN);
            enter_state(SVC_AUDIO_STATE_PLAYING);
            svc_event_bus_publish(SVC_EVENT_AUDIO_PLAYBACK_STARTED, NULL, 0);
        }
    }
    s_stream_opening = false;
    xSemaphoreGive(s_submit);
    return err;
}

esp_err_t svc_audio_write(const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (!data || !len) return ESP_ERR_INVALID_ARG;
    unsigned generation = s_stream_generation;
    if (!s_stream_active) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_stream_io, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    while (len) {
        if (!s_stream_active || generation != s_stream_generation) {
            err = ESP_ERR_INVALID_STATE;
            break;
        }
        if (s_state == SVC_AUDIO_STATE_PAUSED) {
            xEventGroupWaitBits(s_events, AUDIO_RUN, pdFALSE, pdTRUE, portMAX_DELAY);
            continue;
        }
        size_t chunk = len < AUDIO_CHUNK ? len : AUDIO_CHUNK;
        err = periph_audio_write(data, chunk, timeout_ms);
        if (err != ESP_OK) break;
        data += chunk;
        len -= chunk;
    }
    xSemaphoreGive(s_stream_io);
    return err;
}

esp_err_t svc_audio_stream_stop(void)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_submit, portMAX_DELAY);
    esp_err_t err = s_stream_active ? stream_close_locked(true) : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(s_submit);
    return err;
}

esp_err_t svc_audio_record_start(const char *file_path, uint32_t max_seconds)
{
    if (file_path == NULL || file_path[0] == '\0') return ESP_ERR_INVALID_ARG;
    if (!s_ready) return ESP_ERR_INVALID_STATE;

    audio_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.record = true;
    /* 0 视为默认 60 s；再封一个上限，避免 record_wav 里按秒算字节数溢出 */
    if (max_seconds == 0) max_seconds = 60;
    if (max_seconds > AUDIO_RECORD_MAX_SEC) max_seconds = AUDIO_RECORD_MAX_SEC;
    msg.max_seconds = max_seconds;
    strlcpy(msg.uri, file_path, sizeof(msg.uri));

    return submit_audio(&msg);
}

esp_err_t svc_audio_record_stop(void)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_submit, portMAX_DELAY);
    bool pending = s_has_pending && s_pending.record;
    if (pending && !s_pending.session_id) s_has_pending = false;
    if (s_recording_job || pending) {
        svc_audio_meeting_stop(svc_audio_meeting_status().session_id);
        s_stop_req = true;
    }
    bool stopped = pending || s_recording_job;
    xSemaphoreGive(s_submit);
    return stopped ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t svc_audio_set_volume(uint8_t percent)
{
    if (percent > 100) percent = 100;
    if (!s_ready) { s_volume = percent; return ESP_OK; }
    xSemaphoreTake(s_submit, portMAX_DELAY);
    s_volume = percent;
    esp_err_t err = periph_audio_set_volume(percent);
    esp_timer_stop(s_vol_timer);
    esp_err_t save = esp_timer_start_once(s_vol_timer, AUDIO_VOL_SAVE_US);
    xSemaphoreGive(s_submit);
    return err != ESP_OK ? err : save;
}

uint8_t svc_audio_get_volume(void)
{
    return s_volume;
}

esp_err_t svc_audio_set_mute(bool mute)
{
    if (!s_ready) { s_muted = mute; return ESP_OK; }
    xSemaphoreTake(s_submit, portMAX_DELAY);
    bool changed = s_muted != mute;
    s_muted = mute;
    esp_err_t err = periph_audio_set_mute(mute);
    esp_err_t save = changed ? svc_settings_set_u8(AUDIO_NS, AUDIO_MUTE_KEY, mute) : ESP_OK;
    xSemaphoreGive(s_submit);
    return err != ESP_OK ? err : save;
}

bool svc_audio_get_mute(void)
{
    return s_muted;
}

svc_audio_state_t svc_audio_get_state(void)
{
    return s_state;
}

esp_err_t svc_audio_play_tone_async(uint16_t freq_hz, uint32_t ms)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;

    svc_audio_source_t src;
    memset(&src, 0, sizeof(src));
    src.type = SVC_AUDIO_SRC_TONE;
    src.tone_freq = freq_hz;
    src.tone_duration_ms = ms;
    return svc_audio_play(&src);
}
