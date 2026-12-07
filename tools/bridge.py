#!/usr/bin/env python3
"""bridge.py —— 电脑往 Velvet46 屏幕上推内容的网关

键盘侧（split_view 模块）约定：
  report 64 字节，第一个字节是命令
    0x01 + 3x15 字符      整屏：右屏三行
    0x02 + 行号 + 15 字符 单行：右屏第 N 行（0..2）
    0x03 + 18 字符        左屏底部那一行
  字符串按 ASCII，长度不足补空格，超长截断。

用法：
  python bridge.py --list                 列出 HID 设备
  python bridge.py --demo                 循环推送演示内容（先验证链路）
  python bridge.py --watch todo.txt       把文件前三行推到右屏
  python bridge.py --clock                每 10 秒把时间推到右屏第一行
  python bridge.py --dry-run --demo       不连键盘，只打印将要发送的帧

依赖：pip install hidapi  （Windows 上包名是 hidapi，import 名是 hid）
"""

from __future__ import annotations

import argparse
import sys
import time

VID = 0x1D50          # ZMK 默认；如果你的键盘 VID 不同，改这里
PID = 0x615E
USAGE_PAGE = 0xFF60
REPORT_LEN = 64

COLS = 15
ROWS = 3
SHORT = 18


# ----------------------------------------------------------------- 传输层
def open_device():
    import hid  # 延迟导入，--dry-run 时不需要装

    cands = [
        d for d in hid.enumerate(VID, PID)
        if d.get("usage_page") == USAGE_PAGE
    ]
    if not cands:
        cands = [d for d in hid.enumerate() if d.get("usage_page") == USAGE_PAGE]
    if not cands:
        raise SystemExit(
            "找不到 raw HID 设备（usage_page 0xFF60）。\n"
            "检查：键盘是否插 USB、固件是否包含 raw_hid_adapter、"
            "以及 CONFIG_RAW_HID_REPORT_SIZE 是否和这里一致。"
        )
    dev = hid.device()
    dev.open_path(cands[0]["path"])
    return dev


def write_report(dev, payload: bytes) -> None:
    frame = payload + b"\x00" * (REPORT_LEN - len(payload))
    if dev is None:
        return
    dev.write(frame)


# ----------------------------------------------------------------- 内容
def _fit(text: str, width: int) -> bytes:
    raw = text.encode("ascii", "replace")[:width]
    return raw.ljust(width, b" ")


def send_lines(dev, lines: list[str]) -> None:
    lines = (lines + ["", "", ""])[:ROWS]
    body = b"".join(_fit(l, COLS) for l in lines)
    write_report(dev, bytes([0x01]) + body)


def send_line(dev, row: int, text: str) -> None:
    write_report(dev, bytes([0x02, row]) + _fit(text, COLS))


def send_short(dev, text: str) -> None:
    write_report(dev, bytes([0x03]) + _fit(text, SHORT))


# ----------------------------------------------------------------- 命令
def cmd_list(_args) -> None:
    try:
        import hid
    except ImportError:
        raise SystemExit("需要先安装：pip install hidapi")
    for d in hid.enumerate():
        if d.get("usage_page") == USAGE_PAGE:
            print(f"  {d['manufacturer_string']!r:24} {d['product_string']!r:24} "
                  f"vid=0x{d['vendor_id']:04x} pid=0x{d['product_id']:04x} path={d['path']}")


def cmd_demo(args) -> None:
    dev = None if args.dry_run else open_device()
    frames = [
        (["now playing", "Weird Fishes", "Radiohead"], "> music"),
        (["3 unread", "CI #431 green", "14:22"], "> 3 unread"),
    ]
    i = 0
    while True:
        lines, short = frames[i % len(frames)]
        send_lines(dev, lines)
        send_short(dev, short)
        print(f"[demo] {lines} / {short}")
        i += 1
        if args.frames and i >= args.frames:
            return
        time.sleep(args.interval)


def cmd_watch(args) -> None:
    dev = None if args.dry_run else open_device()
    path = args.watch
    i = 0
    while True:
        try:
            with open(path, encoding="utf-8") as f:
                lines = [l.rstrip("\n") for l in f if l.strip()][:ROWS]
        except FileNotFoundError:
            lines = ["no file", path]
        send_lines(dev, lines)
        print(f"[watch] {lines}")
        i += 1
        if args.frames and i >= args.frames:
            return
        time.sleep(args.interval)


def cmd_clock(args) -> None:
    dev = None if args.dry_run else open_device()
    i = 0
    while True:
        now = time.strftime("%H:%M")
        send_line(dev, 0, now)
        send_short(dev, f"clock {now}")
        print(f"[clock] {now}")
        i += 1
        if args.frames and i >= args.frames:
            return
        time.sleep(args.interval)


def main() -> None:
    p = argparse.ArgumentParser(description="Velvet46 屏幕内容网关")
    p.add_argument("--list", action="store_true", help="列出 HID 设备")
    p.add_argument("--demo", action="store_true", help="循环演示内容")
    p.add_argument("--watch", metavar="FILE", help="把文件前三行推到右屏")
    p.add_argument("--clock", action="store_true", help="把时间推到右屏第一行")
    p.add_argument("--dry-run", action="store_true", help="不连键盘，只打印")
    p.add_argument("--frames", type=int, default=0, help="推送多少帧后退出（0=一直跑）")
    p.add_argument("--interval", type=float, default=5.0, help="两帧间隔秒数")
    args = p.parse_args()

    if args.list:
        cmd_list(args)
    elif args.watch:
        cmd_watch(args)
    elif args.clock:
        cmd_clock(args)
    elif args.demo:
        cmd_demo(args)
    else:
        p.print_help()
        sys.exit(1)


if __name__ == "__main__":
    main()
