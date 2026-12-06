"""对照编译真实存储迭代器和脚本扫描器；不读写物理 TF 卡或固件 build。"""
from pathlib import Path
import argparse
import hashlib
import json
import math
import os
import re
import statistics
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
DEFAULT_BASE = "de84458467fa8039bf7c3e57e6be07f54352163a"


def source(path, ref=None):
    if ref:
        return subprocess.check_output(["git", "show", f"{ref}:{path}"], cwd=REPO).decode("utf-8")
    return (REPO / path).read_text(encoding="utf-8")


def extract(build, ref):
    storage = source("main/services/src/svc_storage.c", ref)
    runtime = source("main/framework/src/fw_script.c", ref)
    begin = storage.index("typedef struct {\n    DIR *dir;")
    end = storage.index("esp_err_t svc_storage_get_info", begin)
    (build / "scan_iterator.inc").write_text(storage[begin:end], encoding="utf-8")
    begin = runtime.index("#define SCRIPT_SCAN_DEPTH_MAX")
    end = runtime.index("/* -------------------------------- 运行 / 停止", begin)
    block = runtime[begin:end].replace('"/sdcard"', '"sdcard"').replace('"/internal"', '"internal"')
    meta = re.search(r"^#define SCRIPT_META_LINES\s+\d+", runtime, re.M)[0]
    (build / "scan_runtime.inc").write_text(meta + "\n" + block, encoding="utf-8")
    return "svc_storage_iter_next_ex(" in storage


def fixture(root, media_count):
    (root / "types/folder").mkdir(parents=True)
    (root / "types/sample.lua").write_bytes(b"1234567")
    sd = root / "sdcard"
    sd.mkdir()
    # 所有数据均为本次运行新建；媒体文件只有占位字节，不访问用户存储。
    if media_count:
        for index in range(media_count):
            folder = sd / f"media-{index % 12:02}"
            folder.mkdir(exist_ok=True)
            suffix = (".bmp", ".mp3", ".txt")[index % 3]
            (folder / f"item-{index:04}{suffix}").write_bytes(b"fixture")
        scripts = sd / "scripts"
        scripts.mkdir()
        for index in range(16):
            ext = ".LUA" if index % 2 else ".lua"
            (scripts / f"demo-{index:02}{ext}").write_text(
                f"-- @name Script {index:02}\n-- @desc Metadata {index:02}\nreturn true\n", encoding="utf-8")
        # 深度 6 可见，深度 7 超限；长路径被跳过，输出结果应保持一致。
        deep = sd
        for depth in range(1, 8):
            deep = deep / f"d{depth}"
            deep.mkdir()
            if depth >= 6:
                (deep / f"depth-{depth}.lua").write_bytes(b"return true\n")
        long_path = sd / ("a" * 110) / ("b" * 110)
        long_path.mkdir(parents=True)
        (long_path / "hidden.lua").write_bytes(b"return true\n")
        internal = root / "internal"
        internal.mkdir()
        (internal / "builtin.lua").write_bytes(b"-- @name Builtin\nreturn true\n")


def utf8_fixture(root):
    fixture(root, 0)
    media = root / "sdcard/中文媒体/照片与音乐"
    media.mkdir(parents=True)
    for index in range(12):
        suffix = (".bmp", ".mp3", ".txt")[index % 3]
        (media / f"媒体-{index:02}{suffix}").write_bytes(b"fixture")
    expected = [
        {"path": "sdcard/脚本合集/天气助手.lua", "name": "天气助手", "desc": "中文目录和文件名"},
        {"path": "sdcard/脚本合集/工具/计算器.LUA", "name": "计算工具", "desc": "大小写扩展名"},
        {"path": "internal/内置脚本/时钟.lua", "name": "内置时钟", "desc": "中文元信息"},
    ]
    for item in expected:
        path = root / item["path"]
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f'-- @name {item["name"]}\n-- @desc {item["desc"]}\nreturn true\n', encoding="utf-8")
    return sorted(expected, key=lambda item: item["path"])


def build_one(build, ref, cmake, ninja, vcvars):
    build.mkdir(parents=True, exist_ok=True)
    candidate = extract(build, ref)
    includes = [REPO / "main/services/include", REPO / "main/framework/include",
                HERE / "../szapp/stubs", build]
    include_text = " ".join(f'"{p.resolve().as_posix()}"' for p in includes)
    cmake_text = f'''cmake_minimum_required(VERSION 3.20)
project(script_scan C)
add_executable(script_scan "{(HERE / 'scan_test.c').as_posix()}")
target_include_directories(script_scan PRIVATE {include_text})
target_compile_definitions(script_scan PRIVATE SCAN_CANDIDATE={int(candidate)} _CRT_SECURE_NO_WARNINGS)
set_property(TARGET script_scan PROPERTY C_STANDARD 11)
if(MSVC)
  target_compile_options(script_scan PRIVATE /utf-8 /W4 /WX)
else()
  target_compile_definitions(script_scan PRIVATE _DEFAULT_SOURCE)
  target_compile_options(script_scan PRIVATE -Wall -Wextra -Werror)
endif()
'''
    (build / "CMakeLists.txt").write_text(cmake_text, encoding="utf-8")
    configure = [cmake, "-S", str(build), "-B", str(build / "build"), "-G", "Ninja",
                 f"-DCMAKE_MAKE_PROGRAM={ninja}", "-DCMAKE_BUILD_TYPE=Debug"]
    compile_cmd = [cmake, "--build", str(build / "build"), "--parallel", "2"]
    if os.name == "nt":
        script = "@echo off\n" + f'call "{vcvars}" >nul\nif errorlevel 1 exit /b 1\n'
        script += subprocess.list2cmdline(configure) + "\nif errorlevel 1 exit /b 1\n"
        script += subprocess.list2cmdline(compile_cmd) + "\nexit /b %errorlevel%\n"
        (build / "compile.cmd").write_text(script, encoding="utf-8")
        subprocess.run(["cmd.exe", "/d", "/c", str(build / "compile.cmd")], check=True)
    else:
        subprocess.run(configure, check=True)
        subprocess.run(compile_cmd, check=True)
    exe = build / "build" / ("script_scan.exe" if os.name == "nt" else "script_scan")
    return exe


