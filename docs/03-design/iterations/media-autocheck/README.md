# Ready 后媒体诊断

这是临时诊断分支的目标构建说明。[诊断源码](../../../../tools/media_autocheck.c)由[默认关闭的 CMake 选项](../../../../CMakeLists.txt)控制，[主组件入口](../../../../main/CMakeLists.txt)仅在开启时加入源码及宏，[启动入口](../../../../main/main.c)在 Ready 后执行一次。日常选项默认 `OFF`；本分支的 [CI](../../../../.github/workflows/ci.yml)在 reconfigure 和 build 两步显式传入 `-D SZPI_MEDIA_AUTOCHECK=ON`，用于证明诊断代码实际编译和链接。

本候选基于 `0eba1854ad8af93703c881510610a11b341131ec`。独立静态审查绑定的四个输入为顶层 CMake、主组件 CMake、启动入口及诊断源码，集合 SHA-256 为 `6543d04dba6ff7d5de7968a98f75c866c5afa4d3f2e5bd9df3fed3cb881cfb43`；诊断源码 SHA-256 为 `07b7b04ad1819c9138f6be285f79b598432b3ba36ce47db3e9c1ddf15d3dc7dd`。视频 9 个生产文件集合保持 `4be9513c2b4612f33e712dd1f231e134cbf8c800f8cdf6eeacd5cbaa8930d79e`。本分支只用于独立诊断构建，合入日常构建前需另行审查。

| 项目 | 默认 OFF | 本分支 CI 显式 ON |
| --- | --- | --- |
| 诊断源码与 Ready 调用 | 排除 | 纳入主组件并链接 |
| 新增长驻任务 | 无 | 无，由现有主任务执行一次 |
| 其他大诊断 | 维持各自开关 | 与媒体诊断互斥 |
| App / Service 生产实现 | 原实现 | 相同实现 |

执行内容：

1. 只读取当前联网状态，已连接时打印 IP；不读取保存凭据，不扫描、配网、重连或启动网络服务。初始须为真实 Home 活动屏、音频 IDLE，且两个媒体 worker 已退出，忙时记 SKIP。
2. 运行两轮 16 kHz / 16 位 / 双声道 PCM，每轮 256 B 静音，核 start / write / stop、IDLE 及关闭后写失败。静音通路检查不构成扬声器听感证据。
3. 依次预检诊断源码中的三个 TF 卡目标路径，缺失逐项 SKIP。另仅在三个固定目录非递归枚举，每目录最多 128 项，总计最多补选三个已有 WAV / MP3。诊断不复制媒体、不修改卡上文件或 NVS，不设置音量和静音。
4. 每项音频先回 Home，再通过公开 `fw_app_mgr_launch_with_args("Music", "path=...")` 启动真实 App。有限观察前台 UI、STARTED / ERROR / FINISHED、状态和耗时，再回 Home 核真实暂停清理、IDLE 与 worker 退出；额外 STARTED 按自动切歌或并发异常记录，不修改 Music 私有 timer 或状态。
5. 视频优先尝试已有 demo MJPEG，否则只在指定目录和 TF 卡根目录最多选一个已有文件。通过公开 Video App 参数启动，只在 LVGL 锁内取样实际播放器图像的描述符元数据；其层级为 root → body → flex-grow=1 图像。至少两次不同源观察且无错误、回 Home 清理成功，才记录动态显示路径 PASS；只有单静帧时记录证据并将动态判据记为 SKIP。未找到文件时同样为 SKIP。

观察窗为 5 s、清理轮询为 2 s；UI 锁竞争时在有限窗口内继续采样。所有轮询等待均在 LVGL 锁外。事件回调仅访问静态原子数据，退出退订后仍可承接已被 dispatcher 取走的回调快照。5 s / 2 s 只约束诊断自身轮询，现有 App manager 的同步曲库扫描、Service 内部锁等待和 TF 卡 I/O 的整次耗时尚未实测；主任务 8,192 B 栈的水位也待实板测量。

PASS 仅表示观察窗内的软件通路判据。事件没有会话 ID，FINISHED 可与 ERROR 同时发生，事件到达时间也不构成队列屏障；这些信息不证明完整文件消费、扬声器听感、触摸或面板光学输出。`source_exchanges` 是两槽源描述符的观察交换数，不等于解码总帧或面板 FPS。正常开机原有的 NVS 初始化和内置样例恢复仍按原实现执行，新增 Ready 诊断的只读约束不等同于整个启动零写入。

CI 沿用现有 Linux IDF v6.1 工作流、只读权限和 artifact 上传。显式 ON 的固件包额外保存原始 App、bootloader、分区二进制、实际 flash 参数、编译命令、CMake 缓存及生成配置；调试包保存同一提交的 ELF 与 map。核验应将该次提交、宏 ON、两个主组件编译单元、诊断符号、日志字符串、镜像参数和 SHA-256 绑定，再按实际分区偏移从 merged 镜像截取 factory App，与原始 App 比较。云构建仅证明编译、链接和产物来源；设备执行由后续实板任务单独记录。

源码清单见[发布清单](../../../04-release/01-source-manifest.md)。本分支不嵌入用户歌曲、私人文件、凭据、NVS 或设备备份；真实 TF 卡缺文件时继续如实记录 SKIP。
