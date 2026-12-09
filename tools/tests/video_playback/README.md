# 视频主机回归

此目录将原型的 parser、Service 与 App 回归整理为仓库内入口。Service 与 parser 直接编译当前生产源码；App 夹具直接包含当前生产 App。平台层使用真实 Windows 线程和文件 I/O，界面层使用真实 LVGL。JPEG 使用锁定 `esp_jpeg` 的输入回调类型桥接副本与 source TJPGD，主机没有执行 ESP32-S3 ROM。

## 环境和命令

需要 Windows、MSVC 的 C/C++ 工具链、CMake 3.22 及以上、Ninja、Python 3 和 Pillow。已还原的 `lvgl/lvgl` 与 `espressif/esp_jpeg` 必须匹配仓库的[依赖锁](../../../dependencies.lock)，脚本会核对组件标识和全部 `CHECKSUMS.json` 项。脚本不下载、复制或修改托管组件，不启动本地 IDF。

在已加载 MSVC 环境的开发者命令行，从仓库根目录运行：

```powershell
python tools/tests/video_playback/run.py --build build/video-playback
```

默认只读仓库根目录的 `managed_components`。也可显式指定一个已经按同一锁文件还原的组件目录，并让脚本加载 MSVC 环境：

```powershell
python tools/tests/video_playback/run.py --build build/video-playback --managed-components "[LOCKED_COMPONENTS_DIRECTORY]" --vcvars "[VCVARS64_BAT]" --cmake cmake --ninja ninja
```

方括号值替换为当前机器的实际路径。构建目录必须尚不存在；重跑时改用新的 `--build` 路径，保留前一次日志。脚本依赖 Windows 的线程、事件、SRWLOCK 和句柄接口，未声称支持 Linux 主机。既有 Linux ESP-IDF CI 继续验证目标固件。

## 覆盖与断言

- parser：32 项，生成 24 帧合成 JPEG，比较不同分块输入的完整 RGB565 输出，验证假标记、缺 DHT、渐进 JPEG、超尺寸、变尺寸、截断、尾随数据、空流、异常长度、压缩区上限、分配失败和取消；逐项检查分配归零，并验证解码像素与自制源图的误差。
- Service：35 项，直接运行生产 worker，覆盖两个 DISPLAY 槽同时持有、释放后继续、取消、阻塞读取、每次分配失败、任务启动失败、读取失败、正数短读、尺寸拒绝与反复重开；逐项检查 live/files/active 归零。
- App：16 项，使用真实 LVGL、真实 Service 和第 24 次实际 JPEG 解码后的事件门控，覆盖三种确定性 EOF 交错、最后 index 与完整末帧像素、延迟 flush 的指针和校验和、取消时 worker 引用、页面销毁、八轮主题重建、OOM、坏 SOF 和空文件停止 timer。门控只控制真实线程交错，不伪造 Service 状态。

`service_fixture.c` 保持作者原字节；App 仅调整两个包含路径；parser C 仅勘误主机解码器说明。素材生成与 parser 断言沿用作者脚本，去除原机器路径和外部构建入口。原始文件摘要及适配差异见[来源清单](source-provenance.json)。JPEG 桥接只在构建目录生成，并保留完整 diff；仓库和只读依赖中的生产解码器保持原样。

## 输出与边界

构建目录保存完整 `configure.log`、`build.log`、`parser.log`、`service.log`、`app.log`，以及逐条 argv、退出码与日志摘要的 `commands.json`。`results.json` 记录实际用例名、可执行文件长度和 SHA-256、来源、组件前后核对和独立解码参考摘要；`parser/results.json` 保存全部 parser 原始结果，`parser/decoded.rgb565` 保存独立参考。

主机断言验证逻辑、资源所有权与当前同步软件绘制路径。主机跟踪的堆分配不含线程栈、LVGL 内部分配、stdio 和分配器元数据；主机时间与吞吐量不作为实板指标。此目录没有视频实板、TF 卡或串口验证结果。

生产来源与目标 CI 状态见[原型说明](../../../docs/03-design/iterations/video-mjpeg-prototype.md)。目标产物必须关联准确 head 或 PR testmerge；旧本地 SDK GCC `ira` 内部错误未产生 App/ELF/map，保留为失败记录，不计入通过。
