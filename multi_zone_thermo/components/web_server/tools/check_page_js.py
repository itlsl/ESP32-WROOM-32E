#!/usr/bin/env python3
"""检查 web_server 各页面内嵌 JS 的语法。

页面里的 JS 是用 C 字符串拼出来的，编译器不管 JS 的语法，
拼错一个分号编译照样通过，运行时整段 script 不执行 ——
表现是「按钮点了没反应」，而且服务端日志里连请求都没有。

本脚本从 web_server.c 里把每个页面变量的字符串拼出来，
抽出 <script> 段，交给 node --check 逐段验语法。

用法：
    python3 tools/check_page_js.py          # 检查源码里的页面
    python3 tools/check_page_js.py --live   # 顺带检查设备实际返回的页面

依赖 node（node --check）。没装 node 就跳过 node 那步，只做拼接检查。
"""

import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "..", "web_server.c")

DEVICE = os.environ.get("MZT_DEVICE", "http://192.0.2.13")

# 页面里要验的路径（--live 时用）
LIVE_PAGES = ["/", "/login", "/password", "/settings", "/debug",
              "/zones", "/hyst", "/timer", "/aliyun", "/ota", "/llm"]


def unquote(lit):
    """把 C 字符串字面量的内容还原出来。"""
    return (lit.replace('\\"', '"').replace("\\'", "'")
               .replace('\\n', '\n').replace('\\t', '\t').replace('\\\\', '\\'))


def strip_comments(src):
    """去掉块注释。行注释不动 —— 字符串里的 '//'（如 http://）不能删。"""
    return re.sub(r'/\*.*?\*/', '', src, flags=re.S)


def scan_body(src, start, terminator):
    """从 start 开始扫描 C 字符串字面量序列，直到遇到字符串外的 terminator。

    字符串外的字符原样保留（宏名、空白都留着）。
    返回 (body, 结束位置)。
    """
    i = start
    out = []
    in_str = False
    while i < len(src):
        ch = src[i]
        if in_str:
            out.append(ch)
            if ch == '\\' and i + 1 < len(src):
                out.append(src[i + 1])
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            out.append(ch)
            i += 1
            continue
        if ch == terminator:
            return ''.join(out), i + 1
        out.append(ch)
        i += 1
    return ''.join(out), i


def collect_defines(src):
    """#define 宏的字符串内容。宏可以跨行续行，以字符串外的换行结束。"""
    defs = {}
    for m in re.finditer(r'^[ \t]*#define[ \t]+(\w+)', src, re.M):
        body, _ = scan_body(src, m.end(), '\n')
        parts = re.findall(r'"((?:[^"\\]|\\.)*)"', body)
        if parts:
            defs[m.group(1)] = parts
    return defs


def expand(defs, name, depth=0):
    """把宏引用展开成实际文本。"""
    if depth > 5 or name not in defs:
        return ""
    text = ''.join(unquote(p) for p in defs[name])
    for key in list(defs):
        if key != name and re.search(r'\b' + key + r'\b', text):
            text = re.sub(r'\b' + key + r'\b',
                          lambda _m: expand(defs, key, depth + 1), text)
    return text


def collect_pages(src):
    """页面变量：static const char *NAME = "..." ;"""
    defs = collect_defines(src)
    pages = {}
    for m in re.finditer(r'static\s+const\s+char\s*\*\s*(\w+)\s*=', src):
        body, _ = scan_body(src, m.end(), ';')
        parts = []
        for tok in re.finditer(r'"((?:[^"\\]|\\.)*)"|\b([A-Z][A-Z0-9_]{2,})\b', body):
            if tok.group(1) is not None:
                parts.append(unquote(tok.group(1)))
            else:
                parts.append(expand(defs, tok.group(2)))
        pages[m.group(1)] = ''.join(parts)
    return pages


def node_check(script, label, errors):
    """把一段 JS 丢给 node --check。"""
    with tempfile.NamedTemporaryFile("w", suffix=".js", delete=False,
                                     encoding="utf-8") as f:
        f.write(script)
        path = f.name
    try:
        r = subprocess.run(["node", "--check", path],
                           capture_output=True, text=True)
        if r.returncode != 0:
            msg = next((l.strip() for l in r.stderr.splitlines() if "Error" in l),
                       "语法错误")
            errors.append(f"❌ {label}: {msg}")
            return False
    except FileNotFoundError:
        print("（未找到 node，跳过 JS 语法检查）")
        return True
    finally:
        os.unlink(path)
    return True


def check_scripts(name, html, errors):
    scripts = re.findall(r'<script>(.*?)</script>', html, re.S)
    for i, s in enumerate(scripts):
        node_check(s, f"{name} (script#{i})", errors)
    return len(scripts)


def check_live(errors):
    """检查设备实际吐出来的页面。"""
    import urllib.request
    import http.cookiejar

    cj = http.cookiejar.CookieJar()
    opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(cj))

    login = urllib.request.Request(
        DEVICE + "/login", data=b"u=admin&p=123456",
        headers={"Content-Type": "application/x-www-form-urlencoded"})
    try:
        opener.open(login, timeout=8).read()
    except Exception as e:
        errors.append(f"❌ 登录设备失败（{DEVICE}）：{e}")
        return

    for path in LIVE_PAGES:
        try:
            html = opener.open(DEVICE + path, timeout=8).read().decode("utf-8", "replace")
        except Exception as e:
            errors.append(f"❌ {path} 抓取失败：{e}")
            continue
        n = check_scripts(f"设备 {path}", html, errors)
        flag = "❌" if any(path in e for e in errors) else "✅"
        print(f"  {flag} {path}  {len(html)} 字节, {n} 段脚本")


def main():
    live = "--live" in sys.argv
    errors = []

    print("检查源码里的页面：")
    pages = collect_pages(strip_comments(open(SRC, encoding="utf-8").read()))
    total = 0
    for name, html in sorted(pages.items()):
        if "<script" not in html:
            print(f"  -  {name}  （无脚本）")
            continue
        n = check_scripts(name, html, errors)
        total += n
        flag = "❌" if any(name in e for e in errors) else "✅"
        print(f"  {flag} {name}  {n} 段脚本")
    print(f"共 {total} 段脚本")

    if live:
        print("\n检查设备实际返回的页面：")
        check_live(errors)

    if errors:
        print("\n发现问题：")
        for e in errors:
            print("  " + e)
        return 1
    print("\n✅ 全部通过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
