# 原始 MJPEG 视频播放原型

新增独立视频 App 与按需启动的解码 Service，播放 TF 卡中的原始 MJPEG 帧流。目标入口为 `/sdcard/videos/demo.mjpeg`；本原型没有音轨、AVI/MP4 解复用或网络播放。目标解码使用现有锁定依赖的 ESP JPEG 与 ESP32-S3 ROM 路径，未改变依赖锁、板配置或分区表。

Service 维护两个 RGB565 槽与独立 worker，App 通过所有权转换呈现帧；刷新屏障之后退缓存并归还旧源图。EOF 轮询先取得终态，再尝试提取 READY 帧，保留同时抵达的末帧。空流、取消、错误与页面退出均有资源释放路径。该原型要求同步 LVGL 软件绘制配置。

生产来源为基点 `312d2afa6f177211ea39b30ca065ad69e66a31c6` 上的九文件快照 `4be9513c2b4612f33e712dd1f231e134cbf8c800f8cdf6eeacd5cbaa8930d79e`。快照计算方式为排序路径 UTF-8、NUL、文件 SHA-256 ASCII、LF；完整生产文件与冻结源逐字节一致。

冻结主机证据为 App 16 项、Service/parser 35 项通过，含真实 Windows 线程、LVGL、JPEG 主机 ABI 桥、EOF 时序、空流、取消和延迟 flush。主机使用适配器与软件 JPEG，尚无视频实板证据。可复现夹具正在同一草稿 PR 后续提交中整理。

本地唯一 `ninja -j 2` 目标尝试在 ESP-IDF 6.1 的 `esp_lcd_panel_rgb.c`、GCC RTL `ira` pass 出现内部段错误，未生成 App、ELF 或 map。该失败与现场记录保留；此草稿由现有 Linux ESP-IDF CI 验证全量目标构建，通过之前保持草稿状态。
