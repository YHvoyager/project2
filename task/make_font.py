#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
LVGL 中文字体生成脚本
=====================
从思源黑体（NotoSansSC-Regular.otf）生成只含"用得到"的字的子集字体，
避免全量中文把 512KB Flash 塞爆。

字符来源 = 现有字体里已有的字 ∪ 工程 UI 源码里出现的中文 ∪ EXTRA 常用字

用法：
    python task/make_font.py            # 生成/更新字体
    python task/make_font.py --check    # 只看会收录多少字，不生成

改完 AnyUI 界面并同步后跑一次，缺字问题就没了。

注意：
    - 字体符号名必须是 lv_font_font_zh_16 —— AnyUI 导出的 setup_ui.h 里
      声明的是 extern lv_font_t lv_font_font_zh_16;（不带 const）
    - 生成后要 -r 全量重编，增量编译不会重编新文件
"""
import glob
import os
import re
import subprocess
import sys
from pathlib import Path

try:
    sys.stdout.reconfigure(encoding="utf-8")
except Exception:
    pass

TASK = Path(__file__).resolve().parent
PROJECT = TASK.parent

FONT_OTF = PROJECT / "downloads" / "NotoSansSC-Regular.otf"
OUT_C = TASK / "Core" / "Src" / "UI" / "fonts" / "lv_font_font_zh_16.c"
UI_SRC = TASK / "Core" / "Src" / "UI"

SIZE = 16
BPP = 4

# 现有字体之外的补充字（串口助手 / 温湿度监测场景的高频字）
EXTRA = (
    "发收清零换行联热点指令命令文本输按钮确认应答回复心跳重连超时等待忙空就绪"
    "初始配置参数选项帮说明调试下载复制粘贴删除编辑修改新建另存休眠屏幕音量电池"
    "压缩短延长范围默认警戒安全阶段进度剩余平均峰谷趋势柱折线饼例坐标刻度网格"
    "前景边框角阴影渐变单黑白红绿蓝黄橙紫灰粉青棕金银的是不了在有和人我他这那个"
    "上下来去到说就也都很大小多少加减打开始终端显示内容字符长度字节比特信道"
)


def chars_in_existing_font():
    """现有字体收录了哪些字符（从 glyph 注释解析）。"""
    if not OUT_C.is_file():
        return set()
    src = OUT_C.read_text(encoding="utf-8", errors="replace")
    out = set()
    for code in re.findall(r'/\* U\+([0-9A-Fa-f]{4,6}) ', src):
        try:
            out.add(chr(int(code, 16)))
        except ValueError:
            pass
    return out


def chars_in_ui():
    """UI 源码里的中文。同步脚本已把 \\uXXXX 转成 \\ooo 八进制。"""
    out = set()
    for f in glob.glob(str(UI_SRC / "*.c")):
        text = open(f, encoding="utf-8", errors="replace").read()
        # 八进制转义
        for m in re.finditer(r'(?:\\[0-7]{3})+', text):
            try:
                s = m.group(0).encode().decode("unicode_escape")
                out.update(s.encode("latin1").decode("utf-8"))
            except Exception:
                pass
        # 直接写在源码里的 UTF-8 中文（比如自己手写的字符串）
        out.update(re.findall(r'[\u4e00-\u9fff]', text))
    return out


def main():
    check_only = "--check" in sys.argv

    if not FONT_OTF.is_file():
        print("× 找不到字体源文件:", FONT_OTF)
        print("  下载地址: https://cdn.jsdelivr.net/gh/notofonts/noto-cjk@main/"
              "Sans/SubsetOTF/SC/NotoSansSC-Regular.otf")
        return 1

    old = chars_in_existing_font()
    ui = chars_in_ui()
    extra = set(EXTRA)
    allc = old | ui | extra

    cjk = sorted(c for c in allc if '\u4e00' <= c <= '\u9fff')
    other = sorted(c for c in allc if c not in cjk and ord(c) > 0x7f)
    print("现有字体 %d 字 / UI 用到 %d 字 / 补充 %d 字" % (len(old), len(ui), len(extra)))
    print("合并后：汉字 %d + 其他符号 %d = %d" % (len(cjk), len(other), len(cjk) + len(other)))

    fresh = sorted(ui - old)
    if fresh:
        print("本次新增:", "".join(fresh))

    if check_only:
        return 0

    symbols = "".join(sorted(set(cjk + other)))
    cmd = [
        "npx", "--registry=https://registry.npmmirror.com", "--yes", "lv_font_conv@1.5.3",
        "--font", str(FONT_OTF),
        "--size", str(SIZE), "--bpp", str(BPP),
        "--format", "lvgl", "--lv-include", "lvgl.h",
        "-r", "0x20-0x7f",
        "--symbols", symbols,
        "-o", str(OUT_C),
        "--no-compress", "--force-fast-kern-format",
    ]
    print("生成中（首次要下载 lv_font_conv，约 1 分钟）...")
    r = subprocess.run(cmd, cwd=str(PROJECT), capture_output=True, text=True,
                       encoding="utf-8", errors="replace", shell=(os.name == "nt"))
    if r.returncode != 0 or not OUT_C.is_file():
        print("× 生成失败")
        print(r.stdout[-2000:])
        print(r.stderr[-2000:])
        return 1

    # AnyUI 的 setup_ui.h 声明的是非 const，这里去掉顶层 const 保证类型一致
    src = OUT_C.read_text(encoding="utf-8", errors="replace")
    src = re.sub(r'^const lv_font_t (lv_font_font_zh_16) = \{',
                 r'lv_font_t \1 = {', src, flags=re.M)
    OUT_C.write_text(src, encoding="utf-8", newline="")

    m = re.search(r'glyph_bitmap\[\] = \{(.*?)\n\};', src, re.S)
    data = len(re.findall(r'0x[0-9a-fA-F]{2}', m.group(1))) if m else 0
    print("√ 已生成 %s" % OUT_C.name)
    print("  位图 %.1f KB（源码 %.0f KB）" % (data / 1024, len(src) / 1024))
    print("  下一步：Keil 里 -r 全量重编（增量不会重编这个文件）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
