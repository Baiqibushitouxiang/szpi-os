# 小智 App 可行性评估

日期：2026-12-06。状态：源码探索与方案设计；本次未实现、构建、联机或操作板，未读现有凭据，仅写本文档。

## 1. 结论

当前底座适合做小智 App，建议首版采用**原生前台 App + Services 层语音会话 + Wi-Fi/WSS + 按键对讲**。UI、导航、Wi-Fi、HTTPS、NVS、PCM 播放和板驱动可复用；实时 PCM 采集、Opus、语音 WS 和有界退出是主要缺口。Lua 目录 App 适合在语音 Service 稳定后承载 UI/控制，当前接口不足以独立完成实时语音。

完整唤醒/VAD/AEC 有同板旧实现可参考，但需双工 I2S、已核验的 M/R 通道、模型与资源实测。BLE 手机转网需新增持续双向流协议，现有 HTTPS GET relay 不承担语音。默认离开 App 停麦、停播放、断会话；后台常驻唤醒属于后续系统能力。

## 2. 基线与证据口径

- 当前工程 `D:/Code/xiaozhi/szpi-os/szpi-esp32s3-1.0.0`；旧参考 `D:/Code/xiaozhi/xiaozhi-esp32-main`。以当前源码解释当前能力，不将旧实现写成本板验收结果。
- **旧小智是外部参考，不随 SZPI-OS 发布包分发。** 下文指向 `../../../../xiaozhi-esp32-main/...` 的链接仅供当前工作区跳转；离开该目录布局后，按链接内的 `main/...` 路径在外部旧工程中查阅。来源是本地旧工程快照，复核日期 2026-12-06；本次未核验其固定 Git 提交号，不将组件版本当作仓库版本。已确认的组件版本列于第 4 节。
- [交接](<../../HANDOFF.md>)记录 N16R8、GC0308、日常独立 factory App `8078530f` 大小 6,455,856 B，回滚 `afd7092f` 为 6,455,600 B；音视频基线主要为 48 kHz 双声道静音 WAV，未验收小智/AEC。后续采用交接板级配置快照与隔离构建，不复用共享 build 或过期根 sdkconfig。
- [当前依赖](<../../main/idf_component.yml#L4>)要求 IDF >= 6.1.0，使用 LVGL 9.6、Lua 5.5、Helix MP3、cJSON、ESP WebSocket/MQTT；交接环境 IDF v6.1-dirty。[分区表](<../../partitions.csv#L3>)为 NVS 24 KiB、phy 4 KiB、factory 8 MiB、SPIFFS 7 MiB，无 OTA 槽和现成 model 分区。factory 名义余额 1,932,752 B，约 1.84 MiB，非新组件可用体积保证。
- [应用包规范](<../../docs/03-design/07-application-packages.md>)的 szapp v1/目录 App 仍为 Lua 入口，无任意原生二进制装载。[分层规范](<../../docs/02-architecture/01-layer-design.md>)要求 Apps → Framework → Services → Peripherals → Drivers；实时音频与组件所有权放 Services 以下，App 不越层操作 I2S/codec。

## 3. 复用表与缺口

| 能力 | 当前证据 | 复用 / 待补 |
|---|---|---|
| App/UI/导航 | [描述符](<../../main/framework/include/fw_app_mgr.h#L30>)含 create/start/pause/resume/destroy/back、release_on_pause | 复用 UI、返回/Home；worker 执行重活，回调幂等 |
| Wi-Fi/HTTPS | [网络 Service](<../../main/services/include/svc_net.h#L49>)已有状态、HTTP、TLS 根证书 | 复用配网；激活补完整响应、每请求 status、容量及取消 |
| PCM 播放 | [公开接口](<../../main/services/include/svc_audio.h#L124>)支持 16 bit、1/2 声道外部流；[实现](<../../main/services/src/svc_audio.c#L1074>)与录音/其他流互斥 | 解码后可复用；物理 stereo TX 须将 mono 明确复制或由 Service 转换 |
| 实时采集 | [录音实现](<../../main/services/src/svc_audio.c#L709>)16 kHz、16 bit、双声道，经 64 KiB 环写 WAV；[API](<../../main/services/include/svc_audio.h#L80>)以文件名为入口 | 底层 read 可用；缺实时 PCM 会话/read/回调、通道选择、cancel/join；录完文件再传不是实时对讲 |
| I2S/codec | [分配](<../../main/peripherals/src/periph_audio.c#L114>)只有一个 TX 或 RX；[检查](<../../main/peripherals/src/periph_audio.c#L152>)禁止活动会话中切向 | PTT 可先关 RX 再开 TX；AEC 需双工改造。历史全双工描述不代表当前代码 |
| WebSocket | [接收](<../../main/services/src/svc_ws.c#L46>)仅完整单段文本，binary/continuation/分段事件丢弃；[配置](<../../main/services/src/svc_ws.c#L71>)无 headers；仅发文本 | 组件可复用；wrapper 补 headers、binary、重组、状态/错误、cancel 和 owner |
| Opus/重采样 | [当前清单](<../../main/idf_component.yml>)只有 Helix MP3；旧 [依赖](<../../../../xiaozhi-esp32-main/main/idf_component.yml#L29>)含 ESP codec/effects | 按需引 C API 与有界缓冲；Helix 不是 Opus |
| AFE/唤醒/AEC | 当前未列 ESP-SR；旧 [AFE](<../../../../xiaozhi-esp32-main/main/audio/engines/afe_audio_engine.cc#L132>)用 M/MR 共享引擎 | 先证参考与同步，再引模型/算法 |
| 设置/身份 | [NVS](<../../main/services/include/svc_settings.h#L36>)有 string/blob；[sysinfo](<../../main/services/include/svc_sysinfo.h#L25>)有 STA MAC | 独立小智 namespace、稳定 Client UUID；广播名不是激活身份 |
| MQTT | [接口](<../../main/services/include/svc_mqtt.h#L9>)为小文本，主题约 79 B、payload 255 B，分段丢弃 | 小智另需完整参数和控制协议、AES-CTR UDP，不是换 topic |
| Lua | [队列](<../../main/framework/src/fw_script.c#L1402>)6 条、body 192 B、超限截断；[WS](<../../main/framework/src/fw_script.c#L1607>)仍文本；[录音](<../../main/framework/src/fw_script.c#L3164>)仍 WAV | 后续仅暴露 voice start/listen/stop/state，避免脚本逐帧搬 PCM/Opus |
| 手机 relay | [API](<../../main/services/include/svc_phone_relay.h>)仅同步 GET；[Android](<../../companion/android/README.md#L35>)20 B BLE 帧、17 B 数据、body 2,048 B 上限 | 复用配对/GATT 分发/清理经验；新增 voice stream，非透明 IP/WSS |

[硬件规格](<../../docs/01-requirements/01-hardware-spec.md#L44>)为 I2S0：MCLK38/BCLK14/WS13/DOUT45/DIN12；ES7210 四 ADC，板接两 MIC + ES8311 回采参考，PA 为 PCA9557 BIT1。当前 RX 两 slot 的实际身份尚需板测。旧 [BoxAudioCodec](<../../../../xiaozhi-esp32-main/main/audio/codecs/box_audio_codec.cc#L199>)注明 TDM 顺序 `(MIC1, MIC3, MIC2, MIC4)`，增益按物理 MIC 编号；旧 [同板配置](<../../../../xiaozhi-esp32-main/main/boards/lckfb/szpi-esp32s3/lichuang_dev_board.cc#L42>)用物理 MIC1 话筒 28 dB、MIC3 参考 0 dB。因此当前 slot0/1 不直接称“两只 MIC”，也不据此断言“没有参考”；需敲击/覆盖话筒、播放已知信号、逐通道录样确认映射与串扰。

[ES7210](<../../main/drivers/src/drv_es7210.c#L68>)当前仅列 16/44.1/48 kHz；[ES8311](<../../main/drivers/src/drv_es8311.c#L70>)包含 24 kHz。PTT 可 16 kHz 采集→关 RX→按 server hello 24 kHz 播放，不必让 ADC 跑 24 kHz。完整双工选择共同支持速率，或先补 ADC 时钟配置并测。

## 4. 旧小智协议与依赖

旧 [WS](<../../../../xiaozhi-esp32-main/main/protocols/websocket_protocol.cc#L80>)取 url/token/version，头含可选 Authorization（无 scheme 时补 Bearer）、Protocol-Version、Device-Id（STA MAC）、Client-Id（稳定 UUID）。hello 声明 websocket、opus、16 kHz、mono、60 ms，旧等待 server hello 上限 10 s。服务器返回 session_id/rate/duration；不支持的协商参数报错清理。

[包头结构](<../../../../xiaozhi-esp32-main/main/protocols/protocol.h#L19>)与 [发送](<../../../../xiaozhi-esp32-main/main/protocols/websocket_protocol.cc#L24>)：v1 原始 Opus；v2 16 B 头（version/type/reserved/timestamp/payload_size）；v3 4 B 头（type/reserved/u16 payload_size），多字节为网络字节序。首版固定一种经服务端验证的版本。wrapper 同时处理组件分段和 WS continuation，限制帧/消息/缓存，验证最短包头、版本、类型、声明长度，支持二进制零字节；不照搬旧接收中直接转换包头的路径。

还需 [listen/abort](<../../../../xiaozhi-esp32-main/main/protocols/protocol.cc#L66>) 和 [tts/stt](<../../../../xiaozhi-esp32-main/main/application.cc#L619>)：listen start mode=manual、listen stop、abort、tts start/stop/sentence_start、stt text。文字到达与音频播完分开。MCP/glyph/server AEC/远程 reboot 仅具备并验收后声明，不复制 feature 位。

| 依赖 | 旧参考版本 / 用途 | 迁移要求 |
|---|---|---|
| esp_audio_codec | ~2.5.0；[旧音频头](<../../../../xiaozhi-esp32-main/main/audio/audio_service.h#L15>)用 esp_audio_enc/esp_opus_enc/esp_opus_dec C API | 可封装进纯 C Service，核对 codec 配置、IDF 6.1 解析与裁剪 |
| esp_audio_effects | ~1.3.0；esp_ae_rate_cvt | 输入非 16 kHz 或双工率与下行不同才用；单工 16 kHz 输入/24 kHz 输出可先直接适配 |
| esp-sr | ==2.4.7；AFE/WakeNet/可选 MultiNet | 模型与组件代码分开核算，后续阶段再引 |
| esp_codec_dev | ~1.6.2；旧同板 codec 抽象 | 保留当前 Driver 时非必选；统一 I2C/codec owner，避免两套初始化 |

这些版本未在当前配置解析/构建，不是已验证兼容矩阵。旧 LVGL 9.5 与当前 9.6 不同，不整份合并 manifest/C++ Board/Application。旧 [Opus](<../../../../xiaozhi-esp32-main/main/audio/audio_service.h#L40>)为 16 kHz/mono/16 bit/60 ms、complexity 0、VBR/DTX、FEC 关；可作低负载起点，最终按兼容/听感选码率帧长。旧 [task](<../../../../xiaozhi-esp32-main/main/audio/audio_service.cc#L125>)Opus 栈 24 KiB、AFE 输入 6 KiB，说明有真实栈成本，不是原样照搬的配置。

旧 [MQTT](<../../../../xiaozhi-esp32-main/main/protocols/mqtt_protocol.cc#L80>)需要 endpoint/client_id/username/password/topic/keepalive；hello 申请 UDP，[音频](<../../../../xiaozhi-esp32-main/main/protocols/mqtt_protocol.cc#L204>)16 B 头/nonce 含长度/timestamp/sequence，AES-CTR 加密 Opus；[server hello](<../../../../xiaozhi-esp32-main/main/protocols/mqtt_protocol.cc#L438>)给 server/port、16 B key/nonce。首版选 WSS，只有 MQTT 配置时提示未支持并结束；后续另补完整 MQTT 参数、UDP、序列/重放与密钥生命周期。

## 5. 原生按键对讲 MVP

建议结构：App 负责 UI/输入/文本/配置/生命周期，Framework 导航；语音会话 Service 负责状态机、generation、协议、队列、取消；下接实时采集 Service、Opus/可选重采样、PCM 播放 Service、增强 WS/HTTPS。采集至少 open/read-or-callback/cancel/close，给实际样本数和结束原因；WS 至少 headers/options、text/binary、完整消息/状态/错误、限时发送和取消。均绑定 owner/session，仲裁和切向位于下层。以上为提案，非现有 API。

MVP 不依赖 TF 卡/录文件，不带摄像头/MCP/持续唤醒；复用音量。PTT 首选屏幕大按钮或后续专用键，保留 BOOT 返回/双击 Home/长按电源。

1. 前台读取配置，worker 建 WSS/hello，成功显示就绪；未就绪禁录音。建议 hello 10 s 超时，前台才退避重试。
2. 按下申请音频 owner，旧 TX cancel/关闭后发 listen start manual；开 16 kHz RX，按实测映射选 M，提 mono，每 960 samples/60 ms 编码后发 binary。建议最长按住 30 s，防释放丢失。
3. 松开停采集并等本 generation 采集/编码收尾，末帧按 codec 约定补齐，最后音频入发送顺序后才 listen stop。确认 RX 释放才切 TX，不用固定延时假定已关闭。
4. 下行 Opus 入有界 jitter，按协商 rate/duration 解码播放；24 kHz/60 ms 是 mono 1,440 samples/2,880 B，物理 stereo 5,760 B。stt/tts sentence_start 更新文本；tts stop + 队列空 + DMA 播完才回就绪。
5. 播放中再次按住先 abort，递增 generation/丢旧队列/立即 cancel（不 drain 旧尾音），TX 关后再采集。边播边听留给 AEC。

网络回调只校验/复制/入队，不编解码、造 UI 或 disconnect/join。等待有界且不占 LVGL 锁；超龄/满队列计数并终止本轮，不积旧语音。所有回调/队列项带 generation。上行 2–4 帧、下行 4–8 帧可作起点；若网络帧先限 2 KiB，这是服务契约限制、不是 Opus 普适上限，需协商并对超限报错。PCM/编码/重组尽量 PSRAM，总线 [64 B 上限](<../../main/services/include/svc_event_bus.h#L83>)仅传状态/句柄。

## 6. 激活与配置

旧 [Ota::CheckVersion](<../../../../xiaozhi-esp32-main/main/ota.cc#L56>)将配置/激活和升级放一起，App 仅迁前者：配置 URL 取设置/默认，有 system info JSON 则 POST、无则 GET；头含 Activation-Version、Device-Id、Client-Id、User-Agent、Accept-Language、Content-Type，有有效序列号才加 Serial-Number。响应 activation 含 message/code/challenge/timeout_ms，也可能有 websocket/mqtt/server_time/firmware/assets；忽略不支持的升级/资产/重启字段。

[Activate](<../../../../xiaozhi-esp32-main/main/ota.cc#L504>)向 URL 追加 activate 后 POST，200 成功、202 等待/超时分支，UI 显激活码，worker 有界轮询/cancel。[序列号](<../../../../xiaozhi-esp32-main/main/ota.cc#L29>)仅认有效文本 eFuse USER_DATA；[payload](<../../../../xiaozhi-esp32-main/main/ota.cc#L467>)有序列号时 HMAC-SHA256 challenge，普通 v1 可为 `{}`。当前板对应序列号/key 待正式接入核实，本次未读写 eFuse，不伪造或推断已烧 key。

先支持“手工 WSS URL/token/version”联调及“配置端点/激活状态机”正式模式。独立如 xz_cfg 的 NVS namespace 存 schema/version、URL/token、稳定 Client UUID、transport；Device-Id 取 sysinfo 同一 STA MAC，UUID 首次生成持久化。完整校验后原子替换，失败保留旧值，解绑只清本 App。日志/页面掩码 token，不记 Authorization/密码/HMAC/完整激活 payload。NVS 本身不代表加密，实施记录真实配置。

[当前 HTTP](<../../main/services/include/svc_net.h#L95>)header 512 B、body 常量 2,048 B，超调用方响应 buffer 会截断，last status 为共享值。需明确响应总长、每请求 result/status、cancel；禁止截断 JSON 更新配置，真实 metadata/response 容量按服务契约核验。退出/断网/解绑取消，旧回包 generation 丢弃。

## 7. 暂停、退出与电源

[框架](<../../main/framework/src/fw_app_mgr.c#L358>)主题重建在 LVGL 锁内 pause→destroy/create→start/resume，保留前台标记；真实离开先清 active。on_create 仅 UI/轻状态，on_start/on_resume 共用幂等 activate，旧 closing 完成后再分配。真实 on_pause 禁新录音/发送、递增 generation、解绑 UI、异步停麦/取消播放/断 WS/释放 codec/队列/owner；on_destroy 清 UI/timer/订阅并幂等 cancel，worker 不持已删 lv_obj。

主题可用 fw_app_mgr_is_foreground 区分；MVP 同样结束本轮并重建回就绪，成熟后再保连接。返回/Home/关机/断网/错误均走 closing；LVGL 仅投请求，stop/destroy/join 放 worker，避免锁内等待/自等。快速重开与旧关闭串行，旧回调不更新新 UI。重连只在前台，不自动恢复已松开的说话。

[svc_power_sleep](<../../main/services/include/svc_power.h#L48>)只熄背光，不暂停 App；[总线](<../../main/services/include/svc_event_bus.h#L49>)无 sleep 专属事件。MVP 录播维护活动，同时 worker 检查 svc_power_is_sleeping 并 cancel；后续加电源事件。背光超时不永久改写，灭屏继续语音另定义显式模式。[stream_stop](<../../main/services/src/svc_audio.c#L1141>)会 drain，退出/打断需 owner-aware 立即 cancel；文件 record_stop 和旧 [Stop](<../../../../xiaozhi-esp32-main/main/audio/audio_service.cc#L173>)仅异步置位/清队列，不是 join 证明。新增状态区分“停止已收”和“资源已释放”。

## 8. 完整唤醒/AEC 与 BLE 后续

同板旧 [config](<../../../../xiaozhi-esp32-main/main/boards/lckfb/szpi-esp32s3/config.h#L6>)与 [双工 codec](<../../../../xiaozhi-esp32-main/main/audio/codecs/box_audio_codec.cc#L98>)用同 rate/共享时钟，同时 TX/RX，TX std stereo、RX 四 slot TDM 再整理 M/R。旧 I2C port 1、当前 port 0；旧 ES7210 0x82 为 8 bit、当前 0x41 为 7 bit 地址，按 API 处理，不另起 I2C/LCD/触摸/PA 初始化。

AEC 顺序：先验证 IDF 6.1 双工时钟/slot/DMA 和原功能兼容；候选共同 16 kHz，下行 24→16 kHz 重采样，若选 24 kHz 先补 ADC；逐通道录样确认 M/R/增益/削顶/串扰/延迟及静音音量位置；单输入任务只读一次形成 M/MR，第二 MIC 不是 R，MMR 另评；共享 AFE，先 VAD/WakeNet 后 AEC/打断。旧 [AFE](<../../../../xiaozhi-esp32-main/main/audio/engines/afe_audio_engine.cc#L144>)low-cost/更多 PSRAM 并非零内部 RAM；当前 ADC 全通道约 30 dB 不直接适合旧例 0 dB 的参考。server AEC 不替代本地参考核验。

固定模型来源/版本/体积/加载卸载；旧 esp_srmodel_init("model") 的布局当前未具备，SPIFFS/专门分区须匹配实际 API，先容量/回滚设计再改分区。旧 S3 [ReleaseWakeWordResources](<../../../../xiaozhi-esp32-main/main/audio/audio_service.cc#L695>)有编译条件，不证明退出释放 AFE；验证 destroy/unload。2 s/16 kHz mono 唤醒缓存为 64,000 B/62.5 KiB，PSRAM；共享输入/AFE，离开默认销毁。

BLE 建议：板采集→Opus→新 BLE voice stream→Android WSS→服务器，反向回 Opus/播放，独立控制/状态/credit。现 [Android GET](<../../companion/android/README.md#L3>)为前台 Android 8+、无 IP/PAN，20 B 帧/17 B 数据、URL 240 B/body 2,048 B、END/秒级超时、无 cookie/认证头/重定向；扩大 body 仍无双向流/时钟/背压，真实手机 E2E 待验收。新增 version/session/方向/codec/rate/duration/frame id/timestamp/offset/total length/类别/credit，有界分片、控制优先、超时丢弃、拥塞结束；复用 svc_bt 唯一回调分发，以版本消息或独立 characteristic 保 GET 兼容。

估计 Opus 16–24 kbit/s，单向 2,000–3,000 B/s、每 60 ms 为 120–180 B，17 B 片至少 8–11 包/帧，未计 GATT/L2CAP。MTU/interval/每事件包数/write-without-response/notification 实测，不假定当前 Bluedroid BLE 4.2 有 2M PHY；目标两向有效吞吐各 >= 码率 payload 的 2 倍且尾延迟达标。板省 TLS 峰值但增 BLE 成本，Wi-Fi 共存另测；原始 PCM 32,000 B/s 首版不走。手机后台/权限/网络/解绑/断线均关 WS、停麦、清 session，身份凭据归属与重连写进协议。先 GET 物理 E2E，再单向/双向语音/长稳。

## 9. 资源与板测门槛

格式推导而非实测：16 kHz/16 bit mono = 32,000 B/s、60 ms 为 1,920 B；2 slot RX = 64,000 B/s、3,840 B；24 kHz mono = 48,000 B/s、2,880 B；stereo TX/MR = 96,000 B/s、5,760 B；4 slot RX = 192,000 B/s、11,520 B。VBR 峰值高于平均码率，队列/包长需显式限额。

以下全部为增量估计，未构建/测量；基线取 Wi-Fi 已连/BLE 实际使用状态/Home 空闲，另测首次联网/TLS。名义 8 MiB PSRAM 和[约 190 KiB 内部堆说明](<../../AGENTS.md>)不等于当前空闲。

| 资源 | PTT 估计 | 完整唤醒/AEC 后续增量估计 |
|---|---|---|
| factory 代码/只读 | 0.3–0.8 MiB | 再 0.3–0.8 MiB，模型另计，随链接裁剪变化 |
| 模型存储 | 0 | 约 0.5–2 MiB 或更多，取决模型/语言/数量，不一定放 App 分区 |
| 内部 RAM 峰值 | 40–100 KiB | 再 30–80 KiB；TLS/DMA/TCB/栈/AFE 并发可能触及余量 |
| PSRAM | 0.16–0.5 MiB | 再 0.8–2.5 MiB；codec/jitter/重采样/AFE/model/cache |
| worker 栈合计 | 32–48 KiB，已含 RAM 预算 | 再 10–24 KiB，已含 RAM 预算；测高水位，适用栈放 PSRAM，DMA/TCB 内部 |
| CPU | 不承诺百分比，以每帧 deadline 测 | AFE/feed/fetch/resample/Opus 重排核心优先级，受 UI/无线/PSRAM 影响 |

factory 约 1.84 MiB 名义余额使 PTT 值得隔离试算，完整 SR/模型待 map/size 和布局；PSRAM 不解决连续 DMA/TLS/栈。实时采集不保留无用途的 64 KiB WAV ring；退出回收任务/codec/大 buffer/连接。

| 关卡 | 建议验收门槛：全部待测，不代表现有通过 |
|---|---|
| G0 构建 | 隔离目录/交接配置/IDF 6.1，存 lock/sdkconfig/map/size；factory < 8 MiB，建议余量 >= 256 KiB，原 App/分区兼容；主线后续安排，本次未执行 |
| G1 音频 | 分录 M/R/其他 slot，确认映射/16 kHz 采集/24 kHz 播放/mono 转 stereo，试听看波形；100 次 RX→close→TX→close 无方向错/爆音/丢样/PA 残留 |
| G2 协议 | 已知 60 ms 帧编解码；脱敏 hello/listen/binary/tts/stt 顺序；空/短头/长度溢出/分片/断线/错 JSON/版本无崩溃越界、不用截断配置 |
| G3 对讲 | >= 100 轮 2–30 s、快按松/播放中打断；记帧数/队列年龄/丢包/RTT；本地每 60 ms 处理建议 p95 < 30 ms、最慢 < 60 ms，云端分记 |
| G4 生命周期 | 各录音/等待/播放/激活中返回/Home/主题/熄屏/断网/关机/快重开；停麦 <= 500 ms、owner 释放 <= 1 s 为初始目标，WS worker 限时清理；100 次无僵尸/旧 UI 回调/串音/外设残留 |
| G5 堆栈 | 测 Home/建 WSS/录播峰值/退出，INTERNAL 和 DMA free/min/largest、PSRAM、栈高水位；初始建议内部 free >= 40 KiB、DMA largest >= 16 KiB、栈余 >= 1 KiB，按下一最大分配校正；100 次退出无持续下降、稳定差建议 <= 4 KiB |
| G6 共存 | 30 min 对讲操作 UI，交替音乐/录音/相机/脚本有 busy/等待；Wi-Fi+BLE 同开测，UI p95 < 100 ms，无 WDT/断言/owner 抢占破坏 |
| G7 AEC/唤醒 | 双工 30 min 无漂移/丢样，R 不削顶且对齐；固定距离音量噪声测近/远单讲和双讲；初始 ERLE >= 15 dB、双讲可理解，>= 10 人合计至少 50 次唤醒命中 >= 90%，安静/播放各 >= 4 h、误唤醒 <= 1 次/h，保存条件/语料 |
| G8 BLE | 先 GET 手机 E2E；双向吞吐/MTU/interval/credit/后台锁屏重连，应用吞吐各 >= 码率 payload 的 2 倍，队列额外延迟建议 p95 < 120 ms，30 min 无积压；拥塞失联结束并停麦 |

DMA 必须用 MALLOC_CAP_DMA 统计，相机/音频连续块另测最大分配；以上是工程 go/no-go 起点，不是公网延迟承诺。

## 10. 路线与交付边界

P0 确认服务端激活/WSS 版本/帧长/码率/身份契约；P1 原生 PTT，先采集/WS/Opus，再状态机/UI/配置/退出，通过 G0–G6；P2 稳定 Service 后补体验/Lua 控制门面，按需增 WS 版本或 MQTT+UDP；P3 同板双工 MR/模型/共享 AFE，先通路再 realtime，通过 G7 并重验资源/生命周期；P4 GET 兼容的新 BLE 流/手机 WSS，先单向后双向，通过 G8。

建议推进 P1 设计与隔离验证。复用面覆盖 App/UI/Wi-Fi/板驱动，“实时采集 + 语音 WS + Opus + 有界退出”仍是真实工作；当前支持“底座适合继续做”，尚未支持“现成 Lua 运行完整小智”或“完整 AEC 已打通”。本次只交探索文档，小智实现、依赖落地、构建和板测另行立项。
