/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#pragma once
#ifdef ESP_PLATFORM
#define SZAPP_ROOT "/sdcard"
#else
/* 独立主机测试使用临时工作目录。 */
#define SZAPP_ROOT "."
#endif
#define SZAPP_PACKAGES SZAPP_ROOT "/packages"
#define SZAPP_APPS SZAPP_ROOT "/apps"
