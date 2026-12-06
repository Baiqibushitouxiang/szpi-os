# szapp 原生主机回归

恢复托管 Lua 依赖后，在已配置 C 编译器及 Python 的终端运行：

```sh
cmake -S tools/tests/szapp -B build-host-szapp -DCMAKE_BUILD_TYPE=Debug
cmake --build build-host-szapp --config Debug
ctest --test-dir build-host-szapp -C Debug --output-on-failure
```

独立 worktree 可通过 `-DLUA_SOURCE_DIR=/path/to/lua` 指向只读 Lua 源码目录，目录内需含 onelua.c。MSVC 使用仓库的 win 兼容头与 C11 atomics 选项。

catalog_files 编译真实目录包与索引实现。package_handoff 编译从当前 fw_script.c 原样提取的任务入口、启动流程及模块加载函数。抽取器先保留完整 app_module_reader_t 和 app_read_module，再输出依赖它们的 app_execute_module，继续使用生产的 1,024 B lua_load 流式读取；RTOS、UI 与服务接口由测试适配，现有启动交接断言保持不变。

这两个用例验证主机控制流程、包处理和资源交接；不代表真实 TF 卡、Lua 任务调度或设备堆实测。
