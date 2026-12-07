#!/usr/bin/env python3
"""把 ZMK Studio 读出来的 keymap JSON 渲染回 .keymap 文本。

用法:
    python keymap_render.py <dump.json> <template.keymap> <out.keymap>

只替换 template 里每个 layer 的 bindings 块，其它（behaviors/combos/sensor-bindings）原样保留。
"""

from __future__ import annotations

import json
import re
import sys
from pathlib import Path

ZMK = Path(r"C:\Personal_Programs\外设\Velvet46\ws\zmk")
DT = ZMK / "app" / "include" / "dt-bindings" / "zmk"

# 物理键盘的行切分（和仓库里的排版一致）
ROWS = [12, 13, 13, 13, 10]

# 已知 behavior: Studio 的 display-name -> .keymap 里的节点名
BEHAVIOR_TOKENS = {
    "Key Press": "kp",
    "Momentary Layer": "mo",
    "Layer-Tap": "lt",
    "Mod-Tap": "mt",
    "Transparent": "trans",
    "None": "none",
    "Mouse Key Press": "mkp",
    "Bluetooth": "bt",
    "Output Selection": "out",
    "Bootloader": "bootloader",
    "Reset": "sys_reset",
    "Studio Unlock": "studio_unlock",
    "Caps Word": "caps_word",
    "Backlight": "bl",
    "Key Repeat": "key_repeat",
    "Key Toggle": "kt",
    "Sticky Key": "sk",
    "Sticky Layer": "sl",
    "To Layer": "to",
    "Toggle Layer": "tog",
    "Grave/Escape": "gresc",
    "Soft Off": "soft_off",
    "Sensor Rotate Key Press": "skp",
    "LTQ": "ltq",
    "rsr_vol": "rsr_vol",
    "rsr_trans": "rsr_trans",
    "AUTO_SHIFT": "as",
}

BT_CONST = {0: "BT_CLR", 1: "BT_NXT", 2: "BT_PRV", 3: "BT_SEL", 4: "BT_CLR_ALL", 5: "BT_DISC"}
# bt.h 里 BT_CLR/BT_NXT/BT_PRV/BT_CLR_ALL 本身就带一个 0（`#define BT_PRV BT_PRV_CMD 0`），
# 所以这些写成 `&bt BT_PRV`，不能再跟索引；只有 BT_SEL / BT_DISC 需要索引。
BT_NO_INDEX = {0, 1, 2, 4}
OUT_CONST = {0: "OUT_TOG", 1: "OUT_USB", 2: "OUT_BLE", 3: "OUT_NONE"}
MOUSE_BTN = {0x01: "LCLK", 0x02: "RCLK", 0x04: "MCLK", 0x08: "MB4", 0x10: "MB5"}

# 渲染时优先使用的名字（和仓库原来的写法保持一致，方便 diff）
PREFERRED_NAMES = [
    "ESC", "TAB", "CAPS", "LSHFT", "LCTRL", "LGUI", "LEFT_ALT", "SPACE", "ENTER",
    "BACKSPACE", "DELETE", "INSERT", "HOME", "END", "PAGE_UP", "PAGE_DOWN",
    "UP_ARROW", "DOWN_ARROW", "LEFT_ARROW", "RIGHT_ARROW",
    "GRAVE", "MINUS", "EQUAL", "LEFT_BRACKET", "RIGHT_BRACKET", "BSLH",
    "SEMI", "APOS", "COMMA", "PERIOD", "SLASH", "PIPE", "LEFT_BRACE", "RIGHT_BRACE",
    "TILDE", "PSCRN", "SCRLK", "PAUSE_BREAK", "APP",
] + [f"F{i}" for i in range(1, 13)] + [f"N{i}" for i in range(10)] + list("ABCDEFGHIJKLMNOPQRSTUVWXYZ")

MOD_WRAPPERS = [
    (0x01, "LC"),
    (0x02, "LS"),
    (0x04, "LA"),
    (0x08, "LG"),
    (0x10, "RC"),
    (0x20, "RS"),
    (0x40, "RA"),
    (0x80, "RG"),
]


def parse_defines(path: Path) -> dict[str, str]:
    """抓 `#define NAME VALUE`（VALUE 可能是别名 / 表达式 / ZMK_HID_USAGE(...)）。"""
    out = {}
    text = path.read_text(encoding="utf-8", errors="ignore")
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)  # 块注释
    text = re.sub(r"//[^\n]*", "", text)  # 行注释
    text = re.sub(r"\\\n", " ", text)  # 续行
    for m in re.finditer(r"^#define\s+([A-Za-z_][A-Za-z0-9_]*)\s+(.+?)\s*$", text, re.M):
        out[m.group(1)] = m.group(2).strip()
    return out


