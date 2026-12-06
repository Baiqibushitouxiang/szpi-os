#pragma once
#include <stdbool.h>
#include "esp_err.h"
#include <stddef.h>

esp_err_t szapp_seed_bundled(void);
#ifdef SZPI_PLATFORM_CHECK
/* 修复六个首轮源包；赛事源包及入口另须双双通过首轮 SHA-256 或新版字节核对。 */
esp_err_t szapp_repair_first_import(void);
#endif
size_t szapp_bundle_count(void);
const char *szapp_bundle_id(size_t index);
bool szapp_bundle_matches(size_t index, const char *path);
