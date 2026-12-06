/* 仅供显式启用的板上基准调用。在交互基准回到桌面后，从未持有 LVGL 锁的任务调用。 */
#pragma once

#include <stdbool.h>

bool board_endurance(void);
