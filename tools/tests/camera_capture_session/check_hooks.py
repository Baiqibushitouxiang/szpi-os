"""验证诊断插桩的版本约束、会话边界和 VSYNC 分类位置。"""
from pathlib import Path
import sys

sys.path.insert(0, sys.argv[1])
from make_capture_hal import instrument

src = Path(sys.argv[2]).read_text(encoding="utf-8")
try:
    instrument(src + "/* incompatible */")
except ValueError:
    pass
else:
    raise AssertionError("accepted unknown HAL")

out = instrument(src)
assert "config->fb_location == CAMERA_FB_IN_PSRAM &&" in out
assert "config->pixel_format == PIXFORMAT_RGB565)\n        szpi_capture_begin" in out
idle = out.index("case CAM_STATE_IDLE:")
read = out.index("case CAM_STATE_READ_BUF:")
assert idle < out.index("++szpi_capture.idle") < read
assert read < out.index("++szpi_capture.read") < out.index("szpi_capture_decision(")
assert out.index("++szpi_capture.manual") < out.index("ll_cam_do_vsync(cam_obj);")
assert out.index("szpi_capture_begin(") < out.index("ll_cam_init_isr(cam_obj)")
assert out.index("vTaskDelete(cam_obj->task_handle)") < out.index("ll_cam_deinit(cam_obj)") < out.index("szpi_capture_end();")
