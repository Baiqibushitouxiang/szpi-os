/* 手机伴侣通过已绑定的 BLE 链路代发 GET。回调只装配回复，等待发生在调用任务。 */
#define SVC_PHONE_RELAY_INTERNAL
#include "svc_phone_relay.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#ifdef ESP_PLATFORM
#include "esp_log.h"
static const char *TAG = "svc.phone";
#endif
#include <sys/lock.h>
#include <string.h>

enum {
    HELLO = 0xa1, HELLO_ACK, GET_BEGIN, GET_DATA, GET_END, RESP_BEGIN, RESP_DATA, RESP_END, FAIL,
    URL_MAX = 240, BODY_MAX = 2048, PAYLOAD = 17,
};

typedef struct {
    SemaphoreHandle_t signal;
    char *dst;
    size_t capacity, used;
    int status;
    uint8_t token, seq;
    int64_t deadline;
    bool done;
    esp_err_t result;
} request_t;

static _lock_t s_control, s_lock;
static bool s_enabled, s_paired_session;
static uint16_t s_conn;
static unsigned s_issued;
static uint8_t s_last_token;
static request_t *s_request; /* 仅在持有 s_lock 时引用调用者栈上的请求。 */

static esp_err_t send_frame(uint8_t type, uint8_t token, uint8_t seq,
                            const void *payload, size_t size)
{
    uint8_t frame[20] = {type, token, seq};
    if (size) memcpy(frame + 3, payload, size);
    return svc_phone_relay_bt_notify(s_conn, frame, size + 3);
}

static void complete(esp_err_t result)
{
    if (s_request && !s_request->done) {
        s_request->result = result;
        s_request->done = true;
        xSemaphoreGive(s_request->signal);
    }
}

void svc_phone_relay_reset(bool disconnected)
{
    _lock_acquire(&s_lock);
    s_paired_session = false;
    if (disconnected) s_issued = 0;
    complete(ESP_ERR_INVALID_STATE);
    _lock_release(&s_lock);
}

esp_err_t svc_phone_relay_enable(bool on)
{
    _lock_acquire(&s_control);
    _lock_acquire(&s_lock);
    if (!on) {
        if (s_paired_session && s_request && !s_request->done)
            send_frame(FAIL, s_request->token, 0, NULL, 0);
        s_enabled = s_paired_session = false;
        complete(ESP_ERR_INVALID_STATE);
    }
    _lock_release(&s_lock);
    esp_err_t err = svc_phone_relay_bt_adv(on);
    if (on && err == ESP_OK) {
        _lock_acquire(&s_lock);
        s_enabled = true;
        _lock_release(&s_lock);
    }
    _lock_release(&s_control);
#ifdef ESP_PLATFORM
    ESP_LOGI(TAG, "relay %s: %s", on ? "enable" : "disable", esp_err_to_name(err));
#endif
    return err;
}

bool svc_phone_relay_ready(void)
{
    _lock_acquire(&s_lock);
    bool ready = s_enabled && s_paired_session && s_issued < UINT8_MAX;
    _lock_release(&s_lock);
    return ready;
}

static esp_err_t receive(uint16_t conn, const uint8_t *p, size_t n)
{
    if (!s_enabled) return ESP_ERR_INVALID_STATE;
    if (n < 3 || n > 20 || !p[1]) return ESP_ERR_INVALID_ARG;
    if (p[0] == HELLO) {
        if (p[2] || n != 3) return ESP_ERR_INVALID_ARG;
        if (s_request || s_issued == UINT8_MAX) return ESP_ERR_INVALID_STATE;
        s_conn = conn;
        esp_err_t ack = send_frame(HELLO_ACK, p[1], 0, NULL, 0);
        s_paired_session = ack == ESP_OK;
        return ack;
    }
    request_t *r = s_request;
    if (!s_paired_session || conn != s_conn || !r || r->done || p[1] != r->token)
        return ESP_ERR_INVALID_STATE;
    if (esp_timer_get_time() >= r->deadline) {
        complete(ESP_ERR_TIMEOUT);
        return ESP_ERR_TIMEOUT;
    }
    if (p[0] == FAIL && n == 3 && !p[2]) {
        complete(ESP_FAIL);
        return ESP_OK;
    }
    if (p[2] != r->seq) return ESP_ERR_INVALID_RESPONSE;
    if (!r->status && p[0] == RESP_BEGIN && n == 5) {
        int status = (p[3] << 8) | p[4];
        if (status < 100 || status > 599) return ESP_ERR_INVALID_RESPONSE;
        r->status = status;
    } else if (r->status && p[0] == RESP_DATA && n > 3) {
        size_t part = n - 3;
        if (part > r->capacity - r->used) return ESP_ERR_INVALID_SIZE;
        memcpy(r->dst + r->used, p + 3, part);
        r->used += part;
    } else if (r->status && p[0] == RESP_END && n == 3) {
        complete(ESP_OK);
        return ESP_OK;
    } else {
        return ESP_ERR_INVALID_RESPONSE;
    }
    ++r->seq;
    return ESP_OK;
}

