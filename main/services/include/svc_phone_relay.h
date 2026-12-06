#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 显式会话窗口，调用方离开时用 false 释放自己的广播请求。 */
esp_err_t svc_phone_relay_enable(bool on);
bool svc_phone_relay_ready(void);
/* 同步 GET，只能从可阻塞的应用任务调用。成功时 len 为实际字节数（可含 NUL），
 * 有余量时补 NUL；HTTP 状态码由调用方判断。失败时 len/status 为 0。 */
esp_err_t svc_phone_relay_get(const char *url, char *dst, size_t cap, size_t *len,
                              int *status, uint32_t timeout_ms);

#ifdef SVC_PHONE_RELAY_INTERNAL
/* Bluedroid 回调与协议之间的接口，rx 只接受已通过当前链路身份校验的写入。 */
esp_err_t svc_phone_relay_bt_adv(bool on);
esp_err_t svc_phone_relay_bt_notify(uint16_t conn, const uint8_t *data, size_t size);
esp_err_t svc_phone_relay_rx(uint16_t conn, const uint8_t *data, size_t size);
void svc_phone_relay_reset(bool disconnected);
#endif
#ifdef __cplusplus
}
#endif
