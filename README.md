# 立创实战派 S3 · SZPI-OS 实用化项目

面向立创·实战派 ESP32-S3 开发板的桌面固件与 Lua 应用平台，基于 ESP-IDF v6.1、C、Lua 5.5 和 LVGL 9。项目聚焦现有板卡上的日常使用体验：触摸桌面、相机、音频、TF 卡文件管理，以及可安装的小型应用。

本项目基于 [Nie Mingzhao 的 SZPI-OS / szpi-esp32s3](https://github.com/niemingzhao/szpi-esp32s3) 继续适配与优化，保留上游版权、MIT 许可和来源。这里的项目定位是立创实战派 S3 的社区实践与改进。

接手已有实板工程请先读 [开发交接](HANDOFF.md)。了解源码范围、依赖还原和发布前检查，请读 [发布准备说明](docs/04-release/00-release-readiness.md)。当前开发源码与已上板的历史固件分别记录，发布验收以对应提交和 Release 说明为准。

## 可以做什么

- 触摸桌面与多页 App：脚本、应用中心、文件管理、音乐、录音机、相机、图库、阅读器，以及时钟、天气、计算器等工具。
- Lua 应用：运行普通脚本、带清单的 `.szapp` 包，或包含模块与资源的目录 App；内置示例帮助快速接入界面、音频、文件、网络、BLE 和硬件 IO。
- 本地多媒体：MP3 / WAV 播放、WAV 录音、GC0308 / GC2145 预览与 BMP 拍照。
- 网络与连接：Wi-Fi 配网、HTTP(S)、MQTT、WebSocket、局域网 Web 文件管理，以及 BLE 4.2 的扫描、广播和 GATT 功能。
- 板载外设：QMI8658 姿态传感器、亮度与音量设置、TF 卡和 SPIFFS 双存储；外扩 GPIO10 / GPIO11 可用于 GPIO、UART、PWM、CAN 和 ADC。

## 当前验收边界

| 能力 | 当前证据与边界 |
| --- | --- |
| 日常实板基线 | 当前归档 factory App SHA 前缀为 `085de5a1`，6,460,512 bytes；已完成写入、独立摘要及启动验证，分项边界见交接记录。 |
| GC0308 相机优化 | 历史实测快档重开首帧约 0.62–0.67 s；GC2145 的声明支持与 GC0308 的实测结果分别看待。 |
| 相机与本地音频并行 | 历史静音 WAV 负载下约 25 FPS；听感、真实音源和拍照并行仍需专项验收。 |
| 应用安装与目录 App | 源码、包示例和目录 App 示例齐备；加载路径的后续改动按提交复测。 |
| Android BLE 网络中继 | 已有协议、主机测试与 Android 工程构建记录，手机与实板端到端验收待完成。 |
| 小智语音助手 | 作为后续集成方向评估，当前固件功能以上述源码与验收记录为准。 |

## 硬件平台

| 部件 | 配置 |
| --- | --- |
| 主控 | ESP32-S3-WROOM-1-N16R8，双核 LX7，240 MHz，16 MB Flash，8 MB Octal PSRAM |
| 显示与触摸 | ST7789，320 × 240，SPI；FT6336 电容触摸 |
| 音频 | ES8311 DAC、ES7210 ADC、NS4150B 功放 |
| 摄像头 | GC0308 / GC2145，DVP 接口，按传感器 PID 识别 |
| 姿态与 IO 扩展 | QMI8658 六轴传感器、PCA9557PW |
| 存储 | TF 卡 FAT32、内置 Flash SPIFFS |
| 外扩 | GH1.25 5P，GPIO10 / GPIO11 |

触摸、IMU、IO 扩展与摄像头 SCCB 共享 I2C0。其他 ESP32-S3 板卡需要先核对引脚、电源时序、Flash、PSRAM 与分区，适配信息见 [硬件规格](docs/01-requirements/01-hardware-spec.md)。

## 试用 Lua 应用

先阅读 [应用包与目录应用规范](docs/03-design/07-application-packages.md)。固件中提供应用中心和脚本管理入口，离开前台脚本时会停止其运行。

- [packages](packages/)：记账分摊、单词卡、数独式逻辑游戏、习惯打卡等 `.szapp` 示例包。
- [media-shelf 目录 App](examples/directory-apps/media-shelf/)：演示 Lua 模块、本地图片、短 WAV 音频和手机中继调用；其中的小型媒体资源属于示例源码包的一部分。
- [Lua API 参考](main/framework/assets/scripts/api-reference.txt)：界面、定时器、事件、IO、文件、音频、网络、MQTT、WebSocket、BLE、相机、姿态与工具接口。
- [Android 配套说明](companion/android/README.md)：前台 BLE HTTPS GET 中继的运行方式、域名限制和待验收项。

目录 App 使用独立的模块、只读资源与数据路径；按应用规范准备目录后，通过应用中心安装。普通 Lua 脚本可由脚本管理扫描 TF 卡和内置存储后运行。固件补装示例时保留卡上已有的同名文件。

## 构建源码

推荐先在新的源码副本中完成无硬件构建。需要 ESP-IDF v6.1 系列、CMake 3.22 或更新版本及其配套工具链；工具自检需要 Python 3，字体与图标相关工具还需 Pillow。

在已激活的 ESP-IDF 环境中进入项目根目录：

```powershell
idf.py --version
New-Item -ItemType Directory -Force build/local | Out-Null
Copy-Item handoff/sdkconfig.board-8078530f build/local/sdkconfig
idf.py -B build/local -D SDKCONFIG="$PWD/build/local/sdkconfig" -D SZPI_OPT_HOT_SOURCES=ON reconfigure
idf.py -B build/local -D SDKCONFIG="$PWD/build/local/sdkconfig" -D SZPI_OPT_HOT_SOURCES=ON build
```

默认配置来自 [sdkconfig.defaults](sdkconfig.defaults)，依赖版本由 [dependencies.lock](dependencies.lock) 固定，组件管理器会根据 [组件清单](main/idf_component.yml) 还原托管组件。新增或删除源文件后先执行相同构建目录的 `reconfigure`。

当前实板基线采用 `v6.1-dirty` SDK 与 GCC 15.2.0。SDK 原始内容审计未发现功能补丁；全新源码副本已在排除托管组件和构建缓存后还原依赖并完成构建，最后交互修复也已同步重建，锁文件保持一致。具体证据与复现边界见 [依赖与构建基线](docs/04-release/02-dependency-baseline.md)。已有实板配置快照位于 [handoff](handoff/)；根目录的本地生成配置不作为发布默认值。

固件采用自定义单 factory 应用分区。factory App 与 bootloader + 分区表 + App 的合并镜像具有不同烧录地址；使用前按对应 Release 的文件名、分区和 SHA-256 核对。源码准备阶段只运行无硬件检查。

## 自检与贡献

在项目根目录运行：

```powershell
python tools/run_checks.py
python -m unittest discover -s tools/tests
```

这两项覆盖静态规则与工具测试。固件、主机 C 测试和实板行为各自记录结果，工具测试通过不等于硬件验收通过。可选容器用法见 [Docker 与开发容器](docker/README.md)。

后续优化采用主题分支 → PR → 独立 review → rebase → 复测 → merge。每个 PR 说明具体变化、测试条件、结果和已知边界；更新基线后重新检查最终提交。操作规则见 [PR、review 与合并流程](docs/04-release/03-contribution-flow.md)。

## 工程结构

```text
main/
  drivers/        芯片驱动与工程内兼容层
  peripherals/    板载外设抽象
  services/       存储、音频、网络、BLE、相机等服务
  framework/      桌面、窗口、输入、主题与 Lua 运行时
  apps/           内置应用与应用注册
packages/         可安装的文本应用包
examples/         目录 App 与必要的小型示例资源
companion/android/ Android BLE 中继源码
tools/            静态自检、主机测试和资源生成工具
handoff/          复现用的实板配置快照
docs/             需求、架构、设计与发布说明
```

调用方向为 Apps → Framework → Services → Peripherals → Drivers → ESP-IDF。App 通过服务访问硬件，跨模块事件使用事件总线；非 LVGL 任务修改界面时须遵守框架的锁约定。

## 文档与来源

- [需求与产品定位](docs/01-requirements/02-prd.md)、[架构总览](docs/02-architecture/00-overview.md)、[分层约定](docs/02-architecture/01-layer-design.md)。
- [应用框架](docs/03-design/03-app-framework.md)、[应用包规范](docs/03-design/07-application-packages.md)、[显示方案](docs/03-design/06-display-options.md)。
- [发布源码清单](docs/04-release/01-source-manifest.md)、[依赖基线](docs/04-release/02-dependency-baseline.md)、[协作流程](docs/04-release/03-contribution-flow.md)。
- [上游 SZPI-OS](https://github.com/niemingzhao/szpi-esp32s3)，MIT License，Copyright (c) 2026 Nie Mingzhao。完整许可见 [LICENSE](LICENSE)，第三方依赖保留各自许可。
- Noto Sans SC 字体和转换后的字体资源采用 [SIL Open Font License 1.1](docs/04-release/licenses/NotoSansSC-OFL.txt)，保留 Adobe 的原始版权声明。
