"""在主机编译同一套任务入口与启动函数，仅替换其 RTOS、UI 和服务依赖。"""
from pathlib import Path
import re
import sys

src = Path(sys.argv[1]).read_text(encoding="utf-8")
names = ("parse_perm_list", "read_perm", "perm_allow", "register_modules",
         "app_component_ok", "app_relative_ok", "app_check_file", "app_path", "app_execute_module",
         "app_module_names", "app_module", "register_package_app", "prepare_libraries",
         "cancel_package_start", "start_script", "stop_script", "script_task", "name_of",
         "schedule_script", "fw_script_run", "fw_script_run_package", "fw_script_stop")
reader_type = re.search(r"^typedef struct \{\n(?:[^{}\n]*\n)+\} app_module_reader_t;", src, re.M)
reader_function = re.search(r"^static const char \*app_read_module\([^;{}]*\)\n\{.*?^\}", src, re.M | re.S)
if not reader_type or not reader_function:
    raise RuntimeError("production stream reader definition missing")
parts = []
for name in names:
    if name == "app_execute_module":
        parts.extend((reader_type[0], reader_function[0]))
    match = re.search(r"^(?:static )?\w+ " + name + r"\([^;{}]*\)\n\{.*?^\}", src, re.M | re.S)
    if not match:
        raise RuntimeError(f"production function missing: {name}")
    parts.append(match[0])
Path(sys.argv[2]).write_text("\n\n".join(parts), encoding="utf-8")
