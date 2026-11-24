# -*- coding: utf-8 -*-
"""生成 CRC-32/ISO-HDLC（zlib 兼容）的 256 项查表，写入 Core/Src/Utils/CRC32.c。

用法：python gen_crc32_table.py
注意：会整个覆盖 CRC32.c 里 S_TABLE_BEGIN / S_TABLE_END 之间的内容，
      表以外的代码（Init/Update/Final/Calc）保持原样。
"""

import os
import re

POLY = 0xEDB88320

BEGIN = "/* ===== S_TABLE_BEGIN 以下由 gen_crc32_table.py 生成，勿手改 ===== */"
END = "/* ===== S_TABLE_END ===== */"


def gen_table():
    out = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ POLY if (c & 1) else (c >> 1)
        out.append(c)
    return out


def table_block():
    vals = gen_table()
    lines = [BEGIN]
    lines.append("static const uint32_t s_table[256] =")
    lines.append("{")
    for r in range(0, 256, 4):
        lines.append("    " + " ".join("0x%08Xu," % v for v in vals[r:r + 4]))
    lines.append("};")
    lines.append(END)
    return "\n".join(lines)


SKELETON = """/* CRC32.c - CRC-32/ISO-HDLC（与 PC 端 zlib.crc32 逐位一致）
 * poly(reflected) = 0xEDB88320, init = 0xFFFFFFFF, xorout = 0xFFFFFFFF
 * 查表法，表占 1KB Flash，不占 RAM。表由 tools/gen_crc32_table.py 生成。
 */
#include "Utils/CRC32.h"

%s

/* ---- 以下函数由你按顺序实现：Init -> Update -> Final -> Calc ---- */
"""


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    path = os.path.join(here, "..", "Core", "Src", "Utils", "CRC32.c")
    path = os.path.abspath(path)

    block = table_block()
    text = ""
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8") as f:
            text = f.read()

    if BEGIN in text and END in text:
        text = re.sub(re.escape(BEGIN) + r".*?" + re.escape(END), block, text, flags=re.S)
    elif text.strip():
        # 文件已有内容但没有标记：只追加，避免覆盖用户代码
        text = text.rstrip() + "\n\n" + block + "\n"
    else:
        text = SKELETON % block

    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print("written:", path)
    print("table[1]   = 0x%08X (expect 0x77073096)" % gen_table()[1])
    print("table[255] = 0x%08X (expect 0x2D02EF8D)" % gen_table()[255])


if __name__ == "__main__":
    main()
