#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>

typedef int esp_err_t;
enum { ESP_OK, ESP_FAIL, ESP_ERR_TIMEOUT, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_SIZE,
       ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_RESPONSE };
typedef int _lock_t;
static void _lock_acquire(_lock_t *l) { assert(!*l); *l = 1; }
static void _lock_release(_lock_t *l) { assert(*l); *l = 0; }
static int64_t now;
static int64_t esp_timer_get_time(void) { return now; }
typedef int StaticSemaphore_t;
typedef int *SemaphoreHandle_t;
static SemaphoreHandle_t xSemaphoreCreateBinaryStatic(int *s) { *s = 0; return s; }
static void xSemaphoreGive(int *s) { *s = 1; }
static void vSemaphoreDelete(int *s) { (void)s; }
static void xSemaphoreTake(int *s, unsigned ticks);
#define pdMS_TO_TICKS(ms) (ms)
#include "../../../main/services/src/svc_phone_relay.c"

static unsigned frames;
static uint8_t sent[32][20], widths[32];
static bool advertising, fail_send;
typedef int esp_gatt_status_t;
enum { ESP_GATT_OK, ESP_GATT_INSUF_AUTHORIZATION, ESP_GATT_WRITE_NOT_PERMIT, ESP_GATT_INVALID_PDU };
static bool s_relay_authenticated, s_notify_enabled, bonded;
static uint16_t s_conn_id = 9;
static uint8_t s_conn_bda[6];
static bool relay_bonded(const uint8_t addr[6]) { assert(addr == s_conn_bda); return bonded; }
#include "relay_write.inc"
static unsigned advertised;
esp_err_t svc_phone_relay_bt_adv(bool on) { advertising = on; ++advertised; return ESP_OK; }
esp_err_t svc_phone_relay_bt_notify(uint16_t conn, const uint8_t *p, size_t size)
{
    assert(conn == 9 && size >= 3 && size <= 20 && frames < 32);
    memcpy(sent[frames], p, size);
    widths[frames++] = (uint8_t)size;
    return fail_send && p[0] == GET_DATA ? ESP_FAIL : ESP_OK;
}

enum scenario { SUCCESS, TIMEOUT, CLOSE, DISCONNECT, UNSUBSCRIBE, OVERFLOW, WRONG_SEQ, LATE,
                PEER_FAIL, EMPTY, SHORT_HEADER, BAD_STATUS, DATA_FIRST, DUPLICATE, BUSY, TINY_FRAMES };
static enum scenario scenario;
static size_t response_size;
static uint8_t last_token;
static esp_err_t reply(uint8_t type, uint8_t token, uint8_t seq, size_t payload)
{
    uint8_t p[20] = {type, token, seq};
    if (type == RESP_BEGIN) { p[3] = 1; p[4] = 0x94; }  /* HTTP 404 */
    return svc_phone_relay_rx(9, p, payload + 3);
}
static void xSemaphoreTake(int *s, unsigned ticks)
{
    assert(!*s && !s_lock);
    uint8_t t = sent[0][1];
    if (scenario == TIMEOUT) { now += (int64_t)ticks * 1000; return; }
    if (scenario == CLOSE) { svc_phone_relay_enable(false); return; }
    if (scenario == DISCONNECT || scenario == UNSUBSCRIBE) {
        svc_phone_relay_reset(scenario == DISCONNECT); return;
    }
    if (scenario == LATE) {
        assert(t != last_token);
        assert(reply(RESP_BEGIN, last_token, 0, 2) == ESP_ERR_INVALID_STATE);
    }
    if (scenario == BUSY) {
        char c; size_t len; int status;
        assert(svc_phone_relay_get("https://x", &c, 1, &len, &status, 10) == ESP_ERR_INVALID_STATE);
    }
    if (scenario == PEER_FAIL) { assert(reply(FAIL,t,0,0) == ESP_OK); return; }
    if (scenario == SHORT_HEADER) { assert(reply(RESP_BEGIN,t,0,1) != ESP_OK); return; }
    if (scenario == DATA_FIRST) { assert(reply(RESP_DATA,t,0,1) != ESP_OK); return; }
    if (scenario == BAD_STATUS) {
        uint8_t bad[] = {RESP_BEGIN,t,0,0,0};
        assert(svc_phone_relay_rx(9,bad,sizeof(bad)) != ESP_OK); return;
    }
    assert(reply(RESP_BEGIN,t,0,2) == ESP_OK);
    if (scenario == DUPLICATE) { assert(reply(RESP_BEGIN,t,0,2) != ESP_OK); return; }
    if (scenario == WRONG_SEQ) { assert(reply(RESP_END,t,2,0) != ESP_OK); return; }
    unsigned seq = 1;
    size_t stride = scenario == TINY_FRAMES ? 1 : PAYLOAD;
    for (size_t i = 0; i < response_size; i += stride) {
        size_t part = response_size - i < stride ? response_size - i : stride;
        if (reply(RESP_DATA,t,(uint8_t)seq++,part) != ESP_OK) { assert(scenario == OVERFLOW); return; }
    }
    assert(reply(RESP_END,t,(uint8_t)seq,0) == ESP_OK);
}

