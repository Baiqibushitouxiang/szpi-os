#pragma once
#include "esp_err.h"
#include <stddef.h>
esp_err_t fw_script_run(const char *path);
esp_err_t fw_script_stop(void);
esp_err_t fw_script_run_package(const char *path, char *source, size_t size, const char *perm);
