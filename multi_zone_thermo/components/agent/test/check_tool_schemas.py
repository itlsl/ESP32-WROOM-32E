#!/usr/bin/env python3
"""校验 tools.c 里手写的工具 schema 拼出来是不是合法 JSON。

为什么要有这个：schema 是 C 字面量折行拼的，续行开头少写一个 \\" ，
运行时串就变成 `"description":zone:0…`（值没引号）。设备端
tools_schemas_valid() 判不过会**把全部工具整体丢掉**，模型只剩一句
「当前未提供任务创建工具」可说 —— 表现像模型不听话，实际是请求里没工具。

设备端的校验只会「丢掉工具」，不会让请求失败，所以这个错在设备上很难查；
在主机上先把 7 张 schema 解一遍最省事。

用法：python3 components/agent/test/check_tool_schemas.py
"""
import json
import pathlib
import re
import sys

SRC = pathlib.Path(__file__).resolve().parent.parent / "tools.c"

LITERAL = r'"(?:[^"\\]|\\.)*"'
BLOCK = r"\.parameters\s*=\s*((?:" + LITERAL + r"\s*)+)"
NAME = r'\.name\s*=\s*"([^"]+)"'


def main() -> int:
    src = SRC.read_text(encoding="utf-8")
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)  # 注释里的引号会干扰提取
    blocks = re.findall(BLOCK, src)
    names = re.findall(NAME, src)

    if not blocks:
        print("没找到任何 schema —— tools.c 的写法变了？")
        return 1

    bad = 0
    for i, block in enumerate(blocks):
        text = "".join(json.loads(m) for m in re.findall(LITERAL, block))
        name = names[i] if i < len(names) else f"#{i}"
        try:
            schema = json.loads(text)
        except json.JSONDecodeError as e:
            bad += 1
            print(f"  ✗ {name}: {e}\n      {text}")
            continue
        if schema.get("type") != "object":
            bad += 1
            print(f"  ✗ {name}: 顶层 type 不是 object")
            continue
        print(f"  ✓ {name:16s} {len(text):4d} 字节  必填={schema.get('required')}")

    print(f"共 {len(blocks)} 张 schema，不合法 {bad} 张")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
