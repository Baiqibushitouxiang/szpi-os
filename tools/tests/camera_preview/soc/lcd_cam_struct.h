#pragma once
#include <stdint.h>

/* S3 CAM_CTRL: DIV_NUM[16:9], B[22:17], A[28:23], CLK_SEL[30:29]. */
typedef union {
    uint32_t val;
    struct {
        uint32_t unused : 9, cam_clkm_div_num : 8, cam_clkm_div_b : 6, cam_clkm_div_a : 6,
                 cam_clk_sel : 2, reserved : 1;
    };
} lcd_cam_cam_ctrl_reg_t;
typedef struct { volatile lcd_cam_cam_ctrl_reg_t cam_ctrl; } lcd_cam_dev_t;
extern lcd_cam_dev_t LCD_CAM;
