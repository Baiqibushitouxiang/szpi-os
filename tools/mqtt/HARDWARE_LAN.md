# Windows 真机 MQTT 联调

用板上运行的家居开关脚本控制电脑上的模拟开关。测试者需要一块能运行 Lua 脚本的板、可写 TF 卡，以及把两个文件放进卡上 `scripts/` 的途径。主机已有 Python 3.12、uv 和离线依赖。以下命令从工程根目录运行。

## 选一条连接路径

| 路径 | 板端操作 | Windows 接口 |
| --- | --- | --- |
| 已有可信局域网，免刷机 | 在 Wi-Fi App 选择能访问电脑的 Wi-Fi，在板上输入密码，记下状态卡的 IPv4。板会保存选用的网络，优先使用已保存的网络。 | 实测 `以太网 2`，ifIndex 10，`192.168.0.155/24`。Intel WLAN 保持断开。 |
| 私有 WPA2 测试热点 | 需操作者使用下述测试固件，板端服务入口为 `svc_net_prov_start(ssid, psk)`。出厂 Wi-Fi App 调用 `svc_net_prov_start(NULL, NULL)`，会建立开放热点。Lua 没有启动此服务的接口。 | 实测 Intel Wireless-AC 9560 为 `WLAN`，ifIndex 7，初始应断开，测试时从板取得 DHCP 租约。 |

两端之间须允许直接 TCP 31883，局域网须允许无线客户端访问有线主机。检查时以太网为 Public，Windows 防火墙各配置文件的默认入站动作为 Block。本会话无权列出具体端口例外。已有策略不放行时记为网络阻塞；工具不创建防火墙规则。保留以太网连接，单网卡绑定，无需桥接、共享、静态地址或修改路由。

### 已有局域网

```powershell
$boardIP = Read-Host 'Board IPv4 from its Wi-Fi status card'
uv run --offline --no-project --python 3.12 --with-requirements tools/mqtt/requirements.txt python -B tools/mqtt/mqtt_lan.py --bind 192.168.0.155 --board $boardIP
```

要仅检查参数和本机地址，可在末尾加 `--check`。电脑地址改变后，用 `Get-NetIPAddress -AddressFamily IPv4 -InterfaceIndex 10` 核对。板和电脑须有同网段的不同地址。测试使用独立的临时主题；MQTT 仅允许指定的板和本机 IP 建立会话。该 TCP 测试适用于可信局域网。

### 私有 WPA2 测试热点

1. 仅在独立的测试源码目录应用 `tools/mqtt/mqtt_test_softap.patch`。它替换 Wi-Fi App 的热点按钮分支。操作者在已配置的 ESP-IDF 6.1 环境编译并用板子的下载接口烧录测试固件；本次准备工作只验证了补丁可应用。量产源码和 Lua API 无需改动。

   ```powershell
   git apply --check tools/mqtt/mqtt_test_softap.patch
   git apply tools/mqtt/mqtt_test_softap.patch
   idf.py build
   idf.py -p COMx flash
   ```

   将 `COMx` 换成操作者确认的下载端口。需要恢复原版时使用原固件。若不具备刷机条件，使用上面的局域网路径。

2. 在板的 Wi-Fi App 先断开 STA，进入设置并启动配网热点。测试固件启动射频后为每次测试生成 `SZPI-MQ-xxxxxxxx` 和 24 位十六进制 WPA2 PSK，只在板屏对话框展示。出现普通配网提示或开放网络时停止。此服务使用 APSTA，有保存的 STA 凭据时可能尝试上游重连；需要板也完全离开上游时，使用没有保存网络的测试板。测试不使用配网页。
3. 运行下面的命令，输入板上显示的**网络名**。90 秒内在 Windows Wi-Fi 选择器选中该网络，取消自动连接，只在系统密码框输入 PSK。确认后关闭板屏的凭据对话框。无需向脚本输入 PSK。

   ```powershell
   .\tools\mqtt\mqtt_wlan_test.ps1 -TestSsid (Read-Host 'Test SSID from board')
   ```

4. 工具只接受之前未保存的本次测试网络，核对 Intel WLAN、网络名、`192.168.4.0/24` 租约和网关 `192.168.4.1` 后启动测试。broker 监听 WLAN 实际分配的地址，模拟开关向同一地址连接并绑定同一个源地址。若 SSID、接口或租约不符，工具退出。Windows 禁止访问 WLAN 配置文件或执行本地脚本时，记录阻塞原因。

## 真机通过条件

1. 工具显示临时目录和本轮 `MQTT <编号>`。将其中的 `mqtt_<编号>.lua` 和 `mqtt_<编号>.json` 放入 TF 卡的 `scripts/`，在板上刷新脚本列表并打开对应条目。可用备用 TF 卡准备文件。面板源码固定读取 `/sdcard/scripts/home_panel.json`；本轮副本仅替换配置路径、相关提示和显示名，原面板及用户配置均保留。
2. 在板屏确认初始「设备上报：关」。点「打开」并等到「设备上报：开」，再点「关闭」并等到「设备上报：关」。在两次状态变化之间等待，给 MQTT 消息和屏幕刷新留出时间。
3. Windows 应按顺序输出 `board command <板 IP> ON`、`switch state <电脑 IP> ON`、`board command <板 IP> OFF`、`switch state <电脑 IP> OFF`。每行带本机时间。看到 `Wire sequence complete` 后还有 15 秒观察终态。**网络记录和板屏上的关 → 开 → 关均满足，才能登记真机通过。** 记录测试编号、接口、地址、这四行及板屏观察，省略所有凭据。
4. 仅有模拟开关初始 OFF 表明主机进程正常。若板一直未收到状态，先核对本轮脚本名、JSON 地址、板 IP、客户端隔离及 Windows 入站策略；若收到状态但未确认，检查是否有来自板 IP 的指令和对应的开关回报。超时、仅主机回环或缺少板屏观察，均记为未通过或未验证。

## 收尾

完成、超时（最长约 8 分钟）或 Ctrl+C 后，主机关闭模拟开关和 broker，清理本轮临时目录。离开板上脚本页，删除 TF 卡上仅属于本轮的两个文件。私有热点模式下，在 Wi-Fi App 设置再次点击配网热点以调用 `svc_net_prov_stop()`。AP 需要操作者关闭。

WLAN 助手在退出时仅删除本轮在 WLAN 上新建的唯一配置文件。若终端被强制关闭，手动断开并忘记同名测试网络，停止板上热点；在任务管理器结束本轮仍在运行的 Python 进程。可用以下只读命令复核，预期端口无监听、WLAN 回到断开、原有以太网仍在线。

```powershell
Get-NetTCPConnection -State Listen -LocalPort 31883 -ErrorAction SilentlyContinue
Get-NetAdapter -Physical | Select-Object Name,ifIndex,Status
```
