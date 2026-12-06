/* 仅对固件内置且字节相同的包做真机安装回归，不执行 TF 卡上的未知同名脚本。 */
#include "app_catalog.h"
#include "szapp_bundled.h"
#include "fw_script.h"
#include "svc_power.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "check.platform";
extern void screen_load_check(void);

static bool navigation_check(void)
{
    /* 包含冷/热页面、重复打开、页面退栈、主动释放的页面，以及最终桌面。 */
    bool ok = fw_app_mgr_back_to_home() == ESP_OK;
    static const char *const names[] = {"About", "About", "Calendar","About","Calendar","About"};
    for (size_t i=0; i < sizeof(names)/sizeof(*names) && ok; ++i) {
        ok = fw_app_mgr_launch(names[i]) == ESP_OK && fw_app_mgr_is_foreground(names[i]);
        vTaskDelay(pdMS_TO_TICKS(80));
        if (i != 0) ok &= fw_app_mgr_back() == ESP_OK;
    }
    return fw_app_mgr_back_to_home() == ESP_OK && fw_app_mgr_is_foreground("Home") && ok;
}

void platform_check(void)
{
    svc_power_wake();
    screen_load_check();
    bool nav = navigation_check();
    esp_err_t repaired = szapp_repair_first_import();
    ESP_LOGI(TAG, "nav=%d repaired=%s", nav, esp_err_to_name(repaired));
    esp_err_t seed = szapp_seed_bundled();
    unsigned passed = 0;
    bool catalog = fw_app_mgr_launch("Catalog") == ESP_OK;
    vTaskDelay(pdMS_TO_TICKS(600));
    catalog &= fw_app_mgr_is_foreground("Catalog");
    for (size_t i = 0; catalog && i < szapp_bundle_count(); ++i) {
        svc_power_wake();
        const char *id = szapp_bundle_id(i);
        char path[96];
        snprintf(path, sizeof(path), "/sdcard/packages/%s.szapp", id);
        bool source = szapp_bundle_matches(i, path);
        szapp_info_t info;
        esp_err_t err = source ? szapp_status(id, &info) : ESP_ERR_INVALID_STATE;
        if (err == ESP_ERR_NOT_FOUND) err = szapp_install(id);
        snprintf(path, sizeof(path), "/sdcard/apps/%s/main.lua", id);
        bool installed = source && err == ESP_OK && szapp_bundle_matches(i, path);
        int64_t start = esp_timer_get_time();
        bool launched = installed && szapp_launch(id) == ESP_OK;
        bool ready = false;
        for (unsigned j = 0; launched && !ready && j < 150; ++j) {
            lvgl_port_lock(0);
            ready = fw_script_is_running() && fw_script_owns_screen();
            lvgl_port_unlock();
            if (!ready) vTaskDelay(pdMS_TO_TICKS(20));
        }
        unsigned elapsed = (unsigned)((esp_timer_get_time()-start)/1000);
        const char *why = fw_script_last_error();
        if (why && *why) ESP_LOGE(TAG, "%s: %s", id, why);
        bool stopped = launched && fw_script_stop() == ESP_OK;
        for (unsigned j = 0; xTaskGetHandle("script_task") && j < 200; ++j)
            vTaskDelay(pdMS_TO_TICKS(20));
        bool idle = !xTaskGetHandle("script_task") && !fw_script_is_running();
        if (ready && stopped && idle) ++passed;
        ESP_LOGI(TAG, "app=%s source=%d installed=%d ready=%d open_ms=%u stopped=%d idle=%d",
                 id, source, installed, ready, elapsed, stopped, idle);
        if (!idle) break;
    }
    bool home = fw_app_mgr_back_to_home() == ESP_OK && fw_app_mgr_is_foreground("Home");
    ESP_LOGI(TAG, "complete pass=%d apps=%u/%u seed=%s catalog=%d home=%d",
             seed==ESP_OK && nav && repaired==ESP_OK && passed==szapp_bundle_count() && catalog && home,
             passed,(unsigned)szapp_bundle_count(),esp_err_to_name(seed),catalog,home);
}
