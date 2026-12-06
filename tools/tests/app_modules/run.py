"""独立编译真实目录绑定与工程自带 Lua，不使用固件构建目录。"""
import argparse
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
p = argparse.ArgumentParser()
p.add_argument('--build', required=True)
p.add_argument('--source', type=pathlib.Path, default=REPO/'main/framework/src/fw_script.c')
p.add_argument('--lua32', action='store_true', help='使用与固件一致的 32 位 Lua 数值类型')
a = p.parse_args()
b = pathlib.Path(a.build).resolve()
b.mkdir(parents=True, exist_ok=True)
src = a.source.read_text(encoding='utf-8')
block = src[src.index('#define SCRIPT_APP_SD_ROOT'):src.index('static int prepare_libraries')]
# 仅重映射隔离主机目录中的挂载点；生产绑定逻辑保持原样。
block = block.replace('#define SCRIPT_APP_SD_ROOT "/sdcard"', '#define SCRIPT_APP_SD_ROOT "sdcard"')
(b/'bindings.inc').write_text(block, encoding='utf-8')
lua = REPO/'managed_components/espressif__lua/lua'
cmake = f'''cmake_minimum_required(VERSION 3.20)
project(app_modules C)
file(GLOB lua_sources "{lua.as_posix()}/*.c")
list(FILTER lua_sources EXCLUDE REGEX "/(lua|luac|onelua)\\\\.c$")
add_executable(app_modules "{(HERE/'test.c').as_posix()}" ${{lua_sources}})
target_include_directories(app_modules PRIVATE "{lua.as_posix()}" "{b.as_posix()}")
target_compile_definitions(app_modules PRIVATE _CRT_SECURE_NO_WARNINGS {'LUA_32BITS=1' if a.lua32 else ''})
if(MSVC)
 target_compile_options(app_modules PRIVATE /utf-8)
else()
 target_link_libraries(app_modules PRIVATE m)
endif()
'''
(b/'CMakeLists.txt').write_text(cmake, encoding='utf-8')
vc = pathlib.Path('C:/Program Files (x86)/Microsoft Visual Studio/18/BuildTools/VC/Auxiliary/Build/vcvars64.bat')
cm = 'C:/Espressif/tools/cmake/3.30.2/bin/cmake.exe'
ninja = 'C:/Espressif/tools/ninja/1.12.1/ninja.exe'
script = f'''@echo off
call "{vc}" >nul
if errorlevel 1 exit /b 1
"{cm}" -S "{b}" -B "{b}/build" -G Ninja -DCMAKE_MAKE_PROGRAM="{ninja}" -DCMAKE_BUILD_TYPE=Debug
if errorlevel 1 exit /b 1
"{cm}" --build "{b}/build" --parallel 2
if errorlevel 1 exit /b 1
cd /d "{b}"
"{b}/build/app_modules.exe"
exit /b %errorlevel%
'''
(b/'run.cmd').write_text(script, encoding='utf-8')
sys.exit(subprocess.run(['cmd.exe','/d','/c',str(b/'run.cmd')]).returncode)
