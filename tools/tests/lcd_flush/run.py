"""独立编译 LCD 生产代码并运行 DMA 所有权回归及显式耗时模型。"""
import argparse
import os
import pathlib
import shutil
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--build', required=True, type=pathlib.Path)
    parser.add_argument('--baseline-ref', help='从 Git 提取该版本的 LCD 源文件；不改工作树')
    args = parser.parse_args()
    source = pathlib.Path(__file__).resolve().parent
    repo = source.parents[2]
    build = args.build.resolve()
    build.mkdir(parents=True, exist_ok=True)
    lcd = repo / 'main/peripherals/src/periph_lcd.c'
    if args.baseline_ref:
        content = subprocess.check_output(
            ['git', 'show', f'{args.baseline_ref}:main/peripherals/src/periph_lcd.c'], cwd=repo)
        lcd = build / 'baseline-lcd.c'
        lcd.write_bytes(content)
    pipeline_tests = 'OFF' if args.baseline_ref else 'ON'
    if os.name == 'nt':
        cmake = shutil.which('cmake') or 'C:/Espressif/tools/cmake/3.30.2/bin/cmake.exe'
        ctest = str(pathlib.Path(cmake).with_name('ctest.exe'))
        ninja = shutil.which('ninja') or 'C:/Espressif/tools/ninja/1.12.1/ninja.exe'
        vc = 'C:/Program Files (x86)/Microsoft Visual Studio/18/BuildTools/VC/Auxiliary/Build/vcvars64.bat'
        script = f'''@echo off
call "{vc}" >nul
if errorlevel 1 exit /b 1
"{cmake}" -S "{source}" -B "{build}" -G Ninja -DCMAKE_MAKE_PROGRAM="{ninja}" -DCMAKE_BUILD_TYPE=Debug -DLCD_SOURCE="{lcd}" -DLCD_PIPELINE_TESTS={pipeline_tests}
if errorlevel 1 exit /b 1
"{cmake}" --build "{build}" --parallel 2
if errorlevel 1 exit /b 1
"{ctest}" --test-dir "{build}" --output-on-failure
if errorlevel 1 exit /b 1
"{build / 'flush_base.exe'}" pipeline
exit /b %errorlevel%
'''
        cmd = build / 'run.cmd'
        cmd.write_text(script, encoding='ascii')
        commands = [['cmd.exe', '/d', '/c', str(cmd)]]
    else:
        commands = [
            ['cmake', '-S', str(source), '-B', str(build), '-DCMAKE_BUILD_TYPE=Debug',
             f'-DLCD_SOURCE={lcd}', f'-DLCD_PIPELINE_TESTS={pipeline_tests}'],
            ['cmake', '--build', str(build), '--parallel', '2'],
            ['ctest', '--test-dir', str(build), '--output-on-failure'],
            [str(build / 'flush_base'), 'pipeline'],
        ]
    text, code = '', 0
    for command in commands:
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        text += result.stdout.decode('utf-8', errors='replace')
        code = result.returncode
        if code:
            break
    (build / 'run.log').write_text(text, encoding='utf-8')
    print(text[-12000:])
    return code


if __name__ == '__main__':
    sys.exit(main())
