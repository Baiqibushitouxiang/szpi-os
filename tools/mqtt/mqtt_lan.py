"""供操作者启动的单接口、限时 MQTT 真机联调。"""

import argparse
import asyncio
import ipaddress
import json
import secrets
import socket
import tempfile
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path

import psutil
from amqtt.broker import Broker
from amqtt.plugins.base import BaseAuthPlugin

from mqtt_switch import SimulatedSwitch


ASSETS = Path(__file__).resolve().parents[2] / "main/framework/assets/scripts"
PORT = 31883


class TestPeers(BaseAuthPlugin):
    def __init__(self, context):
        super().__init__(context)
        self.sequence = [("board command", b"ON"), ("switch state", b"ON"),
                         ("board command", b"OFF"), ("switch state", b"OFF")]
        self.complete = asyncio.Event()

    @dataclass
    class Config:
        host: str
        board: str
        command: str
        state: str

    async def authenticate(self, *, session):
        return session.remote_address in (self.config.host, self.config.board)

    async def on_broker_message_broadcast(self, *, client_id, message):
        session = self.context.get_session(client_id)
        if not session or not message or message.data not in (b"ON", b"OFF", b"OFFLINE"):
            return
        if session.remote_address == self.config.board and message.topic == self.config.command:
            role = "board command"
        elif session.remote_address == self.config.host and message.topic == self.config.state:
            role = "switch state"
        else:
            return
        stamp = datetime.now().isoformat(timespec="seconds")
        print(f"{stamp}  {role}  {session.remote_address}  {message.data.decode('ascii')}", flush=True)
        if self.sequence and (role, message.data) == self.sequence[0]:
            self.sequence.pop(0)
            if not self.sequence:
                self.complete.set()


def interface_for(host, board):
    addresses = psutil.net_if_addrs()
    stats = psutil.net_if_stats()
    local = {a.address for items in addresses.values() for a in items if a.family == socket.AF_INET}
    if str(board) in local or board.is_multicast or board.is_loopback or board.is_unspecified:
        raise ValueError("Board must have its own unicast IPv4 address")
    for name, items in addresses.items():
        for a in items:
            if a.family != socket.AF_INET or a.address != str(host) or not a.netmask:
                continue
            net = ipaddress.IPv4Network((str(host), a.netmask), strict=False)
            if (stats[name].isup and board in net and board not in (net.network_address, net.broadcast_address)
                    and not host.is_loopback and not host.is_link_local and not host.is_multicast):
                return name
    raise ValueError("Select an assigned, active LAN IPv4 and a board on its subnet")


def stage(folder, host, tag):
    stem = f"mqtt_{tag}"
    original = (ASSETS / "home_panel.lua").read_text(encoding="utf-8")
    if original.count("/sdcard/scripts/home_panel.json") != 1:
        raise ValueError("Panel config path changed; review the test copy before running")
    script = original.replace("scripts/home_panel.json", f"scripts/{stem}.json")
    script = script.replace("-- @name 家居开关", f"-- @name MQTT {tag}", 1)
    cfg = json.loads((ASSETS / "home_panel.json").read_text(encoding="utf-8"))
    cfg.update(broker=f"mqtt://{host}:{PORT}", username="", password="",
               command_topic=f"szpi/test/{tag}/set", state_topic=f"szpi/test/{tag}/state")
    (folder / f"{stem}.lua").write_text(script, encoding="utf-8")
    (folder / f"{stem}.json").write_text(json.dumps(cfg, indent=2), encoding="utf-8")
    return cfg


async def serve(host, board):
    tag = secrets.token_hex(3)
    with tempfile.TemporaryDirectory(prefix="szpi-mqtt-lan-") as folder:
        cfg = stage(Path(folder), host, tag)
        broker = Broker({
            "listeners": {"default": {"type": "tcp", "bind": f"{host}:{PORT}", "max_connections": 4}},
            "plugins": {f"{__name__}.TestPeers": {"host": host, "board": board,
                        "command": cfg["command_topic"], "state": cfg["state_topic"]}},
        })
        await broker.start()
        try:
            switch = SimulatedSwitch(cfg["command_topic"], cfg["state_topic"])
            switch.start(host, PORT, bind_address=host)
            try:
                print(f"TCP {host}:{PORT}; board {board}; 8 min; Ctrl+C to stop.\n"
                      f"Stage both files from {folder} in TF scripts/.\n"
                      f"Open [MQTT {tag}], wait for OFF, tap ON, wait for ON, tap OFF, wait for OFF.",
                      flush=True)
                peers = next(p for p in broker.plugins_manager.plugins if isinstance(p, TestPeers))
                try:
                    await asyncio.wait_for(peers.complete.wait(), timeout=465)
                except TimeoutError:
                    raise ValueError("Incomplete board command/state sequence before timeout") from None
                print("Wire sequence complete. Verify OFF on the board now. Closing in 15 s.", flush=True)
                await asyncio.sleep(15)
            finally:
                await asyncio.to_thread(switch.stop, announce=False)
        finally:
            await broker.shutdown()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bind", required=True, type=ipaddress.IPv4Address)
    parser.add_argument("--board", required=True, type=ipaddress.IPv4Address)
    parser.add_argument("--check", action="store_true", help="只检查参数和本机接口")
    args = parser.parse_args()
    try:
        name = interface_for(args.bind, args.board)
        print(f"Interface {name}: {args.bind}; expected board: {args.board}", flush=True)
        if not args.check:
            asyncio.run(serve(str(args.bind), str(args.board)))
    except (ValueError, OSError) as error:
        parser.exit(2, f"{error}\n")
    except KeyboardInterrupt:
        parser.exit(130, "Stopped by operator.\n")


if __name__ == "__main__":
    main()
