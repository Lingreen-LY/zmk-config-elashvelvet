#!/usr/bin/env python3
"""Velvet46 AutoShift 工具：给 ZMK keymap 加 &as hold-tap 并把 &kp 包成 &as。

用法:
    python tools/autoshift.py config/velvet.keymap            # 只看会改什么（dry-run）
    python tools/autoshift.py config/velvet.keymap --write    # 写回
    python tools/autoshift.py other.keymap --write            # 处理 Studio 导出的 keymap

做的事:
  1. scaffold: 补上
         #define AS(kc) &as LS(kc) kc
         as: auto_shift { ... }
  2. wrap: 只改 keymap { } 里的 bindings，把范围内键位的 &kp X 换成 &as LS(X) X。
     已经包过的不会重复包；层里的 &trans / &mo / &kp SPACE 等一律不动。
"""

from __future__ import annotations

import argparse
import re
import sys

# 26 字母 + 10 数字 + 标点：` - = [ ] \ ; ' , . /
AS_KEYS = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ")
AS_KEYS |= {f"N{i}" for i in range(10)}
AS_KEYS |= {f"NUMBER_{i}" for i in range(10)}
AS_KEYS |= {
    "GRAVE", "MINUS", "EQUAL",
    "LEFT_BRACKET", "RIGHT_BRACKET",
    "BSLH", "SEMI", "APOS", "COMMA", "PERIOD", "SLASH",
}

MACRO_LINE = "#define AS(kc) &as LS(kc) kc"

BEHAVIOR_BLOCK = """\
        as: auto_shift {
            compatible = "zmk,behavior-hold-tap";
            label = "AUTO_SHIFT";
            #binding-cells = <2>;
            tapping-term-ms = <175>;
            require-prior-idle-ms = <100>;
            flavor = "tap-preferred";
            bindings = <&kp>, <&kp>;
        };
"""


def brace_match(text: str, open_idx: int) -> int:
    """从 `{` 的位置向后找配对的 `}`，返回其下标。"""
    depth = 0
    for i in range(open_idx, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return i
    raise SystemExit("花括号不配对")


def find_block(text: str, header_re: str) -> tuple[int, int] | None:
    """找到 header 后面那个块，返回 (开括号位置, 闭括号位置)。没有返回 None。"""
    m = re.search(header_re, text)
    if not m:
        return None
    open_idx = text.index("{", m.start())
    return open_idx, brace_match(text, open_idx)


def line_start(text: str, idx: int) -> int:
    return text.rfind("\n", 0, idx) + 1


def scaffold(text: str) -> str:
    changed = False

    if MACRO_LINE not in text:
        includes = list(re.finditer(r"^#include .*$", text, re.M))
        if includes:
            pos = includes[-1].end()
            text = text[:pos] + "\n\n" + MACRO_LINE + text[pos:]
        else:
            text = MACRO_LINE + "\n\n" + text
        changed = True

    if "as: auto_shift" not in text:
        behaviors = find_block(text, r"\bbehaviors\s*\{")
        if behaviors:
            insert_at = line_start(text, behaviors[1])
            text = text[:insert_at] + BEHAVIOR_BLOCK + text[insert_at:]
        else:
            root = find_block(text, r"^\s*/\s*\{")
            if not root:
                raise SystemExit("没找到 / { 根节点，无法插入 behaviors")
            insert_at = line_start(text, root[1])
            snippet = "    behaviors {\n" + BEHAVIOR_BLOCK + "    };\n"
            text = text[:insert_at] + snippet + text[insert_at:]
        changed = True

    return text if changed else text


def wrap_bindings(text: str) -> tuple[str, int]:
    keymap = find_block(text, r"\bkeymap\s*\{")
    if not keymap:
        raise SystemExit("没找到 keymap { } 块")
    head, body, tail = text[: keymap[0]], text[keymap[0]: keymap[1]], text[keymap[1]:]

    count = 0

    def repl(m: re.Match) -> str:
        nonlocal count
        key = m.group(1)
        if key not in AS_KEYS:
            return m.group(0)
        count += 1
        return f"&as LS({key}) {key}"

    body = re.sub(r"&kp\s+([A-Za-z0-9_]+)\b", repl, body)
    return head + body + tail, count


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("--write", action="store_true")
    args = ap.parse_args()

    with open(args.file, encoding="utf-8") as f:
        original = f.read()

    text = scaffold(original)
    text, count = wrap_bindings(text)

    print(f"{args.file}")
    print(f"  scaffold: {'已补齐' if text != original else '无需改动'}")
    print(f"  wrap: {count} 个键 -> &as LS(x) x")
    if not args.write:
        print("  (dry-run，加 --write 才写回)")
        return 0

    with open(args.file, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print("  已写回")
    return 0


if __name__ == "__main__":
    sys.exit(main())
