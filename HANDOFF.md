# SZPI-OS 开发交接

交接日期：2026-12-06。以下是移交时的可验证基线。

后续状态（2026-12-06）：用户已恢复持续优化及实机验证，并要求整理发布到 GitHub、后续以 PR / review / rebase / merge 交付。当前新增工作为目录模块流式加载、提示浮层和可配置系统手势、小智应用可行性探索；尚未验收的源码不等同于下表日常固件。最新结果以[优化 SPEC](docs/03-design/05-optimization-spec.md)为准。

## 从哪里开始

- 本机工程根目录：`D:/Code/xiaozhi/szpi-os/szpi-esp32s3-1.0.0`。在新软件打开这个目录，不要打开旧的小智固件或后端。ZIP 解压后打开同名工程子目录。
- 先读 [AGENTS.md](AGENTS.md)、[优化 SPEC](docs/03-design/05-optimization-spec.md)、[模块分层](docs/02-architecture/01-layer-design.md) 和 [硬件规格](docs/01-requirements/01-hardware-spec.md)。旧工作区顶层的小智交接不是本工程的说明。
- 公开源码仓库：[Baiqibushitouxiang/szpi-os](https://github.com/Baiqibushitouxiang/szpi-os)。首次导入提交 [`a9b5cd0`](https://github.com/Baiqibushitouxiang/szpi-os/commit/a9b5cd0130bd5016a5b70663f60a6e884f6f83f8) 包含 417 项发布文件；本地清洁构建与集成启动验收通过。容器 Git 所有权修复 `de84458` 的推送和 PR 云端 CI 均通过，产物来源、临时合并 SHA 和校验值见 [云端构建记录](docs/04-release/02-dependency-baseline.md#linux-actions-构建与产物记录)。后续按 [分支与 PR 流程](docs/04-release/03-contribution-flow.md) 开发。设备备份、生成目录和凭据留在本机，ZIP 解压使用独立目录。

## 已验收的基线

| 项目 | 状态 |
| --- | --- |
| 目标板 | 立创·实战派 ESP32-S3 N16R8，实测传感器 GC0308；烧录 COM5，日志 COM4 / 115200。端口变化时重新核对 USB 设备和 MAC。 |
| 当前日常版 | [085de5a1 factory App](../../backups/szpi-gesture-085de5a1.bin)，6,460,512 字节，包含目录模块流式加载与可配置手势。[ELF 调试符号](../../backups/szpi-gesture-085de5a1.elf) · [独立摘要核验](../../backups/gesture-final-uart.flash.log) · [启动日志](../../backups/gesture-final-uart.log)。Home 2.500 s、Ready 3.180 s；实体手势手感与长期运行待测。 |
| 回退点 | [8078530f factory App](../../backups/szpi-daily-8078530f.bin)，6,455,856 字节。[ELF 调试符号](../../backups/szpi-daily-8078530f.elf) · [独立回读及启动](../../backups/cam-open-daily-uart.log)。更早的 `afd7092f` 备份仍保留。 |
| 相机重开 | 原流程约 0.96 秒，快档重开首帧 0.62–0.67 秒；开机首次不变。注入失败后 20 MHz 出画，下一次重新学习快档；快门参考、BMP、图库首开和重开逐像素一致。[真机日志](../../backups/cam-open-qual-uart.log)。 |
| 相机与音频 | 上一日常版同板两段 30 秒并行，送屏 25.01 FPS、帧间隔 P95 约 42 ms；仅验证 48 kHz 双声道本地静音 WAV 路径，未验证听感或同时拍照写卡。[真机日志](../../backups/cam-audio-qual-uart.log)。 |
| TF 卡应用 | 目录直装和外部目录登记，桌面最多显示 64 个，示例和十个应用包在 `examples/` 与 `packages/`。[应用规范](docs/03-design/07-application-packages.md)。 |
| 手机中继 | 板端只走 BLE，Android 代发指定域名 HTTPS GET，Lua 用 `net.phone_get()`。仅有主机测试和 APK 构建证据，尚未验收手机到实板的取数和重连。[联调说明](companion/android/README.md#真机验收) · [调试 APK](companion/android/app/build/outputs/apk/debug/app-debug.apk)。 |

`085de5a1` SHA-256：`085de5a14e1df48566a162318d39edbdb99a65e8c9265530908ac01c2d430be7`。

`8078530f` SHA-256：`8078530f9f5bcc3911b56763dd498e2473dfc9acf2a00625fedd0eae5465300d`。

`afd7092f` SHA-256：`afd7092f69ebc77f43c3222d64cbb826668049f627ad4f29e14d62b3a0dd62f4`。

上述镜像都是单独的 factory App，不是地址 `0x0` 的合并镜像。已装过本项目的同一块板上，先确认目标 MAC 和 `0x8000` 的分区表；仅更新 `0x10000` 的 factory App，在独立的 `verify-flash` 中确认摘要，再看 Home 与 Ready。不要使用全量擦除，不动 NVS、引导、分区表和用户文件。全新板不能只刷 factory App；不要把 `releases/` 的历史合并镜像当作这个交接版本。

## 构建与回归

- 在原 Windows 机器使用 `../../tools/idf6-env.ps1`，它对应 `C:/Espressif/frameworks/esp-idf-v6.1`。实际 SDK 标识为 `v6.1-dirty`，Git HEAD 为 `fff9895c82d744c7237be8847347bdd1b07c6643`，Xtensa GCC 15.2.0；只读审计确认主仓及 28 个递归子模块无源码或库内容修改，dirty 来自 mode 差异和未用示例/端口链接缺失。换机器需安装对应 SDK 和工具链，历史镜像是比特级回退依据，不承诺跨环境重建摘要相同。
- [实板构建配置快照](handoff/sdkconfig.board-8078530f) 来自 `build/sdkconfig-endurance1`，不是工程根目录旧的 `sdkconfig`。快照只作参考，构建时复制到新的生成配置，不要直接改快照。源码提交 `dependencies.lock` 固定依赖，`managed_components/` 由组件管理器还原、不纳入 Git；当前 11 个托管组件的 7,711 个校验条目与下载清单相符。升级单独做回归，清洁重建结果见 [依赖基线](docs/04-release/02-dependency-baseline.md)。
- 构建和实机操作遵循 [AGENTS.md](AGENTS.md) 的约定；下面命令供人在项目根目录执行。用新的构建目录，不复用旧 CMake 缓存。

```powershell
. ../../tools/idf6-env.ps1
New-Item -ItemType Directory -Path build -Force | Out-Null
if (!(Test-Path build/sdkconfig-handoff)) {
    Copy-Item handoff/sdkconfig.board-8078530f build/sdkconfig-handoff
}
$config = (Resolve-Path build/sdkconfig-handoff).Path
idf.py -B build/handoff -D IDF_TARGET=esp32s3 -D "SDKCONFIG=$config" -D SZPI_OPT_HOT_SOURCES=ON build
python tools/run_checks.py
```

- 相机首帧和像素诊断在独立构建目录启用 `SZPI_FOREGROUND_CHECK=ON` 与 `SZPI_CAM_OPEN_CHECK=ON`，会在 TF 卡 `DCIM` 新增一张照片。相机与音频对照另用 `SZPI_CAM_PRESENT_CHECK=ON`、`SZPI_CAM_24_CHECK=ON`、`SZPI_CAM_AUDIO_CHECK=ON`，不可混跑；日常构建全部关闭。
- 主机回归源代码在 `tools/tests/`，有各自的 `CMakeLists.txt`。按改动运行 `szapp`、`app_modules`、`system_gesture`、`home_capacity`、`lcd_flush`、`camera_preview`、`camera_capture_session` 或 `phone_relay`，再做整板回归；Android 构建命令见伴侣说明。2026-12-06 最终整合源码和清洁副本构建通过，依赖锁保持一致；Python 工具回归运行 74 项（1 项完整字体生成按默认门控跳过，其余通过），真实 LVGL 手势 5/5、桌面容量 7/7、静态自检 12/12 通过。实板已写入 `085de5a1` 并独立核验摘要与启动；主机及实体测试边界分别记录于优化 SPEC。

## 后续优先级

1. **显示与触摸**：用实际手势和光学观测分离触摸采样、LVGL 消费、SPI 完成与像素发光；维护当前窗口和缓冲对齐约束。没有公开接线引出的 TE，不把固定延时当作垂直同步。动态斜纹未验收消失，也没有测出面板实际 Hz。见 [显示测试方案](docs/03-design/06-display-options.md)。
2. **存储与 App**：100 个应用仅有主机容量、排序和异常用例。另测实卡延迟、真实热插拔及写入中掉卡；模拟事件通过不等于 FAT 恢复通过。测试使用独立目录，不覆盖用户文件。
3. **BLE 伴侣**：先完成关闭板端 Wi-Fi 时的真机配对、HTTP 200 非空正文、断开和恢复；完成后再评估吞吐和应用层能力。不要假设既有 Wi-Fi API 自动走中继。
4. **音视频资源**：补拍照写卡和 MP3 并行、快速退出重进及更长时间负载。比较帧间隔 P95、最大连续内部 DMA 块与任务退出，继续保留按需启停，不提前常驻预热。

每轮把基线与候选、测量口径、失败边界和回退镜像写入 [优化 SPEC](docs/03-design/05-optimization-spec.md)。本页指向工程外 `../../backups/` 的镜像与日志、调试 APK 均为原工作区证据，不随公开 Git 源码分发；公开记录保留摘要、测量结果与验收边界。历史移交 ZIP 含部分证据，完整历史仍在原工作区 `backups/`。小智 App 的实现路线与未验证项见 [可行性评估](docs/03-design/08-xiaozhi-app-feasibility.md)。
