#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
AnyUI 导出同步脚本
==================
把 C:\\Users\\86185\\Desktop\\anyui_test1 里导出的界面代码，同步到 Keil 工程 task/Core/{Src,Inc}/UI，
并把新出现的 .c/.h 自动加进工程文件（UI 组）。

用法：
    双击 sync_anyui.bat，或命令行 python sync_anyui.py

注意：
    - 只拷 generated/ 和 custom/ 下的 .c/.h，跳过 main.c（那是 PC 模拟器入口）
    - custom_event.c 里的手写代码由 AnyUI 的 anyui:preserve 标记保护，
      但【只在 anyui_test1 那边编辑才安全】——在工程副本里改会被本脚本覆盖
    - 业务逻辑建议写在 Core/Src/APP/app_logic.c（AnyUI 和本脚本都不会碰它）
"""
import glob
import os
import re
import shutil
import sys

try:
    sys.stdout.reconfigure(encoding="utf-8")
except Exception:
    pass

SRC = r"C:\Users\86185\Desktop\anyui_test1"
# 脚本就在工程的 task/ 目录下，跟着工程走，避免复制工程后仍同步到旧路径
DST = os.path.dirname(os.path.abspath(__file__))
PROJ = os.path.join(DST, "MDK-ARM", "FreeRTOS_F407VET6.uvprojx")

DST_C = os.path.join(DST, "Core", "Src", "UI")
DST_H = os.path.join(DST, "Core", "Inc", "UI")

SKIP = {"main.c"}
GROUP_NAME = "UI"

# 工程里统一用 "UI/xxx.h" 形式引用界面头文件（Core/Inc 在 IncludePath 上）
UI_HEADER_RE = re.compile(
    r'#include "(setup_screen_\d+|setup_ui|styles|utils|custom_event)\.h"'
)

# AnyUI 把中文字符串导出成 "\u6e29\u5ea6" 这种 C 不认识的转义。
# ARMCC 5 实测：会吞掉反斜杠，字面变成 "u6e29u5ea6"（屏幕上就是这串字符）。
# 这里转成八进制 UTF-8 转义 "\346\270\251\345\272\246"，AC5 100% 认。
UESC_RE = re.compile(r'\\u([0-9a-fA-F]{4})')

# AnyUI 已知 bug：键盘绑定文本域时漏掉 screen_N. 前缀，直接编译失败
KB_BIND_RE = re.compile(
    r'(lv_keyboard_set_textarea\(\s*[^,]+,\s*)([A-Za-z_]\w*)(\s*\)\s*;)')


def _uesc_to_oct(m):
    cp = int(m.group(1), 16)
    if 0xD800 <= cp <= 0xDBFF:      # 代理对，原样留着（BMP 外的字）
        return m.group(0)
    return ''.join('\\%03o' % b for b in chr(cp).encode('utf-8'))


def normalize_includes(path):
    """导出文件的规范化：
    1. "xxx.h" → "UI/xxx.h"
    2. \\uXXXX → 八进制 UTF-8 转义（否则中文全是乱码）
    3. 补全 lv_keyboard_set_textarea 漏掉的 screen_N. 前缀
    """
    with open(path, "r", encoding="utf-8", newline="") as f:
        text = f.read()
    new = UI_HEADER_RE.sub(r'#include "UI/\1.h"', text)
    new = UESC_RE.sub(_uesc_to_oct, new)

    m = re.search(r'setup_screen_(\d+)\.c$', path)
    qual = 'screen_%s.' % m.group(1) if m else 'screen_0.'
    new = KB_BIND_RE.sub(
        lambda mm: mm.group(1) + qual + mm.group(2) + mm.group(3), new)

    if new != text:
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write(new)
        return True
    return False


def collect_pairs():
    """返回 [(源文件, 目标目录, 是否c文件)]"""
    pairs = []
    for sub in ("generated", "custom"):
        d = os.path.join(SRC, sub)
        if not os.path.isdir(d):
            continue
        for f in sorted(glob.glob(os.path.join(d, "*.c"))):
            if os.path.basename(f) in SKIP:
                continue
            pairs.append((f, DST_C, True))
        for f in sorted(glob.glob(os.path.join(d, "*.h"))):
            pairs.append((f, DST_H, False))
    return pairs


def sync_files():
    if not os.path.isdir(SRC):
        print("× 找不到源目录:", SRC)
        return [], [], 0
    if not os.path.isdir(DST_C):
        os.makedirs(DST_C)
    if not os.path.isdir(DST_H):
        os.makedirs(DST_H)

    new_c, new_h, updated = [], [], 0
    for src, dst_dir, is_c in collect_pairs():
        name = os.path.basename(src)
        target = os.path.join(dst_dir, name)
        if not os.path.exists(target):
            (new_c if is_c else new_h).append(name)
        shutil.copy2(src, target)
        normalize_includes(target)
        updated += 1
    return new_c, new_h, updated


def add_to_project(new_c, new_h):
    """把新文件插进 uvprojx 的 UI 组"""
    if not (new_c or new_h):
        return "没有新文件，工程文件未改动"

    if not os.path.isfile(PROJ):
        return "× 找不到工程文件: " + PROJ

    # Keil 正在运行时不要改工程文件
    try:
        import subprocess
        out = subprocess.run(["tasklist"], capture_output=True, text=True,
                             encoding="mbcs", errors="ignore").stdout
        if "UV4.exe" in out or "Keil" in out:
            return ("! Keil 正在运行，已跳过工程文件修改。\n"
                    "  请关闭 Keil 后重新运行本脚本，或手动把下列文件加入 UI 组：\n"
                    "  " + ", ".join(new_c + new_h))
    except Exception:
        pass

    with open(PROJ, "r", encoding="utf-8") as f:
        s = f.read()

    anchor = ("        <Group>\n"
              "          <GroupName>" + GROUP_NAME + "</GroupName>")
    if anchor not in s:
        return "× 工程里找不到 " + GROUP_NAME + " 组，请手动添加文件"

    body = ""
    for n in new_c:
        body += ("            <File>\n"
                 "              <FileName>" + n + "</FileName>\n"
                 "              <FileType>1</FileType>\n"
                 "              <FilePath>..\\Core\\Src\\UI\\" + n + "</FilePath>\n"
                 "            </File>\n")
    for n in new_h:
        body += ("            <File>\n"
                 "              <FileName>" + n + "</FileName>\n"
                 "              <FileType>5</FileType>\n"
                 "              <FilePath>..\\Core\\Inc\\UI\\" + n + "</FilePath>\n"
                 "            </File>\n")

    # 找该组内 </Files> 的位置并插入
    start = s.index(anchor)
    files_tag = "          </Files>"
    pos = s.find(files_tag, start)
    if pos == -1:
        return "× UI 组结构异常，找不到 </Files>"

    s = s[:pos] + body + s[pos:]
    with open(PROJ, "w", encoding="utf-8", newline="\r\n") as f:
        f.write(s)
    return "√ 已把 %d 个新文件加入工程 UI 组" % (len(new_c) + len(new_h))


def main():
    print("=" * 56)
    print("AnyUI 导出同步")
    print("  源:", SRC)
    print("  目标:", DST)
    print("=" * 56)

    new_c, new_h, n = sync_files()
    print("√ 已同步 %d 个文件" % n)
    if new_c:
        print("  新增 .c:", ", ".join(new_c))
    if new_h:
        print("  新增 .h:", ", ".join(new_h))

    msg = add_to_project(new_c, new_h)
    print(msg)

    print("-" * 56)
    print("下一步：Keil 里按 F7 编译 → 下载")
    print("提醒：业务逻辑写在 Core/Src/APP/app_logic.c，别写进 generated/")


if __name__ == "__main__":
    main()
    input("\n按回车退出...")
