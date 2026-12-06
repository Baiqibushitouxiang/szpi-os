# TF 卡 MQTT 家居开关

Windows 真机联调的接口选择、临时 TF 卡配置与通过条件见 [HARDWARE_LAN.md](HARDWARE_LAN.md)。

在「脚本管理」打开「家居开关」。界面显示设备最近一次上报的状态。点「打开」或「关闭」后，第二行显示正在等待的指令。只有状态主题回报相应的 `ON` 或 `OFF` 才结束等待。5 秒后仍未确认会提示超时，迟到的上报仍会更新界面。

## TF 卡配置

示例安装器在 TF 卡的 `scripts/` 目录创建 `home_panel.lua` 和 `home_panel.json`，保留卡上已有的同名文件。已有支持这些 Lua 接口的固件也可直接使用源码目录 `main/framework/assets/scripts/` 里的这两个文件。脚本固定读取 `/sdcard/scripts/home_panel.json`。初始 broker 地址为空。用设备的文件编辑器或电脑修改 TF 卡上的 JSON，再重新打开面板。例如：

```json
{
  "broker": "mqtt://192.168.1.20:1883",
  "username": "",
  "password": "",
  "command_topic": "szpi/home/switch/set",
  "state_topic": "szpi/home/switch/state"
}
```

将示例 IP 换成 broker 可从设备访问的实际地址。两个主题必须不同，使用精确名称，每个最长 79 字节。账户按 broker 配置填写，示例在受信任的本机环境使用匿名明文 TCP。TF 卡会以明文保存填入的凭据。

| 方向 | 默认主题 | 内容 |
| --- | --- | --- |
| 面板 → 开关 | `szpi/home/switch/set` | `ON` 或 `OFF`，QoS 0，不保留 |
| 开关 → 面板 | `szpi/home/switch/state` | 实际状态 `ON` 或 `OFF`，建议 QoS 1 并保留。模拟开关也把离线遗嘱设为保留的 `OFFLINE` |

载荷区分大小写，使用纯文本，无引号、空格和换行。接入真实开关时，让它在启动、重连和执行动作后发布实际状态，并在外部改变开关时更新状态主题。保留状态让后打开面板的订阅者立即收到上一次上报；仅有保留值无法证明设备此刻在线。模拟开关在正常退出时也发布 `OFFLINE`。

broker 离线或收到 `OFFLINE` 时，面板清空已知状态和待确认指令。MQTT 服务重连后会重新订阅同一个状态主题。收到有效上报之前，点击按钮不会发送指令。离开脚本页时，固件运行时清理定时器、订阅、客户端和待处理回调。

## 主机自动联调

在工程根目录运行。以下 PowerShell 命令使用 Python 3.12，虚拟环境只需安装一次。

```powershell
py -3.12 -m venv .venv-mqtt
.\.venv-mqtt\Scripts\python -m pip install -r tools/mqtt/requirements.txt
.\.venv-mqtt\Scripts\python tools/mqtt/mqtt_verify.py
```

Linux / macOS 可用 `python3.12 -m venv .venv-mqtt`，后续将 Python 命令替换为 `.venv-mqtt/bin/python`。测试在回环地址选用临时 TCP 端口，自行启动并关闭 aMQTT broker 和模拟开关。Lupa 的 Lua 5.5 执行实际的 `home_panel.lua`，主机适配界面、文件读取、JSON、定时器和 MQTT 绑定，Paho 通过 TCP 收发消息。测试覆盖同步超时、开关往返确认、重复点击、重开时的保留状态、相反和无效上报、指令超时、迟到状态、broker 重启以及设备离线。退出码 0 表示通过。ESP-IDF、LVGL 和硬件未参与这项测试。

## 手动运行本地 broker 和模拟开关

工程根目录打开两个终端，分别运行：

```powershell
.\.venv-mqtt\Scripts\amqtt -c tools/mqtt/broker.yaml
```

```powershell
.\.venv-mqtt\Scripts\python tools/mqtt/mqtt_switch.py
```

默认 broker 仅监听 `127.0.0.1:1883`。需要让开发板接入时，在自己的 broker 配置副本里把 `listeners.default.bind` 改为电脑的局域网地址和端口，例如 `192.168.1.20:1883`，用 `amqtt -c` 加载该副本。在模拟开关命令后加 `--host 192.168.1.20`。开发板需连上能访问该地址的 Wi-Fi，电脑防火墙需允许来自开发板的入站 TCP 1883，接入点应允许客户端互访。自动联调只需允许回环 TCP。

模拟开关支持 `--port`、`--command-topic`、`--state-topic` 和 `--initial ON`。使用已有的带密码 TCP broker 时，模拟开关从环境变量 `MQTT_USERNAME`、`MQTT_PASSWORD` 读取凭据，面板从 TF 卡配置读取。broker 权限应允许面板发布指令并读取状态，允许开关读取指令并发布状态。

用 `--ignore-commands` 启动开关会保留初始上报并忽略后续指令，可手动观察 5 秒超时。按 Ctrl+C 停止开关，面板会显示设备离线。重启开关后恢复状态；停止 broker 则显示 MQTT 离线。最后分别在两个终端按 Ctrl+C 退出。