esp_err_t svc_phone_relay_rx(uint16_t conn, const uint8_t *data, size_t size)
{
    _lock_acquire(&s_lock);
    esp_err_t err = receive(conn, data, size);
    if ((err == ESP_ERR_INVALID_RESPONSE || err == ESP_ERR_INVALID_SIZE ||
         err == ESP_ERR_INVALID_ARG) && size >= 2 && s_request && !s_request->done &&
        s_paired_session && conn == s_conn && data[1] == s_request->token && data[0] != HELLO) {
        send_frame(FAIL, s_request->token, 0, NULL, 0);
        complete(err);
    }
    _lock_release(&s_lock);
    return err;
}

/* 限定 HTTP(S)，拒绝空主机、内嵌认证、控制字节及非规范 UTF-8。 */
static bool valid_url(const char *url, size_t size)
{
    size_t i = !strncmp(url, "https://", 8) ? 8 : !strncmp(url, "http://", 7) ? 7 : 0;
    if (!i) return false;
    size_t host = strcspn(url + i, "/?#");
    if (!host || memchr(url + i, '@', host)) return false;
    while (i < size) {
        unsigned c = (unsigned char)url[i++];
        if (c < 0x80) {
            if (c <= 0x20 || c == 0x7f || c == '\\') return false;
            continue;
        }
        if (c < 0xc2 || c > 0xf4) return false;
        unsigned tail = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (tail > size - i) return false;
        unsigned first = (unsigned char)url[i];
        if ((c == 0xe0 && first < 0xa0) || (c == 0xed && first >= 0xa0) ||
            (c == 0xf0 && first < 0x90) || (c == 0xf4 && first >= 0x90)) return false;
        while (tail--) if (((unsigned char)url[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

esp_err_t svc_phone_relay_get(const char *url, char *dst, size_t cap, size_t *len,
                              int *status, uint32_t timeout_ms)
{
    if (!len || !status) return ESP_ERR_INVALID_ARG;
    *len = 0;
    *status = 0;
    if (!url || !dst || !cap || !timeout_ms) return ESP_ERR_INVALID_ARG;
    dst[0] = 0;
    size_t size = strnlen(url, URL_MAX + 1);
    if (size > URL_MAX) return ESP_ERR_INVALID_SIZE;
    if (!valid_url(url, size)) return ESP_ERR_INVALID_ARG;
    request_t r = {.dst = dst, .capacity = cap < BODY_MAX ? cap : BODY_MAX,
                   .deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000};
    _lock_acquire(&s_lock);
    if (!s_enabled || !s_paired_session || s_request || s_issued == UINT8_MAX) {
        _lock_release(&s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    StaticSemaphore_t storage;
    r.signal = xSemaphoreCreateBinaryStatic(&storage);
    /* 同一物理连接不复用请求 token；新 HELLO 和开关窗口均不清除计数。 */
    ++s_issued;
    if (++s_last_token == 0) ++s_last_token;
    r.token = s_last_token;
    s_request = &r;
    uint8_t length[2] = {(uint8_t)(size >> 8), (uint8_t)size};
    esp_err_t err = send_frame(GET_BEGIN, r.token, 0, length, sizeof(length));
    uint8_t seq = 1;
    for (size_t pos = 0; err == ESP_OK && pos < size; pos += PAYLOAD) {
        size_t part = size - pos < PAYLOAD ? size - pos : PAYLOAD;
        err = send_frame(GET_DATA, r.token, seq++, url + pos, part);
    }
    if (err == ESP_OK) err = send_frame(GET_END, r.token, seq, NULL, 0);
    while (err == ESP_OK && !r.done) {
        int64_t left = r.deadline - esp_timer_get_time();
        if (left <= 0) { err = ESP_ERR_TIMEOUT; break; }
        /* 每段最多等待一秒，避免长超时转换为 tick 时溢出。 */
        uint32_t wait_ms = left > 1000000 ? 1000 : (uint32_t)((left + 999) / 1000);
        _lock_release(&s_lock);
        xSemaphoreTake(r.signal, pdMS_TO_TICKS(wait_ms) + 1);
        _lock_acquire(&s_lock);
    }
    if (r.done) err = r.result;
    if (err == ESP_OK) {
        *len = r.used;
        *status = r.status;
        if (r.used < cap) dst[r.used] = 0;
    } else {
        if ((!r.done || err == ESP_ERR_TIMEOUT) && s_paired_session)
            send_frame(FAIL, r.token, 0, NULL, 0);
        dst[0] = 0;
    }
    s_request = NULL;
    vSemaphoreDelete(r.signal);
    _lock_release(&s_lock);
    return err;
}
