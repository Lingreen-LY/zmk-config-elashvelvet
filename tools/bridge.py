#!/usr/bin/env python3
"""bridge.py —— 电脑往 Velvet46 屏幕上推内容的网关

键盘侧（split_view 模块）约定：
  report 64 字节（前面再带一个 report_id=0），第一个字节是命令
    0x01 + 3x15 字符      整屏：左屏三行
    0x02 + 行号 + 15 字符 单行：左屏第 N 行（0..2）
    0x03 + 18 字符        右屏底部那一行（状态屏）
  字符串按 ASCII，长度不足补空格，超长截断。

常用：
  python bridge.py --list
  python bridge.py --text "now playing|Weird Fishes|Radiohead" --short "> music"
  python bridge.py --line 1 "3 unread"
  python bridge.py --clock
  python bridge.py --watch todo.txt
  python bridge.py --demo
  python bridge.py --dry-run --text "a|b|c"

依赖：pip install hidapi  （Windows 包名 hidapi，import 名是 hid）
"""

from __future__ import annotations

import argparse
import sys
import time

VID = 0x1D50          # ZMK 默认；不一致就用 --list 看一眼
PID = 0x615E
USAGE_PAGE = 0xFF60
REPORT_LEN = 64

COLS = 15
ROWS = 3
SHORT = 18


# ----------------------------------------------------------------- 传输层
def open_device(args):
    import hid  # 延迟导入，--dry-run 时不需要装

    cands = [d for d in hid.enumerate(args.vid, args.pid) if d.get("usage_page") == USAGE_PAGE]
    if not cands:
        cands = [d for d in hid.enumerate() if d.get("usage_page") == USAGE_PAGE]
    if not cands:
        raise SystemExit(
            "找不到 raw HID 设备（usage_page 0xFF60）。\n"
            "检查：键盘是否插 USB、固件是否含 raw_hid_adapter、"
            "以及 CONFIG_RAW_HID_REPORT_SIZE 是否为 64。"
        )
    dev = hid.device()
    dev.open_path(cands[0]["path"])
    return dev


def write_report(dev, payload: bytes, with_report_id: bool = True) -> None:
    body = payload + b"\x00" * (REPORT_LEN - len(payload))
    frame = (b"\x00" + body) if with_report_id else body
    if dev is not None:
        dev.write(frame)


# ----------------------------------------------------------------- 内容
def _fit(text: str, width: int) -> bytes:
    raw = text.encode("ascii", "replace")[:width]
    return raw.ljust(width, b" ")


def send_lines(dev, lines: list[str], rid=True) -> None:
    lines = (lines + ["", "", ""])[:ROWS]
    body = b"".join(_fit(l, COLS) for l in lines)
    write_report(dev, bytes([0x01]) + body, rid)


def send_line(dev, row: int, text: str, rid=True) -> None:
    write_report(dev, bytes([0x02, row]) + _fit(text, COLS), rid)


def send_short(dev, text: str, rid=True) -> None:
    write_report(dev, bytes([0x03]) + _fit(text, SHORT), rid)


# ----------------------------------------------------------------- 命令
def cmd_list(args) -> None:
    try:
        import hid
    except ImportError:
        raise SystemExit("需要先安装：pip install hidapi")
    found = False
    for d in hid.enumerate():
        if d.get("usage_page") == USAGE_PAGE:
            found = True
            print(f"  {d['manufacturer_string']!r} / {d['product_string']!r}  "
                  f"vid=0x{d['vendor_id']:04x} pid=0x{d['product_id']:04x}")
    if not found:
        print("（没找到 usage_page=0xFF60 的设备）")


def cmd_send(args) -> None:
    dev = None if args.dry_run else open_device(args)
    rid = not args.no_report_id

    if args.text is not None:
        lines = args.text.split("|")
        send_lines(dev, lines, rid)
        print(f"[text] {lines}")
    for row in (0, 1, 2):
        value = getattr(args, f"line{row}")
        if value is not None:
            send_line(dev, row, value, rid)
            print(f"[line{row}] {value}")
    if args.short is not None:
        send_short(dev, args.short, rid)
        print(f"[short] {args.short}")


def cmd_demo(args) -> None:
    dev = None if args.dry_run else open_device(args)
    rid = not args.no_report_id
    frames = [
        (["now playing", "Weird Fishes", "Radiohead"], "> music"),
        (["3 unread", "CI #431 green", "14:22"], "> 3 unread"),
    ]
    i = 0
    while True:
        lines, short = frames[i % len(frames)]
        send_lines(dev, lines, rid)
        send_short(dev, short, rid)
        print(f"[demo] {lines} / {short}")
        i += 1
        if args.frames and i >= args.frames:
            return
        time.sleep(args.interval)


def cmd_watch(args) -> None:
    dev = None if args.dry_run else open_device(args)
    rid = not args.no_report_id
    i = 0
    while True:
        try:
            with open(args.watch, encoding="utf-8") as f:
                lines = [l.rstrip("\n") for l in f if l.strip()][:ROWS]
        except FileNotFoundError:
            lines = ["no file", args.watch]
        send_lines(dev, lines, rid)
        lines_ascii = [l.encode("ascii", "replace").decode()[:COLS] for l in lines]
        print(f"[watch] {lines_ascii}")
        i += 1
        if args.frames and i >= args.frames:
            return
        time.sleep(args.interval)


def cmd_clock(args) -> None:
    dev = None if args.dry_run else open_device(args)
    rid = not args.no_report_id
    i = 0
    while True:
        now = time.strftime("%H:%M")
        send_line(dev, 0, now, rid)
        send_short(dev, f"clock {now}", rid)
        print(f"[clock] {now}")
        i += 1
        if args.frames and i >= args.frames:
            return
        time.sleep(args.interval)


def main() -> None:
    p = argparse.ArgumentParser(description="Velvet46 屏幕内容网关")
    p.add_argument("--list", action="store_true", help="列出 HID 设备")
    p.add_argument("--demo", action="store_true", help="循环演示内容")
    p.add_argument("--watch", metavar="FILE", help="把文件前三行推到左屏")
    p.add_argument("--clock", action="store_true", help="把时间推到左屏第一行")
    p.add_argument("--text", metavar="A|B|C", help="一次写三行，用 | 分隔")
    p.add_argument("--line0", metavar="TEXT", help="只写左屏第 1 行")
    p.add_argument("--line1", metavar="TEXT", help="只写左屏第 2 行")
    p.add_argument("--line2", metavar="TEXT", help="只写左屏第 3 行")
    p.add_argument("--short", metavar="TEXT", help="右屏底部那一行")
    p.add_argument("--dry-run", action="store_true", help="不连键盘，只打印")
    p.add_argument("--no-report-id", action="store_true",
                   help="不发送 report_id=0 前缀（默认发送，Windows 必须）")
    p.add_argument("--vid", type=lambda x: int(x, 0), default=VID)
    p.add_argument("--pid", type=lambda x: int(x, 0), default=PID)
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
    elif any([args.text is not None, args.short is not None,
              args.line0 is not None, args.line1 is not None, args.line2 is not None]):
        cmd_send(args)
    else:
        p.print_help()
        sys.exit(1)


if __name__ == "__main__":
    main()
