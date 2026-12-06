"""用真实 Lua、TCP broker 和模拟开关运行 TF 卡面板的主机联调。"""

import asyncio
import json
import socket
import time
from contextlib import AsyncExitStack
from pathlib import Path
from queue import Empty, SimpleQueue
from urllib.parse import urlsplit

import yaml
from amqtt.broker import Broker
from lupa.lua55 import LuaRuntime
from paho.mqtt import client as mqtt

from mqtt_switch import SimulatedSwitch


HERE = Path(__file__).resolve().parent
ASSETS = HERE.parents[1] / "main/framework/assets/scripts"
DEVICE_CONFIG = "/sdcard/scripts/home_panel.json"


class Label:
    def __init__(self, text):
        self.text = text

    def set_text(self, text):
        self.text = text


class Panel:
    """仅适配脚本所用绑定。网络线程投递消息，Lua 回调由主线程串行执行。"""

    def __init__(self, config):
        self.labels = []
        self.buttons = {}
        self.timers = {}
        self.sub = None
        self.client = None
        self.messages = SimpleQueue()
        self.sent = []
        self.config = config
        self.lua = LuaRuntime(unpack_returned_tuples=True)

    def start(self):
        lua = self.lua
        api = lua.globals()
        api.ui = lua.table(page=object, label=self.label, grid=lambda *args: object(),
                           button=self.button, toast=lambda msg: None)
        api.file = lua.table(read={DEVICE_CONFIG: self.config}.get)
        api.json = lua.table(decode=lambda data: lua.table_from(json.loads(data)))
        api.timer = lua.table(every=lambda ms, fn: self.timer(ms, fn, True),
                              after=lambda ms, fn: self.timer(ms, fn, False), cancel=self.timers.pop)
        api.sys = lua.table(uptime=lambda: int(time.monotonic()))
        api.mqtt = lua.table(connect=self.connect, subscribe=self.subscribe, publish=self.publish,
                             is_connected=lambda: self.client.is_connected(), disconnect=self.disconnect)
        lua.execute((ASSETS / "home_panel.lua").read_text(encoding="utf-8"))

    def label(self, parent, text):
        result = Label(text)
        self.labels.append(result)
        return result

    def button(self, parent, width, height, text, fn):
        self.buttons[text] = fn

    def timer(self, ms, fn, repeat):
        slot = next(i for i in range(1, 17) if i not in self.timers)
        self.timers[slot] = (time.monotonic() + ms / 1000, ms / 1000 if repeat else 0, fn)
        return slot

    def connect(self, uri, user, password):
        address = urlsplit(uri)
        self.client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
        if user:
            self.client.username_pw_set(user, password)
        self.client.on_connect = self.on_connect
        self.client.on_message = lambda c, u, msg: self.messages.put((msg.topic, msg.payload))
        self.client.connect_async(address.hostname, address.port)
        self.client.loop_start()
        return True

    def on_connect(self, client, userdata, flags, reason, properties):
        if not reason.is_failure and self.sub:
            client.subscribe(self.sub[0], self.sub[1])

    def subscribe(self, topic, qos, fn):
        self.sub = (topic, qos, fn)
        if self.client.is_connected():
            return self.client.subscribe(topic, qos)[0] == mqtt.MQTT_ERR_SUCCESS
        return True

    def publish(self, topic, value, qos):
        self.sent.append((topic, value, qos))
        return self.client.publish(topic, value, qos=qos, retain=False).rc == mqtt.MQTT_ERR_SUCCESS

    def disconnect(self):
        if self.client:
            self.client.disconnect()
            self.client.loop_stop()
        self.client = self.sub = None

    def close(self):
        self.disconnect()
        self.timers.clear()
        self.buttons.clear()

    def pump(self):
        while True:
            try:
                topic, value = self.messages.get_nowait()
            except Empty:
                break
            if self.sub and self.sub[0] == topic:
                self.sub[2](topic, value.decode())
        for slot in list(self.timers):
            if slot not in self.timers:
                continue
            due, period, fn = self.timers[slot]
            now = time.monotonic()
            if due <= now:
                if period:
                    self.timers[slot] = (now + period, period, fn)
                else:
                    del self.timers[slot]
                fn()

    async def wait(self, expected, index=1):
        end = time.monotonic() + 10
        while time.monotonic() < end:
            self.pump()
            if self.labels[index].text == expected:
                return
            await asyncio.sleep(0.02)
        raise AssertionError(f"等待 {expected!r} 超时，当前为 {[w.text for w in self.labels]}")


