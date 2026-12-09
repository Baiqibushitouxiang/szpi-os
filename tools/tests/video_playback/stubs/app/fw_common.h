#pragma once
#include "lvgl.h"
#include "fw_app_mgr.h"
lv_obj_t *fw_ui_page(lv_obj_t **);
lv_obj_t *fw_ui_icon_btn(lv_obj_t *,const lv_image_dsc_t *,const char *,int32_t,lv_event_cb_t,void *);
lv_color_t fw_theme_color_text_primary(void);
const lv_font_t *fw_asset_font_cn(void);
