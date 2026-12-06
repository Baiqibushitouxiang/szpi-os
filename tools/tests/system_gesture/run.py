"""使用独立主机目录编译真实 LVGL 与生产输入代码，不触碰固件 build。"""
import argparse
import pathlib
import subprocess
import sys

p = argparse.ArgumentParser()
p.add_argument('--build', required=True, type=pathlib.Path)
p.add_argument('--suite', choices=('system_gesture', 'home_capacity'), default='system_gesture')
a = p.parse_args()
source = pathlib.Path(__file__).resolve().parent.parent / a.suite
build = a.build.resolve()
build.mkdir(parents=True, exist_ok=True)
cmake = 'C:/Espressif/tools/cmake/3.30.2/bin/cmake.exe'
ctest = 'C:/Espressif/tools/cmake/3.30.2/bin/ctest.exe'
ninja = 'C:/Espressif/tools/ninja/1.12.1/ninja.exe'
vc = 'C:/Program Files (x86)/Microsoft Visual Studio/18/BuildTools/VC/Auxiliary/Build/vcvars64.bat'
script = f'''@echo off
call "{vc}" >nul
if errorlevel 1 exit /b 1
"{cmake}" -S "{source}" -B "{build}" -G Ninja -DCMAKE_MAKE_PROGRAM="{ninja}" -DCMAKE_BUILD_TYPE=Debug
if errorlevel 1 exit /b 1
"{cmake}" --build "{build}" --parallel 2
if errorlevel 1 exit /b 1
"{ctest}" --test-dir "{build}" --output-on-failure
exit /b %errorlevel%
'''
cmd = build / 'run.cmd'
cmd.write_text(script, encoding='ascii')
result = subprocess.run(['cmd.exe', '/d', '/c', str(cmd)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
text = result.stdout.decode('utf-8', errors='replace')
(build / 'run.log').write_text(text, encoding='utf-8')
print(text[-10000:])
sys.exit(result.returncode)