async def verify():
    template = (ASSETS / "home_panel.json").read_text(encoding="utf-8")
    blank = Panel(template)
    blank.start()
    assert blank.client is None and not blank.buttons and "home_panel.json" in blank.labels[1].text
    blank.close()
    print("PASS  空配置提示 TF 卡路径")

    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    broker_cfg = yaml.safe_load((HERE / "broker.yaml").read_text(encoding="utf-8"))
    broker_cfg["listeners"]["default"]["bind"] = f"127.0.0.1:{port}"
    cfg = json.loads(template)
    cfg["broker"] = f"mqtt://127.0.0.1:{port}"
    command, state = cfg["command_topic"], cfg["state_topic"]
    switch = SimulatedSwitch(command, state)

    async with AsyncExitStack() as brokers, AsyncExitStack() as clients:
        broker = Broker(broker_cfg)
        await broker.start()
        brokers.push_async_callback(broker.shutdown)

        panel = Panel(json.dumps(cfg))
        clients.callback(panel.close)
        panel.start()
        await panel.wait("MQTT 已连接，等待状态")
        panel.buttons["打开"]()
        assert not panel.sent
        await panel.wait("同步超时，等待设备上报")
        print("PASS  已连 broker 但无设备状态，阻止控制并提示同步超时")

        switch.start("127.0.0.1", port)
        clients.push_async_callback(asyncio.to_thread, switch.stop)
        await panel.wait("设备上报：关", 0)
        panel.buttons["打开"]()
        panel.buttons["打开"]()
        assert panel.labels[0].text == "设备上报：关" and panel.labels[1].text == "已请求开，等待确认"
        assert panel.sent == [(command, "ON", 0)]
        await panel.wait("设备上报：开", 0)
        panel.buttons["关闭"]()
        await panel.wait("设备上报：关", 0)
        assert switch.state == "OFF"
        print("PASS  ON/OFF 往返，等待上报期间重复点击只发一条")

        panel.close()
        panel = Panel(json.dumps(cfg))
        clients.callback(panel.close)
        panel.start()
        await panel.wait("设备上报：关", 0)
        print("PASS  退出重开后收到保留状态")

        switch.ignore_commands = True
        panel.buttons["打开"]()
        switch.client.publish(state, "OFF", qos=1)
        switch.client.publish(state, "BAD", qos=1)
        await panel.wait("指令超时，未收到确认")
        assert panel.labels[0].text == "设备上报：关"
        switch.state = "ON"
        switch.client.publish(state, switch.state, qos=1, retain=True)
        await panel.wait("设备上报：开", 0)
        print("PASS  相反上报及无效载荷均不确认，超时后仍接收迟到状态")

        panel.buttons["关闭"]()
        await brokers.aclose()
        await panel.wait("MQTT 离线，等待重连")
        assert panel.labels[0].text == "设备上报：未知"
        panel.buttons["打开"]()
        assert panel.sent == [(command, "ON", 0), (command, "OFF", 0)]
        switch.state = "OFF"
        broker = Broker(broker_cfg)
        await broker.start()
        brokers.push_async_callback(broker.shutdown)
        await panel.wait("设备上报：关", 0)
        assert len(panel.sent) == 2
        print("PASS  broker 重启，离线清状态，自动重订阅并同步，无指令重放")
        await asyncio.to_thread(switch.stop)
        await panel.wait("设备离线")
        assert panel.labels[0].text == "设备上报：未知"
        panel.buttons["打开"]()
        assert len(panel.sent) == 2
        print("PASS  开关退出后收到 OFFLINE 并阻止控制")


if __name__ == "__main__":
    asyncio.run(verify())
