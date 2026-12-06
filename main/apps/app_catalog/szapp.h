/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#pragma once
#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SZAPP_ID_MAX 32
#define SZAPP_MAX_BYTES (64u * 1024u)

typedef struct {
    char id[SZAPP_ID_MAX + 1];
    uint32_t version, api;
    char name[64];
    char perm[120];
    bool directory; /* @layout directory 或 dir */
    bool linked;    /* 外部目录引用，卸载只取消登记 */
} szapp_info_t;

/* 桌面只持有启动标识与显示名称。 */
typedef struct {
    char id[SZAPP_ID_MAX + 1];
    char name[sizeof(((szapp_info_t *)0)->name)];
} szapp_launcher_entry_t;

/* 同步访问 TF 卡，调用方应在后台任务中运行。安装不覆盖任何已有入口。 */
esp_err_t szapp_install(const char *id);
esp_err_t szapp_remove(const char *id);
esp_err_t szapp_launch(const char *id);
/* 返回 ESP_OK 表示已安装且入口有效；不存在返回 ESP_ERR_NOT_FOUND。 */
esp_err_t szapp_status(const char *id, szapp_info_t *out);
esp_err_t szapp_source_info(const char *id, szapp_info_t *out);
bool szapp_valid_id(const char *id);

/** 登记 /sdcard 下的目录；末级目录名必须等于入口 @id。直装目录移走后自动消失。 */
esp_err_t szapp_link_directory(const char *absolute_dir);
/** count 返回有效条目总数。out=NULL/capacity=0 可计数；缓冲不足时按 ID 保留前 capacity 项。 */
esp_err_t szapp_list_installed(szapp_launcher_entry_t *out, size_t capacity, size_t *count);
