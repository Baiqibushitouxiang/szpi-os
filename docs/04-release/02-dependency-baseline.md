# 依赖与构建基线

目标是让独立源码副本获得可审查、可解释的构建输入。源码依赖由 [main/idf_component.yml](../../main/idf_component.yml) 声明，实际解析结果由 [dependencies.lock](../../dependencies.lock) 固定。锁文件由 ESP-IDF 组件管理器维护，不手工改写其版本或哈希。

## 已记录的实板环境

[开发交接](../../HANDOFF.md) 记录的环境是 ESP-IDF `v6.1-dirty`，commit `fff9895c82d744c7237be8847347bdd1b07c6643`，GCC 15.2.0。配置快照为 [sdkconfig.board-8078530f](../../handoff/sdkconfig.board-8078530f)，根目录的旧生成配置与该实板配置分别保留。

2026-12-06 对 SDK 主仓库及 28 个递归子模块逐仓进行只读审计，共 29 个仓库的 HEAD 均匹配各自锁定值，审计期间状态稳定。对 Git 报告的差异读取 HEAD blob，并与工作树原始字节和 Git blob hash 比较，结果为：

- 786 个路径只有文件 mode 差异，原始内容与 HEAD 完全相同。
- 16 个缺失路径均为符号链接：主仓库 `idf_as_lib` 示例 15 个，NimBLE 的 RIOT 端口 1 个，本工程构建未使用这些路径。
- 其他实际内容修改、暂存修改、未跟踪路径及 `assume-unchanged` / `skip-worktree` 遮蔽路径均为 0。

因此，历史 `dirty` 标记不表示本工程依赖了未归档的 SDK 功能补丁。原始每文件审计证据保存在维护者本机备份中。核验不以 `--ignore-space-at-eol` 的摘要代替逐字节比较，也不覆盖 SDK 忽略文件对全部外部环境的影响。

[官方 v6.1 签名标签](https://api.github.com/repos/espressif/esp-idf/git/tags/4dc1c65503e98e9a6b4c3c5646237280ba79829b) 指向相同 commit。CI 声明使用 `espressif/idf:v6.1`；本轮从当前网络读取容器 Registry 元数据未成功，容器拉取与 Linux Actions 构建结果须单独记录。SDK 标签相同不代表工具链、容器和固件字节相同。

[默认配置](../../sdkconfig.defaults) 是新构建的配置策略；实板快照用于对齐已知板卡配置。修改配置使用 ESP-IDF 的配置流程，避免直接编辑自动生成的配置。诊断构建和日常构建分别使用独立目录及配置。

## 锁定组件

| 组件 | 锁定版本 |
| --- | --- |
| chmorgan/esp-libhelix-mp3 | 1.0.3 |
| espressif/cjson | 1.7.19~2 |
| espressif/esp32-camera | 2.2.0 |
| espressif/esp_jpeg | 1.3.2 |
| espressif/esp_lcd_touch | 1.2.1 |
| espressif/esp_lcd_touch_ft5x06 | 1.1.1 |
| espressif/esp_lvgl_port | 2.9.2 |
| espressif/esp_websocket_client | 1.8.0 |
| espressif/lua | 5.5.1 |
| espressif/mqtt | 1.1.0 |
| lvgl/lvgl | 9.6.0~1 |
| idf | 6.1.0 |

锁文件格式为 `3.0.0`，目标为 `esp32s3`，组件源是公开 ESP Component Registry。变更依赖时将组件清单与组件管理器生成的锁文件一同 review，重新检查 ABI 与构建结果。

## 托管目录核验

2026-12-06 对 11 个本地托管组件的 `CHECKSUMS.json` 逐文件执行 SHA-256 校验，共 7,711 个记录文件全部匹配，无缺失、无内容差异。记录文件总大小为 203,745,921 bytes，其中 LVGL 占 194,521,531 bytes。该步骤核验的是本地内容与组件校验元数据的一致性。

Lua 的 32 位 ABI 编译定义另与 [Registry 官方 5.5.1 归档](https://components.espressif.com/api/downloads/?object_type=component&object_id=5251ed14-7f8f-46ad-b79d-9c6985b67f90) 中的 CMake 对比，内容一致，SHA-256 均为：

```text
2f631c4871601c305967b47b551ae3cdfb7617a02430e03498a71fc63ab80211
```

[Registry 使用说明](https://components.espressif.com/components/espressif/lua/versions/5.5.1/readme) 也说明该组件使用 32 位整数与浮点数。以下定义属于锁定组件的上游行为，不作为本工程额外的未提交补丁：

```cmake
target_compile_definitions(${COMPONENT_LIB} PUBLIC LUA_32BITS=1)
target_compile_definitions(${COMPONENT_LIB} PRIVATE LUAI_MAXSTACK=${CONFIG_LUA_MAXSTACK})
```

[Framework CMake](../../main/framework/CMakeLists.txt) 同样设置 `LUA_32BITS=1`，保持调用侧 ABI 一致。发布策略保留锁文件，忽略按锁还原的托管下载目录；工程兼容逻辑保存在下面列出的源码路径中。

## 工程内的构建兼容逻辑

以下内容保存在项目源码中，需纳入发布：

- [顶层 CMake](../../CMakeLists.txt)：第三方组件 GCC 14 / 15 告警兼容、LVGL 性能编译与相机链接包装。
- [camera_cache_align.c](../../main/drivers/compat/camera_cache_align.c)：相机 DMA 帧缓存行对齐包装。
- [camera_rx_block.c](../../main/drivers/compat/camera_rx_block.c)：相机接收块相关包装。
- [capture_session.cmake](../../main/drivers/compat/capture_session.cmake) 与 [make_capture_hal.py](../../main/drivers/compat/make_capture_hal.py)：诊断构建从锁定组件生成替代编译输入；匹配不符时停止，原托管源码保持不变。

目录是否纳入发布以真实 CMake 的依赖为准。后续如需修改托管组件，先把变化整理为独立工程组件、明确的覆盖路径或可验证补丁；避免只在忽略目录里保留构建必需代码。

## 独立源码副本构建记录

2026-12-06，集成人员按当时的 416 项候选文件清单复制到全新目录，未复制 `managed_components` 或任何既有构建目录。使用上述 SDK、实板配置快照及 `SZPI_OPT_HOT_SOURCES=ON`，重新解析依赖、配置并构建，退出码为 0。锁文件在还原前后的 SHA-256 完全相同：

```text
90491caebeaefffdf0410623966bbbb5e78904a8ad0ca51bb4011a112faf38cb
```

这次验证表明当时的发布文件范围足以还原依赖并完成编译、链接，原开发目录中的托管下载缓存并非发布必需输入。此后补充的字体许可只改变文档。最后的模态触摸首帧修复已同步到独立副本，原工作区和独立副本的最终增量构建均以退出码 0 完成，锁文件保持一致。

最终归档的 factory App 大小为 6,460,512 bytes，SHA-256 为：

```text
085de5a14e1df48566a162318d39edbdb99a65e8c9265530908ac01c2d430be7
```

集成人员已完成写入与独立摘要校验。该次启动测得 Home 2.500 s、Ready 3.180 s；挂载前 DMA 内存 free 为 119,063 bytes、largest 为 102,400 bytes，观察窗口内未见 panic 或 WDT。该证据覆盖此次启动与写入一致性，交互和其他外设的分项结果见 [开发交接](../../HANDOFF.md)。

独立源码构建、Linux Actions 构建与实板验收分别留证；本轮结果不表示跨环境字节级可复现。首次源码导入提交与云端 CI 结果由集成人员在提交后补录。
