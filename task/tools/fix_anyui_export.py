#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
AnyUI 导出后处理 —— 每次从 AnyUI 导出到 task/ 之后跑一次。

用法（任意目录都行）：
    python task/tools/fix_anyui_export.py

它修三件 AnyUI 生成器固定会犯的事：

1) "\\uXXXX" → 八进制 UTF-8 字节转义（**只改字符串里的，不动注释**）
   AC5（ARMCC 5）不支持 C11 的 universal character name，会把 "\\u6e29"
   转成 UCS-2/本机码（0x6E 0x29 这种两字节），而 LVGL 的 label 只认 UTF-8，
   解码失败 → 缺字形 → LV_USE_FONT_PLACEHOLDER 画出满屏方框。
   旧版 AnyUI 导出的是八进制形式 "\\346\\270\\251"（= E6 B8 A9 = 温），
   这个写法跟编译器无关，永远是 UTF-8，所以能正常显示。
   注意：字体文件本身没问题，别去改 lv_conf 或重新做字库。

2) lv_keyboard_set_textarea(..., text_area_63) 漏 screen_0. 前缀
   生成器自己会在文件头打一行
     // FATAL: Widget "text_area_63" is referenced without its screen qualifier
   但代码照样生成错的，编译报 identifier "text_area_63" is undefined。

3) #include "setup_ui.h" → #include "UI/setup_ui.h"
   AnyUI 导出时按"同目录"写 include，但 Keil 的 IncludePath 只有 ../Core/Inc，
   工程里必须带 UI/ 前缀，否则编译找不到头文件。
"""

import os
import re
import sys

# 脚本在 task/tools/ 下，UI 源码在 task/Core/{Src,Inc}/UI/
HERE = os.path.dirname(os.path.abspath(__file__))
TASK = os.path.dirname(HERE)
UI_DIRS = [
    os.path.join(TASK, "Core", "Src", "UI"),
    os.path.join(TASK, "Core", "Inc", "UI"),
]

# 成员名在参数位置出现但前面没有 "screen_0." 的情况
BARE_MEMBER = re.compile(r"(?<![\w.])(text_area_\d+|keyboard_\d+|label_\d+|"
                         r"bar_\d+|switch_\d+|button_\d+|container_\d+)(?=\s*[,)])")

INCLUDE_FIX = re.compile(
    r'#include "(setup_ui|setup_screen_0|styles|utils|custom_event|status_bar)\.h"')

UCN_HEAD = re.compile(r"[0-9a-fA-F]{4}$")


def ucn_to_octal(text):
    """只处理字符串字面量里的 \\uXXXX，注释里的原样保留。

    \\u6e29 → \\346\\270\\251（UTF-8 八进制）
    """
    out = []
    i = 0
    n = len(text)
    in_str = False
    count = 0

    while i < n:
        c = text[i]

        # 字符串内部遇到反斜杠：先看是不是 \uXXXX
        if in_str and c == "\\" and i + 1 < n:
            if (text[i + 1] == "u" and i + 6 <= n
                    and UCN_HEAD.match(text[i + 2:i + 6])):
                cp = int(text[i + 2:i + 6], 16)
                out.append("".join("\\%03o" % b
                                   for b in chr(cp).encode("utf-8")))
                count += 1
                i += 6
                continue
            # 其他转义（\\、\"、\n ...）原样成对拷贝
            out.append(text[i:i + 2])
            i += 2
            continue

        if c == '"':
            in_str = not in_str

        out.append(c)
        i += 1

    return "".join(out), count


def fix_bare_members(text):
    """text_area_63) → screen_0.text_area_63)"""
    def conv(m):
        return "screen_0." + m.group(1)
    return BARE_MEMBER.sub(conv, text)


def fix_includes(text):
    """#include "setup_ui.h" → #include "UI/setup_ui.h"（已经是 UI/ 开头的不动）"""
    def conv(m):
        return '#include "UI/%s.h"' % m.group(1)
    return INCLUDE_FIX.sub(conv, text)


def patch_file(path):
    with open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
        src = f.read()

    out, n_ucn = ucn_to_octal(src)

    n_bare = len(BARE_MEMBER.findall(out))
    if n_bare:
        out = fix_bare_members(out)

    n_inc = len(INCLUDE_FIX.findall(out))
    if n_inc:
        out = fix_includes(out)

    if out != src:
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write(out)
        return n_ucn, n_bare, n_inc
    return 0, 0, 0


def main():
    total_u = total_b = total_i = 0
    for d in UI_DIRS:
        if not os.path.isdir(d):
            continue
        for name in sorted(os.listdir(d)):
            if not name.endswith((".c", ".h")):
                continue
            u, b, inc = patch_file(os.path.join(d, name))
            if u or b or inc:
                print("  %-24s UCN %-3d 裸名 %-2d include %d" % (name, u, b, inc))
            total_u += u
            total_b += b
            total_i += inc

    print("总计: UCN %d 处, 补前缀 %d 处, include %d 处"
          % (total_u, total_b, total_i))
    if not total_u and not total_b and not total_i:
        print("没有需要修的东西（已经是干净的）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
