#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""往中文子集字库追加汉字，并重新生成 lv_font_font_zh_16.c。

为什么需要它：AnyUI 导出的界面中文是子集字库（目前 336 字），
没有的字在屏幕上就是方块。加一句新中文，就得把字补进字库再重新生成。

用法（任意目录都行）：
    python task/tools/gen_font_zh.py 功扫描
    python task/tools/gen_font_zh.py            # 不带参数 = 只按现有列表重生成

原理：lv_font_font_zh_16.c 的文件头注释里记着当初的生成命令，
      里面有完整的 --symbols 列表。脚本把它扒出来、追加新字，
      再用同样的参数跑 lv_font_conv，所以除了字符集之外一切都和原来一致。

⚠ 生成后必须 Rebuild（不是 Build）：字体有 300KB+，增量编译会漏。
"""

import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TASK = os.path.dirname(HERE)
ROOT = os.path.dirname(TASK)

FONT_C = os.path.join(TASK, "Core", "Src", "UI", "fonts", "lv_font_font_zh_16.c")
OTF = os.path.join(ROOT, "downloads", "NotoSansSC-Regular.otf")
WORK = os.path.join(TASK, "tools", "_fontgen")

# 与原始生成命令保持一致，别改这些参数，否则字模宽度/高度会跟旧字不一致
LV_FONT_CONV_ARGS = [
    "--size", "16",
    "--bpp", "4",
    "--format", "lvgl",
    "--lv-include", "lvgl.h",
    "-r", "0x20-0x7f",
    "--no-compress",
    "--force-fast-kern-format",
]


def read_symbols(path):
    """从现有 .c 的头部注释里扒出 --symbols 后面的字符串，保留原顺序。"""
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        head = f.read(8192)  # 生成命令只在文件头
    m = re.search(r"--symbols ([^ ]+)", head)
    if not m:
        raise SystemExit("[x] 现有字体里找不到 --symbols 记录，无法续用字符集")
    return m.group(1)


def main(argv):
    if not os.path.isfile(FONT_C):
        raise SystemExit("[x] 找不到 %s" % FONT_C)
    if not os.path.isfile(OTF):
        raise SystemExit("[x] 找不到源字体 %s（见 downloads/）" % OTF)

    syms = read_symbols(FONT_C)
    add = "".join(argv)
    added = []
    for ch in add:
        if ch not in syms:
            syms += ch
            added.append(ch)

    if added:
        print("[+] 新增字符: %s" % " ".join(added))
    else:
        print("[i] 没有新增字符，按现有列表重生成")

    os.makedirs(WORK, exist_ok=True)
    shutil.copyfile(OTF, os.path.join(WORK, "Noto.otf"))

    cmd = (["npx", "--yes", "lv_font_conv",
            "--font", "Noto.otf"] + LV_FONT_CONV_ARGS +
           ["--symbols", syms,
            "-o", "lv_font_font_zh_16.c"])
    print("[*] 正在生成（首次会下载 lv_font_conv，约十几秒）...")

    r = subprocess.run(cmd, cwd=WORK, shell=(os.name == "nt"))
    if r.returncode != 0:
        raise SystemExit("[x] lv_font_conv 失败，退出码 %d" % r.returncode)

    out = os.path.join(WORK, "lv_font_font_zh_16.c")
    if not os.path.isfile(out):
        raise SystemExit("[x] 没生成出文件")

    # 保险：确认变量名对得上，否则整个工程链接会找不到 lv_font_font_zh_16
    with open(out, "r", encoding="utf-8", errors="replace") as f:
        body = f.read()
    if "lv_font_t lv_font_font_zh_16 =" not in body:
        raise SystemExit("[x] 生成的文件里没有 lv_font_font_zh_16 定义，先别覆盖")

    shutil.copyfile(out, FONT_C)
    print("[ok] 字符数 %d，已写入 %s" % (len(syms), FONT_C))
    print("[!] 回 Keil 做 Rebuild（不是 Build）")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
