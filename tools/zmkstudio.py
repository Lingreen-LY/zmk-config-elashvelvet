#!/usr/bin/env python3
"""极简 ZMK Studio 客户端：走 USB CDC 串口，读/写键盘 keymap。

协议来源：cormoran/zmk-studio-messages（proto/zmk/*.proto）
帧格式：0xAB(SOF) + 数据(0xAB/0xAC/0xAD 前加 0xAC 转义) + 0xAD(EOF)

用法:
    python zmkstudio.py ports                 # 列出串口
    python zmkstudio.py info                  # 设备信息（验证连通）
    python zmkstudio.py dump out.json         # 导出 keymap JSON
"""

from __future__ import annotations

import json
import sys
import time
from pathlib import Path

import serial
from serial.tools import list_ports

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "gen"))

import core_pb2  # noqa: E402
import keymap_pb2  # noqa: E402
import behaviors_pb2  # noqa: E402
import studio_pb2  # noqa: E402

SOF, ESC, EOF = 0xAB, 0xAC, 0xAD


def escape(data: bytes) -> bytes:
    out = bytearray()
    for b in data:
        if b in (SOF, ESC, EOF):
            out.append(ESC)
        out.append(b)
    return bytes(out)


class Studio:
    def __init__(self, port: str, baudrate: int = 115200, timeout: float = 3.0):
        self.ser = serial.Serial(port, baudrate, timeout=timeout)
        self.req_id = 0
        time.sleep(0.2)
        self.ser.reset_input_buffer()

    def close(self):
        self.ser.close()

    def _send(self, payload: bytes):
        self.ser.write(bytes([SOF]) + escape(payload) + bytes([EOF]))
        self.ser.flush()

    def _recv_frame(self) -> bytes:
        state = "idle"
        buf = bytearray()
        deadline = time.time() + 5.0
        while time.time() < deadline:
            b = self.ser.read(1)
            if not b:
                continue
            c = b[0]
            if state == "idle":
                if c == SOF:
                    state = "data"
                    buf = bytearray()
                continue
            if state == "escaped":
                buf.append(c)
                state = "data"
                continue
            if c == ESC:
                state = "escaped"
            elif c == EOF:
                return bytes(buf)
            elif c == SOF:
                state = "data"
                buf = bytearray()
            else:
                buf.append(c)
        raise TimeoutError("等待响应超时")

    def call(self, request: studio_pb2.Request) -> studio_pb2.RequestResponse:
        self.req_id += 1
        request.request_id = self.req_id
        self._send(request.SerializeToString())
        while True:
            resp = studio_pb2.Response()
            resp.ParseFromString(self._recv_frame())
            if resp.WhichOneof("type") != "request_response":
                continue  # 通知，跳过
            rr = resp.request_response
            if rr.request_id == self.req_id:
                return rr

    # ---- 具体请求 ----
    def device_info(self):
        req = studio_pb2.Request()
        req.core.get_device_info = True
        rr = self.call(req)
        return rr.core.get_device_info

    def behaviors(self):
        req = studio_pb2.Request()
        req.behaviors.list_all_behaviors = True
        ids = list(self.call(req).behaviors.list_all_behaviors.behaviors)
        details = {}
        for bid in ids:
            req = studio_pb2.Request()
            req.behaviors.get_behavior_details.behavior_id = bid
            d = self.call(req).behaviors.get_behavior_details
            details[bid] = {
                "id": d.id,
                "name": d.display_name,
                "metadata": [
                    {
                        "param1": [p.name for p in m.param1],
                        "param2": [p.name for p in m.param2],
                        "param1_types": [p.WhichOneof("value_type") for p in m.param1],
                        "param2_types": [p.WhichOneof("value_type") for p in m.param2],
                    }
                    for m in d.metadata
                ],
            }
        return details

    def keymap(self):
        req = studio_pb2.Request()
        req.keymap.get_keymap = True
        km = self.call(req).keymap.get_keymap
        return {
            "available_layers": km.available_layers,
            "max_layer_name_length": km.max_layer_name_length,
            "layers": [
                {
                    "id": layer.id,
                    "name": layer.name,
                    "bindings": [
                        {
                            "behavior_id": b.behavior_id,
                            "param1": b.param1,
                            "param2": b.param2,
                        }
                        for b in layer.bindings
                    ],
                }
                for layer in km.layers
            ],
        }


def find_port() -> str:
    ports = list_ports.comports()
    # ZMK 常见的 USB VID：1D50 = ZMK Project，239A = Adafruit(nice!nano 出厂)
    for p in ports:
        if p.vid in (0x1D50, 0x239A):
            return p.device
    for p in ports:
        text = f"{p.description} {p.manufacturer} {p.product}".lower()
        if any(k in text for k in ("velvet", "zmk", "studio", "usb")):
            return p.device
    raise SystemExit(
        "没找到 ZMK 串口，现有端口：\n"
        + "\n".join(f"  {p.device}  {p.description}  VID={p.vid}" for p in ports)
    )


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    cmd = sys.argv[1]

    if cmd == "ports":
        for p in list_ports.comports():
            print(f"{p.device}\t{p.description}\tVID={p.vid} PID={p.pid}\t{p.hwid}")
        return 0

    port = find_port()
    print(f"连接 {port} ...")
    s = Studio(port)
    try:
        if cmd == "info":
            info = s.device_info()
            print("name:", info.name)
            print("serial:", info.serial_number.decode("ascii", "replace"))
        elif cmd == "dump":
            out = {
                "device": {"name": s.device_info().name},
                "behaviors": s.behaviors(),
                "keymap": s.keymap(),
            }
            path = sys.argv[2] if len(sys.argv) > 2 else "keymap-dump.json"
            Path(path).write_text(json.dumps(out, indent=2, ensure_ascii=False), encoding="utf-8")
            km = out["keymap"]
            print(f"层数 {len(km['layers'])}，已写入 {path}")
            for layer in km["layers"]:
                print(f"  layer {layer['id']} {layer['name']!r}: {len(layer['bindings'])} 键")
        else:
            print(__doc__)
            return 1
    finally:
        s.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
