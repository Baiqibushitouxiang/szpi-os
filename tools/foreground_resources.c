/* On-board resource lifecycle checks. Not linked into the daily firmware. */
#include "periph_audio.h"
#include "svc_common.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>

static const char *TAG = "check.resources";
static atomic_bool scan_done;

static void on_scan_done(const svc_event_t *evt, void *arg)
{
    (void)evt;
    (void)arg;
    atomic_store(&scan_done, true);
}

void foreground_resource_check(void)
{
    static const uint8_t silence[512] = {0};
    const svc_audio_format_t fmt = {SVC_AUDIO_SR_16K, 16, 2};
    wifi_mode_t mode;
    const bool cold = esp_wifi_get_mode(&mode) == ESP_ERR_WIFI_NOT_INIT &&
                      svc_bt_get_state() == SVC_BT_STATE_OFF &&
                      !xTaskGetHandle("ntp_sync_task") && !xTaskGetHandle("script_task");
    bool audio = true, wifi = true;
    for (int i = 0; i < 2; i++) {
        esp_err_t start = svc_audio_stream_start(&fmt);
        esp_err_t write = svc_audio_write(silence, sizeof(silence), 250);
        esp_err_t stop = svc_audio_stream_stop();
        esp_err_t idle_write = periph_audio_write(silence, sizeof(silence), 250);
        audio &= start == ESP_OK && write == ESP_OK && stop == ESP_OK &&
                 idle_write == ESP_ERR_INVALID_STATE && svc_audio_get_state() == SVC_AUDIO_STATE_IDLE;
        svc_net_wifi_ap_t ap;
        size_t count;
        esp_err_t scan = svc_net_wifi_scan(&ap, 1, &count, 12000);
        esp_err_t idle = esp_wifi_get_mode(&mode);
        wifi &= scan == ESP_OK && idle == ESP_ERR_WIFI_NOT_INIT;
        ESP_LOGI(TAG, "cycle=%d audio=%s/%s/%s idle_write=%s wifi=%s idle=%s",
                 i+1, esp_err_to_name(start), esp_err_to_name(write), esp_err_to_name(stop),
                 esp_err_to_name(idle_write), esp_err_to_name(scan), esp_err_to_name(idle));
    }
    bool ble = svc_event_bus_subscribe(SVC_EVENT_BT_SCAN_DONE, on_scan_done, NULL) == ESP_OK;
    esp_err_t start = svc_bt_scan_start(2);
    for (int i = 0; i < 100 && start == ESP_OK && !atomic_load(&scan_done); ++i)
        vTaskDelay(pdMS_TO_TICKS(100));
    svc_bt_diag_t diag = {0};
    svc_bt_get_diag(&diag);
    ble &= start == ESP_OK && atomic_load(&scan_done) && diag.scan_ready && diag.gap_events > 0;
    svc_bt_scan_stop();
    svc_event_bus_unsubscribe(SVC_EVENT_BT_SCAN_DONE, on_scan_done);
    ESP_LOGI(TAG, "complete pass=%d cold=%d audio=%d wifi=%d ble=%d ble_state=%d dma_free=%u",
             cold && audio && wifi && ble, cold, audio, wifi, ble, (int)svc_bt_get_state(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
}
