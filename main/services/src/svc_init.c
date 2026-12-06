/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Services - 服务层初始化入口
 */

#include "svc_common.h"
#include "esp_log.h"
#include "esp_err.h"

static const char *TAG = "svc.init";

esp_err_t services_init(void)
{
    ESP_LOGI(TAG, "=== services init start ===");

    /* 看门狗：失败不阻塞启动；超时自动重启在启动末尾由 main 打开 */
    if (svc_watchdog_init() != ESP_OK) {
        ESP_LOGW(TAG, "watchdog unavailable");
    }

    ESP_ERROR_CHECK(svc_event_bus_init());
    ESP_LOGI(TAG, "event_bus initialized");

    ESP_ERROR_CHECK(svc_settings_init());
    ESP_ERROR_CHECK(svc_storage_init());

    ESP_ERROR_CHECK(svc_time_init());
    ESP_LOGI(TAG, "time initialized");

    /* 依赖可选硬件的服务失败只降级告警（各自 API 有状态守卫，不会带病运行）；
     * 其余服务失败视为资源 / 内部状态错误，直接中止启动。 */
    /* 音频仅恢复设置并准备同步对象，播放或录音请求才启动任务。 */
    if (svc_audio_init() != ESP_OK) {
        ESP_LOGW(TAG, "audio unavailable");
    }

    /* 时间服务和离线 socket 调用也会访问 lwIP；无线驱动由使用方按需启动。 */
    if (svc_net_init() != ESP_OK) {
        ESP_LOGW(TAG, "network unavailable");
    }

    ESP_ERROR_CHECK(svc_power_init());
    ESP_LOGI(TAG, "power initialized");

    if (svc_imu_init() != ESP_OK) {
        ESP_LOGW(TAG, "imu unavailable");
    }

    ESP_ERROR_CHECK(svc_io_init());
    ESP_LOGI(TAG, "io initialized");

    /* 摄像头只做服务初始化，硬件按需打开（svc_camera_open） */
    ESP_ERROR_CHECK(svc_camera_init());

    ESP_ERROR_CHECK(svc_sysinfo_init());
    ESP_LOGI(TAG, "sysinfo initialized");

    ESP_LOGI(TAG, "=== services init done ===");
    return ESP_OK;
}
