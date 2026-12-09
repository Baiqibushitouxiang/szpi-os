# 原始 MJPEG 视频播放原型

新增独立视频 App 与按需启动的解码 Service，播放 TF 卡中的原始 MJPEG 帧流。默认入口为 `/sdcard/videos/demo.mjpeg`；启动参数接受 `path=路径&fps=5到25`。本原型没有音轨、AVI/MP4 解复用或网络播放。目标解码使用现有锁定 `esp_jpeg` 依赖和 ESP32-S3 ROM 路径；依赖锁、板配置与分区表保持原样。

## 生命周期和呈现

Service 维护两个 RGB565 槽与独立 worker，槽依次进入 FREE、DECODING、READY、DISPLAY 状态。App 换源时使用两个独立图像描述符，刷新屏障结束后退缓存，再归还旧源图。暂停或退出删除轮询 timer，取消后只交回客户端引用，由仍在读文件或解码的 worker 释放最后引用；持有 DISPLAY 槽时 Service 阻止关闭。

EOF 轮询先采样终态，再尝试提取 READY 帧，保留同时抵达的末帧。只有已结束且本轮没有新帧时才停止 EOF 轮询；空文件和错误路径停止 timer 并保留可回收状态。该原型的源图复用约束绑定同步 LVGL 软件绘制，异步绘制配置由编译条件阻止进入。

## 固定生产来源

基点为 `312d2afa6f177211ea39b30ca065ad69e66a31c6`，九文件快照为 `4be9513c2b4612f33e712dd1f231e134cbf8c800f8cdf6eeacd5cbaa8930d79e`。计算方式为排序路径 UTF-8、NUL、文件 SHA-256 ASCII、LF。App、Service、parser 和三处注册/依赖入口与该冻结源逐字节相同，测试打包没有修改生产九文件。

源码清单随提交更新为完整 Git 路径集；主机输出和下载依赖保持在忽略的构建目录或显式传入的只读组件目录中。

## 可复现主机验证

入口与命令见[视频主机回归](../../../tools/tests/video_playback/README.md)，原始夹具摘要和两处包含路径等适配见[来源清单](../../../tools/tests/video_playback/source-provenance.json)。夹具直接使用当前生产代码、真实 Windows 线程、LVGL 与实际 JPEG 解码；素材由脚本生成，不依赖个人文件或机器路径。

2026-12-10 在 MSVC 19.51、CMake 3.30.2、Python 3、Pillow 12.3.0 环境，用打包后的入口实际完成：

| 范围 | 实际结果 | 核验内容 |
| --- | --- | --- |
| parser 与 JPEG 桥 | 32 项通过 | 分块完整像素、格式错误、上限、分配失败、取消；全部分配归零 |
| Service | 35 项通过 | 真实 worker、两个 DISPLAY 槽、取消/短读/错误、重复启动；live/files/active 归零 |
| App | 16 项通过 | 三种 EOF 交错、完整末帧像素、延迟 flush、空流、OOM、主题重建与退出 |
| 输入与组件 | 前后相同 | 九生产源、锁、板配置及锁定组件清单 6,605 个文件 |

这次 App 实跑完成 1,446 次延迟 flush 检查和 24 次源图交换，独立参考包含完整 24 帧。主机跟踪分配峰值为 389,624 B，不含线程栈、LVGL、stdio 与分配器元数据。该数字和主机耗时均不代表实板总内存或帧率。

主机 JPEG 使用 `esp_jpeg` 输入回调类型桥接副本与 source TJPGD；ESP32-S3 ROM 没有在主机执行。桥接文件与完整 diff 只生成在构建目录，原组件只读。主机包首次尝试在加载 MSVC 的命令行引号处退出，进入编译前即停止；修正为生成批处理入口后在新目录完整运行通过，保留两次原始记录。

## 目标构建与验收状态

旧本地唯一 `ninja -j 2` 尝试在 ESP-IDF 6.1 的 `esp_lcd_panel_rgb.c`、GCC RTL `ira` pass 出现内部段错误，未生成 App、ELF 或 map，失败现场保持原样。

[草稿 PR #7](https://github.com/Baiqibushitouxiang/szpi-os/pull/7) 使用既有 Linux ESP-IDF CI。初始 head `0eba1854ad8af93703c881510610a11b341131ec` 的 [push 运行](https://github.com/Baiqibushitouxiang/szpi-os/actions/runs/48355786908) 和 [PR 运行](https://github.com/Baiqibushitouxiang/szpi-os/actions/runs/48355801053) 均已通过完整编译、链接、固件合并及固件/调试产物上传。PR 运行实际构建的 testmerge 为 `b64beb430e0e11d1fad9d727ee069a23fc857d14`，与 head 分开记录。

最终交付使用追加测试/文档后的准确 head 及其对应 CI、构建元数据、合并镜像和 ELF/map；独立 reviewer 核对生产九文件与产物来源。视频实板、TF 卡和串口尚未验收，本 PR 保持草稿，由后续审查决定合并安排。
