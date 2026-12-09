/* SPDX-License-Identifier: MIT
 * 按需 raw MJPEG 视频会话；解码任务不调用 LVGL。
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct svc_video svc_video_t;
typedef struct {
    const uint8_t *pixels;
    size_t bytes;
    uint16_t width, height;
    uint32_t index;
    unsigned slot;
} svc_video_frame_t;
typedef struct {
    bool running;
    uint32_t decoded, dropped;
    uint64_t decode_us;
    esp_err_t error;
    const char *detail;
} svc_video_status_t;
/* 同时仅一个在读会话，路径限 TF 卡或内置卷。帧率仅为上限。
 * 客户端对同一句柄的 API 调用须串行；close 只消费这一个所有者引用。
 */
esp_err_t svc_video_open(const char *path, unsigned fps, svc_video_t **out);
/* take 后独占该槽，先证明所有显示读取完成，再 release；允许暂时持有两槽。 */
esp_err_t svc_video_take_frame(svc_video_t *video, svc_video_frame_t *out);
esp_err_t svc_video_release_frame(svc_video_t *video, unsigned slot);
esp_err_t svc_video_get_status(svc_video_t *video, svc_video_status_t *out);
/* 非阻塞取消；调用前须归还所有 DISPLAY 槽。置空句柄后可重复调用。
 * worker 完成当前同步 I/O / 解码后关闭文件，最后一个引用释放全部内存。
 * 本函数不等待 worker，更不需要 LVGL 锁，因此允许从 App on_pause 调用。
 */
esp_err_t svc_video_close(svc_video_t **video);
