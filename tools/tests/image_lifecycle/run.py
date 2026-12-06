#!/usr/bin/env python3
"""从固定基线和当前源码抽取真实 BMP loader，执行同一份主机回归。"""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess

BASE = "f533ea612debfa743e757fb493d914cefffb2435"
SOURCE = "main/apps/app_image/app_image.c"


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def extract(data: bytes) -> bytes:
    # 保留生产常量、读整数函数和整个 load_bmp，不改写函数或循环。
    begin = data.index(b"#define BMP_MAX_W")
    end = data.index(b"\n/* ------------------------------ ", begin)
    return data[begin:end] + b"\n"


def checked(args: list[str], cwd: Path, log: Path) -> None:
    result = subprocess.run(args, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    log.write_text(result.stdout + result.stderr, encoding="utf-8")
    if result.returncode:
        raise RuntimeError(f"Command failed ({result.returncode}); see {log}: {args}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", default=BASE)
    parser.add_argument("--build-dir", default="build-host-image-lifecycle")
    parser.add_argument("--cmake", default=shutil.which("cmake"))
    parser.add_argument("--generator")
    parser.add_argument("--baseline-only", action="store_true")
    options = parser.parse_args()
    if not options.cmake:
        parser.error("Pass --cmake when cmake is absent from PATH")
    test_dir = Path(__file__).resolve().parent
    repo = test_dir.parents[2]
    build = (repo / options.build_dir).resolve()
    build.mkdir(parents=True, exist_ok=True)
    resolved = subprocess.check_output(["git", "rev-parse", f"{options.base}^{{commit}}"], cwd=repo, text=True).strip()
    sources = {
        "baseline": subprocess.check_output(["git", "show", f"{resolved}:{SOURCE}"], cwd=repo),
        "candidate": (repo / SOURCE).read_bytes(),
    }
    variants = ["baseline"] if options.baseline_only else list(sources)
    for variant in variants:
        folder = build / "extracted" / variant
        folder.mkdir(parents=True, exist_ok=True)
        (folder / "bmp_loader.inc").write_bytes(extract(sources[variant]))
    configure = [options.cmake, "-S", str(test_dir), "-B", str(build / "cmake"),
                 f"-DLOADER_DIR={(build / 'extracted').as_posix()}",
                 f"-DTEST_VARIANTS={';'.join(variants)}", "-DCMAKE_BUILD_TYPE=Debug"]
    if options.generator:
        configure += ["-G", options.generator]
    checked(configure, repo, build / "configure.log")
    checked([options.cmake, "--build", str(build / "cmake"), "--config", "Debug", "--parallel", "2"],
            repo, build / "build.log")
    report = {
        "baseline_commit": resolved,
        "candidate_head": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo, text=True).strip(),
        "worktree_status": subprocess.check_output(["git", "status", "--porcelain"], cwd=repo, text=True),
        "environment": "Host; in-memory LVGL file adapter; API counts only, no physical storage timing",
        "source": SOURCE,
        "test_sha256": digest((test_dir / "test.c").read_bytes()),
        "runner_sha256": digest(Path(__file__).read_bytes()),
        "cmake_sha256": digest((test_dir / "CMakeLists.txt").read_bytes()),
        "variants": {},
    }
    for variant in variants:
        paths = [build / "cmake" / "Debug" / f"bmp_{variant}.exe",
                 build / "cmake" / f"bmp_{variant}.exe", build / "cmake" / f"bmp_{variant}"]
        executable = next(path for path in paths if path.is_file())
        pixels = build / "pixels" / variant
        pixels.mkdir(parents=True, exist_ok=True)
        output = subprocess.check_output([str(executable), str(pixels)], cwd=repo, text=True, encoding="utf-8")
        (build / f"{variant}.json").write_text(output, encoding="utf-8")
        result = json.loads(output)
        for image in result["successful_images"]:
            data = (pixels / f"{image['case']}.rgb565").read_bytes()
            assert len(data) == image["pixels"] * 2
            image["decoded_sha256"] = digest(data)
            image["input_sha256"] = digest((pixels / f"{image['case']}.bmp").read_bytes())
        report["variants"][variant] = {
            "production_source_sha256": digest(sources[variant]),
            "extracted_loader_sha256": digest(extract(sources[variant])),
            **result,
        }
    if len(variants) == 2:
        before = report["variants"]["baseline"]["successful_images"]
        after = report["variants"]["candidate"]["successful_images"]
        assert len(before) == len(after)
        for old, new in zip(before, after):
            assert {k: v for k, v in old.items() if k != "seeks"} == {k: v for k, v in new.items() if k != "seeks"}
            assert new["seeks"] == 1
            name = f"{new['case']}.rgb565"
            assert (build / "pixels" / "baseline" / name).read_bytes() == (build / "pixels" / "candidate" / name).read_bytes()
        report["decoded_bytes_match"] = True
    name = "baseline-proof.json" if options.baseline_only else "report.json"
    (build / name).write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    for variant, item in report["variants"].items():
        camera = item["successful_images"][0]
        print(f"{variant}: {item['passed_cases']} cases; camera seeks={camera['seeks']}, "
              f"reads={camera['reads']}, peak={camera['peak_bytes']} B, live={item['live_bytes']} B")
    print(f"Evidence: {build / name}")


if __name__ == "__main__":
    main()