static void hello(void)
{
    uint8_t h[] = {HELLO,73,0};
    frames = 0;
    assert(svc_phone_relay_rx(9,h,3) == ESP_OK && frames == 1);
    assert(widths[0] == 3 && sent[0][0] == HELLO_ACK && sent[0][1] == 73 && !sent[0][2]);
    assert(svc_phone_relay_ready());
}
static char url[242], body[2050];
static void get(enum scenario test, size_t capacity, size_t bytes, esp_err_t expected)
{
    frames = 0;
    scenario = test; response_size = bytes;
    size_t len = 99; int status = 99;
    memset(body, 0x55, sizeof(body));
    assert(svc_phone_relay_get(url,body,capacity,&len,&status,10) == expected);
    assert(body[capacity] == 0x55);
    assert(sent[0][0] == GET_BEGIN && sent[0][1] && !sent[0][2] && widths[0] == 5);
    assert(sent[0][3] == 0 && sent[0][4] == 240);
    if (!fail_send) {
        size_t pos = 0; unsigned i = 1;
        while (i < frames && sent[i][0] == GET_DATA) {
            assert(sent[i][1] == sent[0][1] && sent[i][2] == i);
            size_t n = widths[i]-3;
            assert(!memcmp(sent[i]+3,url+pos,n)); pos+=n; ++i;
        }
        assert(pos == 240 && i < frames && sent[i][0] == GET_END && sent[i][2] == i && widths[i] == 3);
    }
    if (expected == ESP_OK) {
        assert(len == bytes && status == 404);
        for (size_t i = 0; i < bytes; ++i) assert(!body[i]);
        if (len < capacity) assert(!body[len]);
    } else assert(!len && !status && !body[0]);
    if (test == TIMEOUT || test == CLOSE || test == WRONG_SEQ || test == OVERFLOW || fail_send) {
        assert(sent[frames-1][0] == FAIL && sent[frames-1][1] == sent[0][1] &&
               !sent[frames-1][2] && widths[frames-1] == 3);
    }
    last_token = sent[0][1];
}

int main(void)
{
    memcpy(url, "https://test/", 13); memset(url+13,'x',227);
    uint8_t h[] = {HELLO,1,0};
    assert(!svc_phone_relay_ready() && !advertised);
    assert(svc_phone_relay_rx(9,h,3) == ESP_ERR_INVALID_STATE);
    s_relay_authenticated = s_notify_enabled = bonded = true;
    assert(relay_write(true,h,3) == ESP_GATT_WRITE_NOT_PERMIT);
    assert(svc_phone_relay_enable(true) == ESP_OK && advertising);
    assert(relay_write(false,h,3) == ESP_GATT_INSUF_AUTHORIZATION);
    bonded = false;
    assert(relay_write(true,h,3) == ESP_GATT_INSUF_AUTHORIZATION);
    bonded = true; s_relay_authenticated = false;
    assert(relay_write(true,h,3) == ESP_GATT_INSUF_AUTHORIZATION);
    s_relay_authenticated = true; s_notify_enabled = false;
    assert(relay_write(true,h,3) == ESP_GATT_INSUF_AUTHORIZATION);
    s_notify_enabled = true;
    assert(!svc_phone_relay_ready() && !frames);
    assert(relay_write(true,h,3) == ESP_GATT_OK && svc_phone_relay_ready());
    h[1]=0; assert(svc_phone_relay_rx(9,h,3) != ESP_OK);
    hello();
    size_t len; int status;
    const char *invalid[] = {"ftp://host", "https://", "https://a\r\nX", "http://x/\xc0\xaf",
                             "https://user:pass@host/", "https://x/\xed\xa0\x80"};
    for (size_t i=0;i<sizeof(invalid)/sizeof(*invalid);++i)
        assert(svc_phone_relay_get(invalid[i],body,sizeof(body),&len,&status,1) == ESP_ERR_INVALID_ARG);
    url[240]='x';
    assert(svc_phone_relay_get(url,body,sizeof(body),&len,&status,1) == ESP_ERR_INVALID_SIZE);
    url[240]=0;
    get(SUCCESS,2048,2048,ESP_OK);
    get(TINY_FRAMES,512,512,ESP_OK);
    get(EMPTY,1,0,ESP_OK);
    get(TIMEOUT,1,0,ESP_ERR_TIMEOUT);
    get(LATE,2,1,ESP_OK);
    get(BUSY,2,1,ESP_OK);
    get(PEER_FAIL,1,0,ESP_FAIL);
    get(OVERFLOW,2049,2049,ESP_ERR_INVALID_SIZE);
    get(OVERFLOW,1,2,ESP_ERR_INVALID_SIZE);
    get(WRONG_SEQ,1,0,ESP_ERR_INVALID_RESPONSE);
    get(DATA_FIRST,1,0,ESP_ERR_INVALID_RESPONSE);
    get(SHORT_HEADER,1,0,ESP_ERR_INVALID_RESPONSE);
    get(BAD_STATUS,1,0,ESP_ERR_INVALID_RESPONSE);
    get(DUPLICATE,1,0,ESP_ERR_INVALID_RESPONSE);
    fail_send=true; get(EMPTY,1,0,ESP_FAIL); fail_send=false;
    get(UNSUBSCRIBE,1,0,ESP_ERR_INVALID_STATE); assert(!svc_phone_relay_ready()); hello();
    get(CLOSE,1,0,ESP_ERR_INVALID_STATE); assert(!advertising && !svc_phone_relay_ready());
    svc_phone_relay_enable(true); hello();
    get(DISCONNECT,1,0,ESP_ERR_INVALID_STATE); assert(!svc_phone_relay_ready()); hello();
    get(LATE,2,1,ESP_OK);
    for (int i=1;i<255;++i) get(EMPTY,1,0,ESP_OK);
    h[1]=42;
    assert(!svc_phone_relay_ready() && svc_phone_relay_rx(9,h,3) == ESP_ERR_INVALID_STATE);
    svc_phone_relay_reset(true); hello();
    puts("PASS relay framing, exact bounds, single caller, cancellation, stale tokens and reconnect");
}
