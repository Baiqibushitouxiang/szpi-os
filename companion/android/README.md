# SZPI Android 上网伴侣

手机作为 BLE Central，通过手机当前网络代板端执行 HTTPS GET。支持 Android 8.0（API 26）及以上。会话仅在 App 可见时运行。

板端与手机之间只用 BLE，不用打开手机系统的「蓝牙网络共享」。ESP32-S3 不支持经典蓝牙，无法作为传统 PAN 热点的客户端。这里提供的是按域名授权的应用层 HTTPS 中继，不为板端分配 IP，也不会自动把普通 `net.get` 或原生 App 切到蓝牙。Lua App 可通过 `net.phone_get()` 使用中继。

## 建立会话

1. 在板端打开蓝牙广播及手机中继接入窗口。
2. 在手机上填写此次会话允许访问的完整公网域名，每行一个，例如 `example.org`。子域名需单独填写。国际化域名使用 ASCII Punycode。
3. 点“扫描附近设备”，授予蓝牙权限。Android 8 至 11 使用定位权限扫描，部分手机还需打开系统定位。按设备名称及地址选择板子。
4. 核对弹窗内的设备和域名，点“同意并连接”。首次使用时在手机及板端完成系统绑定。若系统配对页面完全遮住 App 导致前台会话结束，返回后重新选择已绑定的设备即可。
5. 手机显示“会话已连接，等待板端请求”后，在板端发起请求。可取消单次请求或断开整场会话。再次连接需要重新授权，即使系统保留了蓝牙绑定。

## 真机验收

1. 关闭板端 Wi-Fi，手机保留移动数据或 Wi-Fi 中的一种。首次按上面的流程配对，手机保持伴侣 App 在前台。
2. 只授权 `example.org`。在板端「蓝牙 → 从机·被连接 → 手机上网中继」确认显示「中继就绪」，点「测试 example.org」。两端记录状态码和正文长度；验收应收到 HTTP 200 和非空正文。
3. 将手机 App 切到后台，确认板端不再显示「中继就绪」，不能继续请求。返回 App，在不清除蓝牙绑定的情况下重新授权、连接并再次请求成功。

11 项 Android 主机用例和板端协议主机用例已通过。以上手机与开发板的端到端配对、数据返回和重连在实机上尚未验收。

## 构建与主机测试

需要 JDK 17、Android SDK Platform 36 和 Build Tools 35.0.0。将 `JAVA_HOME`、`ANDROID_HOME` 分别指向 JDK 和 SDK，在本目录执行：

```powershell
.\gradlew.bat clean :app:testDebugUnitTest :app:assembleDebug
```

Linux 或 macOS 可运行 `sh gradlew clean :app:testDebugUnitTest :app:assembleDebug`。首次构建需下载 Gradle 和 Maven 依赖。APK 位于 `app/build/outputs/apk/debug/app-debug.apk`，测试报告位于 `app/build/reports/tests/testDebugUnitTest/index.html`。

## 传输约定

与板端 `svc_bt.c` 共用服务 `00000100-1ab4-4b25-98a9-e50e24dcca9e` 和特征 `00000200-1ab4-4b25-98a9-e50e24dcca9e`。手机启用 CCCD `0x2902` 的通知，等待描述符写成功，再使用带响应的特征写发送 HELLO。扫描包含 HID 广播的设备，选定后用服务发现核验上述 UUID。

每帧最多 20 字节，前三字节为类型、token、seq。HELLO / ACK 共用手机生成的非零 token，seq 为 0。每个 GET / RESP 共用板端分配的请求 token。BEGIN 的 seq 为 0，DATA、END 依次递增。GET_BEGIN 后跟 2 字节大端 URL 字节数（最多 240），RESP_BEGIN 后跟 2 字节大端 HTTP 状态码。取消或失败为 `A9 token 00`。

仅接受精确匹配的 HTTPS 域名和 443 端口。网络客户端检查整组 DNS 答案并直接使用已检查的地址，禁用系统代理、Cookie、认证和自动跳转。3xx 按原始状态返回，板端仅收到状态码及最多 2048 字节的正文。分块或解压后的正文超限则整次失败。

连接及握手限时 20 秒，单次 GATT 写限时 5 秒，HTTPS 调用限时 8 秒。请求接收与取数共用 12 秒时限，响应分片发送限时 20 秒。断开、离开前台或系统解除绑定均结束会话，清空写队列并取消网络请求。
