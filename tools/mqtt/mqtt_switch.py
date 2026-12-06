"""在局域网 MQTT broker 上模拟一台开关。"""

import argparse
import os
from threading import Event

from paho.mqtt import client as mqtt


class SimulatedSwitch:
    def __init__(self, command_topic, state_topic, initial="OFF", ignore_commands=False):
        if command_topic == state_topic:
            raise ValueError("指令与状态必须使用不同主题")
        self.command_topic = command_topic
        self.state_topic = state_topic
        self.state = initial
        self.ignore_commands = ignore_commands
        self.client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
        self.client.will_set(state_topic, "OFFLINE", qos=1, retain=True)
        self.client.on_connect = self.on_connect
        self.client.on_subscribe = self.on_subscribe
        self.client.on_message = self.on_message

    def on_connect(self, client, userdata, flags, reason, properties):
        if reason.is_failure:
            print(f"连接失败：{reason}", flush=True)
        else:
            client.subscribe(self.command_topic, qos=1)

    def on_subscribe(self, client, userdata, mid, reasons, properties):
        if any(reason.is_failure for reason in reasons):
            print("指令主题订阅失败", flush=True)
            return
        client.publish(self.state_topic, self.state, qos=1, retain=True)

    def on_message(self, client, userdata, msg):
        if msg.retain or msg.topic != self.command_topic or msg.payload not in (b"ON", b"OFF"):
            return
        value = msg.payload.decode("ascii")
        print(f"{self.command_topic} {value}", flush=True)
        if not self.ignore_commands:
            self.state = value
            client.publish(self.state_topic, value, qos=1, retain=True)

    def start(self, host, port, username=None, password=None, *, bind_address=""):
        if username:
            self.client.username_pw_set(username, password)
        self.client.connect_async(host, port, bind_address=bind_address)
        self.client.loop_start()

    def stop(self, *, announce=True):
        try:
            if announce and self.client.is_connected():
                info = self.client.publish(self.state_topic, "OFFLINE", qos=1, retain=True)
                if info.rc == mqtt.MQTT_ERR_SUCCESS:
                    info.wait_for_publish(timeout=2)
        finally:
            self.client.disconnect()
            self.client.loop_stop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=1883)
    parser.add_argument("--command-topic", default="szpi/home/switch/set")
    parser.add_argument("--state-topic", default="szpi/home/switch/state")
    parser.add_argument("--initial", choices=["ON", "OFF"], default="OFF")
    parser.add_argument("--ignore-commands", action="store_true", help="只上报初始状态，用于复现指令超时")
    args = parser.parse_args()
    switch = SimulatedSwitch(args.command_topic, args.state_topic, args.initial, args.ignore_commands)
    switch.start(args.host, args.port, os.getenv("MQTT_USERNAME"), os.getenv("MQTT_PASSWORD"))
    try:
        Event().wait()
    except KeyboardInterrupt:
        pass
    finally:
        switch.stop()


if __name__ == "__main__":
    main()
