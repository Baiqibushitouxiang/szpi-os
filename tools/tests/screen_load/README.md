# screen_load 主机回归

此入口编译当前仓库的 periph_lcd.c、screen_load_check.c 和真实 LVGL。恢复托管依赖后，在已配置 C / C++ 编译器的终端运行：

```sh
cmake -S tools/tests/screen_load -B build-host-screen-load -DCMAKE_BUILD_TYPE=Debug
cmake --build build-host-screen-load --config Debug
ctest --test-dir build-host-screen-load -C Debug --output-on-failure
```

独立 worktree 可通过 `-DLVGL_SOURCE_DIR=/path/to/lvgl` 指向只读依赖。已有同配置 LVGL 库可用 `-DHOST_LVGL_LIBRARY=/path/to/lvgl.lib`，头文件路径仍需一致。该配置要求 LV_CONF_SKIP、LV_USE_SNAPSHOT=1、LV_USE_STDLIB_MALLOC=LV_STDLIB_CLIB 及匹配的编译器 / 运行库。

8 个场景保留原有重复运行、排队错误、错误行、分配失败、小栈 worker、worker 创建失败，并增加即时和批量完成回调。适配器模拟计数信号量、FromISR 唤醒与 SDK 忽略回调 bool 返回值的行为；DMA 完成前保留原指针、长度和校验值，复制进入时检查目标与在途缓冲无重叠。每个矩形恰好归还一次 LVGL flush-ready，结束后校验回调恢复、计数令牌 / 队列 / worker / shadow 缓冲归零。

场景使用真实 LVGL 和生产送屏函数，硬件传输与调度由主机适配器驱动。这里验证控制流程、像素一致性和资源所有权，不表示开发板时延或 ISR 实测。
