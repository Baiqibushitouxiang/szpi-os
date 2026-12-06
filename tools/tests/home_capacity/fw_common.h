#pragma once
#include "fw_app_mgr.h"
#include "fw_asset.h"
#include "fw_statusbar.h"
#include "fw_theme.h"
#include "fw_ui.h"
#include "fw_window.h"

static inline bool fw_script_owns_screen(void) { return false; }
static inline esp_err_t fw_script_stop(void) { return ESP_OK; }
