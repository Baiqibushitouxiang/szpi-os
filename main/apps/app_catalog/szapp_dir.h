/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#pragma once
#include "szapp.h"

enum { SZAPP_PATH_CAP = 224 };
esp_err_t szapp_dir_type(const char *path, bool directory);
esp_err_t szapp_dir_entry(const char *absolute, const char *id, char entry[SZAPP_PATH_CAP], bool check);
/* 仅在 FatFs 已枚举出目录时传入 directory_seen=true。 */
esp_err_t szapp_dir_status(const char *id, bool directory_seen, szapp_info_t *out);
esp_err_t szapp_dir_list(szapp_launcher_entry_t *out, size_t capacity, size_t *count);
