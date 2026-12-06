/* SPDX-FileCopyrightText: 2026 SZPI-OS */
#pragma once
#include <stdbool.h>

bool camera_audio_load_prepare(void);
bool camera_audio_load_start(void);
bool camera_audio_load_active(void);
bool camera_audio_load_end(void);
bool camera_audio_load_cleanup(void);
