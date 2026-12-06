# 依赖与构建基线

目标是让独立源码副本获得可审查、可解释的构建输入。源码依赖由 [main/idf_component.yml](../../main/idf_component.yml) 声明，实际解析结果由 [dependencies.lock](../../dependencies.lock) 固定。锁文件由 ESP-IDF 组件管理器维护，不手工改写其版本或哈希。

## 已记录的实板环境

[开发交接](../../HANDOFF.md) 记录的环境是 ESP-IDF `v6.1-dirty`，commit `fff9895c82d744c7237be8847347bdd1b07c6643`，GCC 15.2.0。配置快照为 [sdkconfig.board-8078530f](../../handoff/sdkconfig.board-8078530f)，根目录的旧生成配置与该实板配置分别保留。

2026-12-06 对 SDK 主仓库及 28 个递归子模块逐仓进行只读审计，共 29 个仓库的 HEAD 均匹配各自锁定值，审计期间状态稳定。对 Git 报告的差异读取 HEAD blob，并与工作树原始字节和 Git blob hash 比较，结果为：

- 786 个路径只有文件 mode 差异，原始内容与 HEAD 完全相同。
- 16 个缺失路径均为符号链接：主仓库 `idf_as_lib` 示例 15 个，NimBLE 的 RIOT 端口 1 个，本工程构建未使用这些路径。
- 其他实际内容修改、暂存修改、未跟踪路径及 `assume-unchanged` / `skip-worktree` 遮蔽路径均为 0。

因此，历史 `dirty` 标记不表示本工程依赖了未归档的 SDK 功能补丁。原始每文件审计证据保存在维护者本机备份中。核验不以 `--ignore-space-at-eol` 的摘要代替逐字节比较，也不覆盖 SDK 忽略文件对全部外部环境的影响。

[官方 v6.1 签名标签](https://api.github.com/repos/espressif/esp-idf/git/tags/4dc1c65503e98e9a6b4c3c5646237280ba79829b) 指向相同 commit。随后 Linux Actions 已实际拉取 `espressif/idf:v6.1` 并完成构建，容器 digest 及产物记录见本文末节。SDK 标签、容器与工具链分别留证，不据版本名称推断固件字节相同。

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

独立源码构建、Linux Actions 构建与实板验收分别留证；本轮结果不表示跨环境字节级可复现。

## Linux Actions 构建与产物记录

2026-12-06 首次公开导入提交为 [`a9b5cd0130bd5016a5b70663f60a6e884f6f83f8`](https://github.com/Baiqibushitouxiang/szpi-os/commit/a9b5cd0130bd5016a5b70663f60a6e884f6f83f8)。[首次 CI](https://github.com/Baiqibushitouxiang/szpi-os/actions/runs/47638887467) 已拉取容器并完成依赖配置，但容器内 Git 在锁文件检查时报告 `detected dubious ownership`。修复提交 [`de84458467fa8039bf7c3e57e6be07f54352163a`](https://github.com/Baiqibushitouxiang/szpi-os/commit/de84458467fa8039bf7c3e57e6be07f54352163a) 在 CI 和人工 Release 的容器步骤中，将精确的 `GITHUB_WORKSPACE` 加入 Git 全局 `safe.directory`，保留锁文件差异检查与只读权限。

| 运行 | 分支 head | 实际检出及元数据 commit | 结果 |
| --- | --- | --- | --- |
| [push 47639271774](https://github.com/Baiqibushitouxiang/szpi-os/actions/runs/47639271774) | `de84458467fa8039bf7c3e57e6be07f54352163a` | `de84458467fa8039bf7c3e57e6be07f54352163a` | 成功 |
| [PR 47639307444](https://github.com/Baiqibushitouxiang/szpi-os/actions/runs/47639307444) | `de84458467fa8039bf7c3e57e6be07f54352163a` | `f7343e3088ce89545431cccbc91d908aca530f0d` | 成功 |

PR 检查使用 GitHub 生成的临时合并提交；它与主题分支 head 分别记录。以上 commit 来自各自下载的固件 artifact 中的 `build-meta.txt`，产物名称也使用该次实际 `github.sha`。后续文档变更的最终 head 检查以 [PR #1](https://github.com/Baiqibushitouxiang/szpi-os/pull/1) 的 checks 为准，不将历史运行移记为新提交的结果。

推送运行日志确认容器 `espressif/idf:v6.1` 拉取 digest 为 `sha256:81893c71bb5e570088901f21def8684c25cd2a9020281bd01b843a7655edb18c`，ESP-IDF 为 `v6.1`，C / C++ 编译器为 GNU 15.2.0，目标为 `esp32s3`。Python 工具回归运行 74 项，1 项完整字体生成按门控跳过，其余通过；静态自检 12 项通过，完整编译、合并镜像与两个 artifact 上传步骤均成功。真实 LVGL 手势、桌面 C 主机测试及实板启动的证据来自前述本机验证，未在这两次 Actions 中重跑。

两份构建元数据均记录 `handoff/sdkconfig.board-8078530f`、`SZPI_OPT_HOT_SOURCES: ON`，依赖锁 SHA-256 为 `90491caebeaefffdf0410623966bbbb5e78904a8ad0ca51bb4011a112faf38cb`，配置快照 SHA-256 为 `899af4e7f62cd9fe51c341c8456a59ab01e1bcdaa5e1abc7fbed03ba9a54a6fb`。

已分别下载并执行 `sha256sum --check SHA256SUMS.txt`，两份合并镜像均通过，大小均为 6,526,048 bytes：

| 固件 artifact | 镜像 SHA-256 |
| --- | --- |
| [push：15983895573](https://github.com/Baiqibushitouxiang/szpi-os/actions/runs/47639271774/artifacts/15983895573)，名称后缀 `de84458467fa8039bf7c3e57e6be07f54352163a` | `16b03b69fc50c850c615436b80aeb3fb5da73c005c28787ac265a415e0fb1d23` |
| [PR：15983901348](https://github.com/Baiqibushitouxiang/szpi-os/actions/runs/47639307444/artifacts/15983901348)，名称后缀 `f7343e3088ce89545431cccbc91d908aca530f0d` | `0df68a32867ccb83d912cbf102bf17578cb80de91698f54a51218ee319e17a37` |

每份固件 artifact 包含 `szpi-esp32s3.bin`、`build-meta.txt` 和 `SHA256SUMS.txt`。同次运行另有名称为 `szpi-os-debug-<实际检出 SHA>` 的 ELF / map artifact。Actions 产物有保留期限；正式 Release 需按人工流程从已合入的标签重新构建并独立留证。

上述云端文件是包含 bootloader、分区表和 App 的合并镜像，元数据偏移为 `0x0`；尚未刷入实板。已验证启动的 `085de5a1` 是前述 6,460,512 bytes 的独立 factory App，偏移为 `0x10000`。云端编译与摘要校验不替代实板验收，也不改变现有日常版与回退点。
