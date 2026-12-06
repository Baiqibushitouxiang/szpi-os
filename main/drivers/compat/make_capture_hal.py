"""为诊断构建生成受控的 esp32-camera 2.2.0 HAL 副本。"""

import hashlib
from pathlib import Path
import sys


def instrument(source):
    digest = hashlib.sha256(source.encode("utf-8")).hexdigest()
    if digest != "1552a0fc1f0b4c1e795b8e6d779e97d7a66e6d517ab654389e4faf1cbff744fa":
        raise ValueError(f"unreviewed cam_hal.c SHA-256 {digest}")

    def replace(old, new):
        nonlocal source
        if source.count(old) != 1:
            raise ValueError(f"expected one cam_hal.c match: {old}")
        source = source.replace(old, new)

    replace('#include "cam_hal.h"', '#include "cam_hal.h"\n#include "camera_capture_session.h"')
    old = "cam_obj->height = resolution[frame_size].height;"
    replace(old, old + """
    if (cam_obj->psram_mode && config->fb_location == CAMERA_FB_IN_PSRAM &&
        config->pixel_format == PIXFORMAT_RGB565)
        szpi_capture_begin(cam_obj->width, cam_obj->height, config->fb_count);""")
    old = "ret = ll_cam_init_isr(cam_obj);"
    replace(old, "if (szpi_capture.active) szpi_capture_descriptor_bins(cam_obj->dma_node_cnt);\n    " + old)
    old = "ll_cam_do_vsync(cam_obj);"
    replace(old, "if (szpi_capture.active) ++szpi_capture.manual;\n            " + old)
    old = "if (xQueueSendFromISR(cam->event_queue, (void *)&cam_event, HPTaskAwoken) != pdTRUE) {"
    replace(old, """bool observe_vsync = szpi_capture.active && cam_event == CAM_VSYNC_EVENT;
    if (observe_vsync) ++szpi_capture.irq;
    """ + old)
    old = "cam->state = CAM_STATE_IDLE;\n#if CAM_LOG_SPAM_EVERY_FRAME"
    replace(old, """cam->state = CAM_STATE_IDLE;
        if (observe_vsync) {
            ++szpi_capture.irq_dropped;
            return;
        }
#if CAM_LOG_SPAM_EVERY_FRAME""")
    old = "if (cam_event == CAM_VSYNC_EVENT) {\n                    //DBG_PIN_SET(1);"
    # IDLE 和 READ_BUF 在上游有相同的条件与注释，按分支上下文定位。
    idle = "case CAM_STATE_IDLE: {\n                " + old
    replace(idle, idle + "\n                    if (szpi_capture.active) ++szpi_capture.idle;")
    read = "} else " + old
    replace(read, read + "\n                    if (szpi_capture.active) ++szpi_capture.read;")
    old = "size_t written = 0, capacity = 0;"
    replace(old, old + "\n                                unsigned first_idx = 0, first_missing = 0;")
    old = """written += ll_cam_dma_desc_get_length(&cam_obj->frames[frame_pos].dma[i]);
                                    capacity += ll_cam_dma_desc_get_size(&cam_obj->frames[frame_pos].dma[i]);"""
    replace(old, """unsigned len = ll_cam_dma_desc_get_length(&cam_obj->frames[frame_pos].dma[i]);
                                    unsigned size = ll_cam_dma_desc_get_size(&cam_obj->frames[frame_pos].dma[i]);
                                    written += len;
                                    capacity += size;
                                    if (!first_missing && len < size) {
                                        first_idx = i;
                                        first_missing = size - len;
                                    }""")
    old = "if (written < capacity) {"
    replace(old, """if (szpi_capture.active)
                                    szpi_capture_decision(written, capacity, first_idx, first_missing, frame_pos);
                                """ + old)
    old = "CAM_WARN_THROTTLE(warn_psram_short_cnt,"
    replace(old, "if (!szpi_capture.active) " + old)
    old = "ll_cam_deinit(cam_obj);"
    replace(old, old + "\n    szpi_capture_end();")
    return source


if __name__ == "__main__":
    src, dst = map(Path, sys.argv[1:])
    if src.resolve() == dst.resolve():
        raise ValueError("output must be a separate file")
    dst.write_bytes(instrument(src.read_text(encoding="utf-8")).encode("utf-8"))
