/*
 * SPDX-FileCopyrightText: 2026 SZPI-OS
 *
 * Apps - Home（桌面）
 */

#pragma once

#include "fw_app_mgr.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const fw_app_desc_t app_home_desc;
/* 当前桌面按安装包 ID 定位，页号和格号从 0 起算。扫描尚未完成时返回 false。 */
bool app_home_package_position(const char *id, size_t *page, size_t *cell);
#if SZPI_DISPLAY_CHECK
void app_home_bench_fast(bool on);
/* 仅在静止时接受 95 或 65，单位为 ms。 */
void app_home_bench_snap_ms(unsigned ms);
#endif

#ifdef __cplusplus
}
#endif