def build_names() -> dict[int, str]:
    pages = parse_defines(DT / "hid_usage_pages.h")
    usage = parse_defines(DT / "hid_usage.h")
    keys = parse_defines(DT / "keys.h")

    def resolve(expr: str, depth: int = 0) -> int | None:
        if depth > 8:
            return None
        expr = expr.strip()
        m = re.fullmatch(r"ZMK_HID_USAGE\(\s*([A-Za-z0-9_]+)\s*,\s*([A-Za-z0-9_]+)\s*\)", expr)
        if m:
            p = resolve(m.group(1), depth + 1)
            i = resolve(m.group(2), depth + 1)
            if p is None or i is None:
                return None
            return (p << 16) | i
        if re.fullmatch(r"0x[0-9A-Fa-f]+|\d+", expr):
            return int(expr, 0)
        if expr.startswith("(") and expr.endswith(")"):
            return resolve(expr[1:-1], depth + 1)
        if expr in pages:
            return resolve(pages[expr], depth + 1)
        if expr in usage:
            return resolve(usage[expr], depth + 1)
        # 形如 (MOD_LSFT | (keycode)) 的不处理（那是带参宏）
        if expr in keys:
            return resolve(keys[expr], depth + 1)
        return None

    table: dict[int, list[str]] = {}
    for name, expr in keys.items():
        if "(" in expr and "keycode" in expr:
            continue
        v = resolve(expr)
        if v is None or v <= 0:
            continue
        table.setdefault(v, []).append(name)
    for name, expr in usage.items():
        if not name.startswith("HID_USAGE_"):
            continue
        v = resolve(expr)
        if v is None:
            continue
        table.setdefault(v, []).append(name)

    def score(name: str) -> tuple[int, int]:
        return (name.count("_"), len(name))

    result = {v: sorted(names, key=score)[0] for v, names in table.items()}
    for name in PREFERRED_NAMES:
        expr = keys.get(name)
        if expr is None:
            continue
        v = resolve(expr)
        if v is not None:
            result[v] = name
    return result


def render_keycode(value: int, names: dict[int, str]) -> str:
    mods = (value >> 24) & 0xFF
    base = value & 0xFFFFFF
    name = names.get(base)
    if name is None:
        name = names.get(value, f"0x{value:08X}")
    for bit, wrap in MOD_WRAPPERS:
        if mods & bit:
            name = f"{wrap}({name})"
    return name


def render_binding(behavior: str, p1: int, p2: int, names: dict[int, str]) -> str:
    tok = BEHAVIOR_TOKENS.get(behavior)
    if tok is None:
        return f"&trans /* 未知 behavior: {behavior} p1={p1} p2={p2} */"
    if tok in ("trans", "none", "bootloader", "sys_reset", "studio_unlock", "caps_word",
               "key_repeat", "kt", "soft_off", "rsr_vol", "rsr_trans"):
        return f"&{tok}"
    if tok == "kp":
        return f"&kp {render_keycode(p1, names)}"
    if tok in ("mo", "to", "tog", "sl"):
        return f"&{tok} {p1}"
    if tok in ("lt", "ltq"):
        return f"&{tok} {p1} {render_keycode(p2, names)}"
    if tok == "mt":
        return f"&mt {render_keycode(p1, names)} {render_keycode(p2, names)}"
    if tok == "bt":
        name = BT_CONST.get(p1, str(p1))
        return f"&bt {name}" if p1 in BT_NO_INDEX else f"&bt {name} {p2}"
    if tok == "out":
        return f"&out {OUT_CONST.get(p1, str(p1))}"
    if tok == "mkp":
        btns = [MOUSE_BTN[b] for b in MOUSE_BTN if p1 & b]
        return "&mkp " + " ".join(btns) if btns else f"&mkp {p1}"
    if tok == "gresc":
        return f"&gresc {render_keycode(p1, names)}"
    if tok == "bl":
        return f"&bl {p1}"
    if tok == "sk":
        return f"&sk {render_keycode(p1, names)}"
    return f"&{tok} {p1} {p2}"


def layer_blocks(text: str) -> list[tuple[int, int]]:
    """返回 keymap { } 里每个 bindings = < ... >; 的 (起, 止) 位置。"""
    m = re.search(r"\bkeymap\s*\{", text)
    if not m:
        raise SystemExit("模板里没有 keymap { }")
    open_idx = text.index("{", m.start())
    depth = 0
    end = len(text)
    for i in range(open_idx, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                end = i
                break
    pat = re.compile(r"(?<![\w-])bindings\s*=\s*<.*?>;", re.S)
    return [(mm.start(), mm.end()) for mm in pat.finditer(text, open_idx, end)]


def main() -> int:
    dump_path, template_path, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
    dump = json.load(open(dump_path, encoding="utf-8"))
    names = build_names()

    tmpl = Path(template_path).read_text(encoding="utf-8")
    blocks = layer_blocks(tmpl)
    layers = dump["keymap"]["layers"]
    if len(blocks) != len(layers):
        print(f"层数不一致：模板 {len(blocks)} 个 bindings，dump {len(layers)} 层", file=sys.stderr)
        return 1

    pieces, last = [], 0
    for (start, end), layer in zip(blocks, layers):
        rendered = []
        idx = 0
        for row in ROWS:
            cells = []
            for b in layer["bindings"][idx: idx + row]:
                name = dump["behaviors"][str(b["behavior_id"])]["name"]
                cells.append(render_binding(name, b["param1"], b["param2"], names))
            idx += row
            rendered.append(" ".join(cells))
        body = "bindings = <\n" + "\n".join(rendered) + "\n            >;"
        pieces.append(tmpl[last:start])
        pieces.append(body)
        last = end
    pieces.append(tmpl[last:])
    Path(out_path).write_text("".join(pieces), encoding="utf-8", newline="\n")
    print(f"已渲染 {len(layers)} 层 -> {out_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
