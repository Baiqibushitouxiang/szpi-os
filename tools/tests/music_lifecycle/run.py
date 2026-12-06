#!/usr/bin/env python3
"""构建真实 Music、App 管理器与 LVGL 的独立主机回归，不调用固件构建。"""

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--lvgl-source-dir', type=Path)
    parser.add_argument('--host-lvgl-library', type=Path)
    parser.add_argument('--baseline', metavar='REV', help='从指定 Git 提交取原始 Music 文件')
    parser.add_argument('--cmake', default='cmake')
    parser.add_argument('--ninja', type=Path)
    parser.add_argument('--vcvars', type=Path, help='Windows 的 vcvars64.bat；已配置编译环境时可省略')
    parser.add_argument('--log', type=Path)
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[3]
    build = args.build_dir.resolve()
    build.mkdir(parents=True, exist_ok=True)
    lvgl = (args.lvgl_source_dir or repo / 'managed_components/lvgl__lvgl').resolve()
    if not (lvgl / 'CMakeLists.txt').is_file():
        parser.error(f'请用 --lvgl-source-dir 指定已还原的 LVGL 源码：{lvgl}')
    cmake = shutil.which(args.cmake)
    if not cmake:
        parser.error(f'找不到 CMake：{args.cmake}')
    ctest = Path(cmake).with_name('ctest.exe' if os.name == 'nt' else 'ctest')
    if not ctest.is_file():
        parser.error(f'找不到与 CMake 配套的 CTest：{ctest}')
    source = repo / 'main/apps/app_music/app_music.c'
    if args.baseline:
        source = build / 'baseline-app_music.c'
        result = subprocess.run(['git', '-C', str(repo), 'show',
                                 f'{args.baseline}:main/apps/app_music/app_music.c'],
                                check=True, stdout=subprocess.PIPE)
        source.write_bytes(result.stdout)
    configure = [cmake, '-S', str(Path(__file__).resolve().parent), '-B', str(build),
                 '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Debug',
                 f'-DLVGL_SOURCE_DIR={lvgl.as_posix()}',
                 f'-DMUSIC_SOURCE={source.as_posix()}',
                 f'-DMUSIC_EXPECT_BASELINE={"ON" if args.baseline else "OFF"}',
                 f'-DHOST_LVGL_LIBRARY={args.host_lvgl_library.resolve().as_posix() if args.host_lvgl_library else ""}']
    if args.ninja:
        configure.append(f'-DCMAKE_MAKE_PROGRAM={args.ninja.resolve().as_posix()}')
    commands = [configure, [cmake, '--build', str(build)],
                [str(ctest), '--test-dir', str(build), '-V', '--output-on-failure']]
    metadata = [f'MUSIC_SOURCE={source.as_posix()}',
                f'MUSIC_SOURCE_SHA256={hashlib.sha256(source.read_bytes()).hexdigest()}',
                f'BASELINE_REV={args.baseline or "candidate"}',
                f'LVGL_SOURCE_DIR={lvgl.as_posix()}']
    if args.host_lvgl_library:
        metadata.append(f'HOST_LVGL_LIBRARY_SHA256={hashlib.sha256(args.host_lvgl_library.read_bytes()).hexdigest()}')
    metadata.extend('COMMAND=' + subprocess.list2cmdline(command) for command in commands)
    header = '\n'.join(metadata) + '\n'
    print(header, end='', flush=True)
    log_path = (args.log or build / 'run.log').resolve()
    log_path.parent.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, PYTHONIOENCODING='utf-8')
    with log_path.open('w', encoding='utf-8') as log:
        log.write(header)
        log.flush()
        if args.vcvars:
            if os.name != 'nt' or not args.vcvars.is_file():
                parser.error('--vcvars 需要 Windows 上实际存在的 vcvars64.bat')
            # 仅生成主机编译脚本；每步失败即停止，不触及设备或固件构建入口。
            script = build / 'run.cmd'
            lines = ['@echo off', subprocess.list2cmdline(['call', str(args.vcvars)])]
            lines += ['if errorlevel 1 exit /b %errorlevel%']
            for command in commands:
                lines += [subprocess.list2cmdline(command), 'if errorlevel 1 exit /b %errorlevel%']
            script.write_text('\n'.join(lines) + '\n', encoding='utf-8')
            commands = [['cmd.exe', '/d', '/c', str(script)]]
        for command in commands:
            proc = subprocess.run(command, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            output = proc.stdout.decode('utf-8', errors='replace')
            log.write(output)
            log.flush()
            print(output, end='', flush=True)
            if proc.returncode:
                return proc.returncode
    print(f'LOG={log_path.as_posix()}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
