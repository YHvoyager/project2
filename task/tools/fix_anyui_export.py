#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
AnyUI 导出后处理 —— 每次从 AnyUI 导出到 task/ 之后跑一次。

用法（任意目录都行）：
    python task/tools/fix_anyui_export.py

它修两件 AnyUI 生成器固定会犯的事：

1) "\\uXXXX" → 八进制 UTF-8 字节转义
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

UCN = re.compile(r"\\u([0-9a-fA-F]{4})")
# 成员名在参数位置出现但前面没有 "screen_0." 的情况
BARE_MEMBER = re.compile(r"(?<![\w.])(text_area_\d+|keyboard_\d+|label_\d+|"
                         r"bar_\d+|switch_\d+|button_\d+|container_\d+)(?=\s*[,)])")


def ucn_to_octal(text):
    """\\u6e29 → \\346\\270\\251（UTF-8 八进制）"""
    def conv(m):
        return "".join("\\%03o" % b for b in chr(int(m.group(1), 16)).encode("utf-8"))
    return UCN.sub(conv, text)


def fix_bare_members(text):
    """text_area_63) → screen_0.text_area_63)"""
    def conv(m):
        name = m.group(1)
        # 只修那些真的在 screen_0_struct 里的成员：定义行本身是 "screen_0.xxx = ..."
        return "screen_0." + name
    return BARE_MEMBER.sub(conv, text)


def patch_file(path):
    with open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
        src = f.read()

    out = ucn_to_octal(src)
    n_ucn = len(UCN.findall(src))

    n_bare = len(BARE_MEMBER.findall(out))
    if n_bare:
        out = fix_bare_members(out)

    if out != src:
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write(out)
        return n_ucn, n_bare
    return 0, 0


def main():
    total_u = total_b = 0
    for d in UI_DIRS:
        if not os.path.isdir(d):
            continue
        for name in sorted(os.listdir(d)):
            if not name.endswith((".c", ".h")):
                continue
            p = os.path.join(d, name)
            u, b = patch_file(p)
            if u or b:
                print("  %-24s UCN %-3d 裸名 %d" % (name, u, b))
            total_u += u
            total_b += b

    print("总计: UCN 转换 %d 处, 补前缀 %d 处" % (total_u, total_b))
    if not total_u and not total_b:
        print("没有需要修的东西（已经是干净的）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