def summarize(records):
    summary = {}
    for cap in (0, 1, 64):
        group = [r for r in records if r["cap"] == cap]
        assert len(group) == 31
        fixed = ["count", "digest", "stat_calls", "meta_opens", "dir_opens", "warnings",
                 "dir_live", "iter_live", "file_live"]
        item = {key: group[0][key] for key in fixed}
        assert all(item[key] == 0 for key in ("dir_live", "iter_live", "file_live"))
        assert all(all(r[key] == item[key] for key in fixed) for r in group)
        times = sorted(r["host_us"] for r in group)
        item.update(samples=len(times), host_median_us=statistics.median(times),
                    host_p95_us=times[math.ceil(.95 * len(times)) - 1])
        summary[str(cap)] = item
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", required=True, type=Path)
    parser.add_argument("--baseline-ref", default=DEFAULT_BASE)
    parser.add_argument("--media-count", type=int, default=1200)
    parser.add_argument("--cmake", default="C:/Espressif/tools/cmake/3.30.2/bin/cmake.exe" if os.name == "nt" else "cmake")
    parser.add_argument("--ninja", default="C:/Espressif/tools/ninja/1.12.1/ninja.exe" if os.name == "nt" else "ninja")
    parser.add_argument("--vcvars", default="C:/Program Files (x86)/Microsoft Visual Studio/18/BuildTools/VC/Auxiliary/Build/vcvars64.bat")
    args = parser.parse_args()
    assert args.media_count >= 0
    build = args.build.resolve()
    build.mkdir(parents=True, exist_ok=True)
    exes = {"baseline": build_one(build / "baseline", args.baseline_ref, args.cmake, args.ninja, args.vcvars),
            "candidate": build_one(build / "candidate", None, args.cmake, args.ninja, args.vcvars)}
    candidate_commit = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=REPO, text=True).strip()
    changes = subprocess.check_output(["git", "status", "--porcelain"], cwd=REPO, text=True).splitlines()
    source_paths = ("main/services/src/svc_storage.c", "main/framework/src/fw_script.c",
                    "main/services/include/svc_storage.h", "tools/tests/app_modules/scan_test.c",
                    "tools/tests/app_modules/scan_run.py")
    source_hashes = {path: hashlib.sha256(source(path).encode("utf-8")).hexdigest() for path in source_paths}
    report = {"baseline_ref": args.baseline_ref, "candidate_commit": candidate_commit,
              "candidate_worktree_changes": changes, "source_sha256_utf8_lf": source_hashes,
              "media_files": args.media_count,
              "scope": "主机隔离目录，3 次预热后 31 次；不代表 TF 卡或设备端耗时", "cases": {}}
    for name, media_count in (("empty", 0), ("mixed", args.media_count), ("utf8", 12)):
        with tempfile.TemporaryDirectory(prefix="szpi-scan-", dir=build) as temp:
            expected = utf8_fixture(Path(temp)) if name == "utf8" else None
            if expected is None:
                fixture(Path(temp), media_count)
            case = {}
            for label, exe in exes.items():
                result = subprocess.run([str(exe)], cwd=temp, check=True, capture_output=True, encoding="utf-8")
                (build / f"{name}-{label}.jsonl").write_text(result.stdout, encoding="utf-8")
                case[label] = summarize([json.loads(line) for line in result.stdout.splitlines()])
                if expected is not None:
                    dump = subprocess.run([str(exe), "--dump"], cwd=temp, check=True,
                                          capture_output=True, encoding="utf-8")
                    rows = [line.split("\t") for line in dump.stdout.splitlines()]
                    assert all(len(row) == 3 for row in rows), (label, rows)
                    entries = [dict(zip(("path", "name", "desc"), row)) for row in rows]
                    assert entries == expected, (label, entries, expected)
                    case[label]["entries"] = entries
                    (build / f"{name}-{label}-entries.json").write_text(
                        json.dumps(entries, ensure_ascii=False, indent=2), encoding="utf-8")
            for cap in ("0", "1", "64"):
                before, after = case["baseline"][cap], case["candidate"][cap]
                for key in ("count", "digest", "meta_opens", "dir_opens", "warnings"):
                    assert before[key] == after[key], (name, cap, key, before, after)
                assert after["stat_calls"] == 0
            if expected is not None:
                case["expected_entries"] = expected
                for label in exes:
                    assert case[label]["64"]["count"] == 3
                    assert case[label]["64"]["meta_opens"] == 3
                    assert case[label]["64"]["dir_opens"] == 7
                    assert case[label]["64"]["warnings"] == 0
                assert case["baseline"]["64"]["stat_calls"] == 15
            elif media_count:
                assert case["candidate"]["64"]["count"] == 18
                assert case["baseline"]["64"]["stat_calls"] == media_count + 18
            report["cases"][name] = case
    text = json.dumps(report, ensure_ascii=False, indent=2)
    (build / "report.json").write_text(text, encoding="utf-8")
    print(text)


if __name__ == "__main__":
    main()
