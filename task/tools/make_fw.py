#!/usr/bin/env python3
# -*- coding: utf-8 -*-
r"""
make_fw.py —— 把 Keil 生成的 .bin 打包成 OTA 固件包（32 字节头 + 镜像）

为什么要这个脚本：
    单片机不知道"这次的固件有多大、校验和是多少"，这些信息必须由 PC 侧
    在打包时算好，随固件一起下发。单片机收到后只做两件事：
      ① 把这 32 字节原样写到 W25 的 0x000000（元数据扇区）
      ② 把后面 size 个字节顺序写到 W25 的 0x001000（OTA 暂存区）

固件头布局（32 字节，小端，与 Boot/fw_header.h 严格一致）：
    offset 0   magic     4B  0x50555746  Flash 里正读是 ASCII "FWUP"
    offset 4   version   4B  0xMMmmpp
    offset 8   size      4B  镜像字节数（不含头）
    offset 12  crc32     4B  镜像的 CRC-32/ISO-HDLC（同 zlib.crc32）
    offset 16  state     1B  0x00 = 接收中（PC 侧永远写这个）
    offset 17  rsv       3B  0xFF 保留
    offset 20  timestamp 4B  Unix 时间戳，只记录，不参与判断
    offset 24  rsv2      8B  0xFF 保留

用法：
    python make_fw.py app.bin                     # 版本默认 0.0.1
    python make_fw.py app.bin -v 1.2.3 -o app.fw
    python make_fw.py app.bin --check             # 只打包校验，不写文件
    python make_fw.py --dump app.fw               # 解析已有的 .fw 并校验

注意：Keil 默认只产出 .axf/.hex，需要先加一步 fromelf 生成 .bin：
    fromelf --bin --output=.\Objects\app.bin .\Objects\f407.axf
（Keil → Options for Target → User → After Build/Rebuild 里可以勾上自动执行）
"""

import argparse
import os
import struct
import sys
import time
import zlib

MAGIC = 0x50555746                 # "FWUP"
HDR_SIZE = 32
STATE_RECV = 0x00

# 与 Core/Inc/board_flash_map.h 保持一致
W25_OTA_ADDR = 0x001000
W25_OTA_SIZE = 0x100000 - 0x001000     # 0xFF000 = 1,044,480
MCU_APP_SIZE = 480 * 1024              # 0x78000
CHUNK = 1024                           # 传输层每块 1KB（= W25 的 4 页）


def ver_to_u32(text):
    """'1.2.3' -> 0x00010203；每段必须 0..255"""
    parts = str(text).split(".")
    if len(parts) > 3:
        raise SystemExit("版本号最多三段：major.minor.patch")
    parts += ["0"] * (3 - len(parts))
    nums = []
    for p in parts:
        if not p.isdigit():
            raise SystemExit("版本号必须是数字：%r" % text)
        v = int(p)
        if v > 255:
            raise SystemExit("版本号每段必须在 0..255：%r" % text)
        nums.append(v)
    return (nums[0] << 16) | (nums[1] << 8) | nums[2]


def u32_to_ver(v):
    return "%u.%u.%u" % ((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF)


def build_header(image, version_u32, state, timestamp):
    """返回 (32 字节头, crc32)。保留区一律 0xFF —— 写 0 会把 Flash 的位永久烧死。"""
    crc = zlib.crc32(image) & 0xFFFFFFFF
    hdr = struct.pack("<IIII", MAGIC, version_u32, len(image), crc)
    hdr += bytes([state]) + b"\xff" * 3          # state + rsv[3]
    hdr += struct.pack("<I", timestamp & 0xFFFFFFFF)
    hdr += b"\xff" * 8                           # rsv2[8]
    assert len(hdr) == HDR_SIZE, len(hdr)
    return hdr, crc


def parse_header(buf):
    """把 32 字节解成 dict，顺便做和设备端同样的四道检查"""
    if len(buf) < HDR_SIZE:
        raise SystemExit("头不足 32 字节")
    magic, version, size, crc = struct.unpack("<IIII", buf[0:16])
    state = buf[16]
    rsv = buf[17:20]
    (timestamp,) = struct.unpack("<I", buf[20:24])
    rsv2 = buf[24:32]
    return {
        "magic": magic, "version": version, "size": size, "crc": crc,
        "state": state, "rsv": rsv, "timestamp": timestamp, "rsv2": rsv2,
    }


def check_header(h, verbose=True):
    """和设备端 FwHeader_Read 的四道检查对齐，PC 侧先挡一遍"""
    ok = True
    if h["magic"] != MAGIC:
        print("  [x] magic = 0x%08X，不是 0x%08X" % (h["magic"], MAGIC)); ok = False
    if h["size"] == 0:
        print("  [x] size = 0（空镜像，设备端也会拒绝）"); ok = False
    if h["size"] > W25_OTA_SIZE:
        print("  [x] size = %u > W25 暂存区 %u" % (h["size"], W25_OTA_SIZE)); ok = False
    if h["size"] > MCU_APP_SIZE:
        print("  [x] size = %u > App 分区 %u（搬过去会写穿 Flash）" % (h["size"], MCU_APP_SIZE)); ok = False
    if h["rsv"] != b"\xff" * 3 or h["rsv2"] != b"\xff" * 8:
        print("  [x] 保留区不是全 0xFF"); ok = False
    if verbose and ok:
        print("  [v] 四道检查全部通过")
    return ok


def do_pack(args):
    if not os.path.isfile(args.bin):
        raise SystemExit("找不到输入文件：%s" % args.bin)

    with open(args.bin, "rb") as f:
        image = f.read()

    size = len(image)
    version = ver_to_u32(args.version)
    ts = int(args.timestamp) if args.timestamp is not None else int(time.time())
    hdr, crc = build_header(image, version, STATE_RECV, ts)

    print("输入 : %s" % os.path.abspath(args.bin))
    print("镜像 : %u 字节 (%.1f KB)" % (size, size / 1024.0))
    print("版本 : %s  -> 0x%06X" % (u32_to_ver(version), version))
    print("CRC32: 0x%08X" % crc)
    print("时间戳: %u" % ts)

    h = parse_header(hdr)
    if not check_header(h):
        raise SystemExit("打包失败：头不合法（先看上面的 [x]）")

    if size > MCU_APP_SIZE:
        print("!! 镜像超过 App 分区 %u 字节：能传进去，但 Bootloader 会拒绝搬" % MCU_APP_SIZE)

    total = HDR_SIZE + size
    print("固件包: %u 字节（头 32 + 镜像 %u）" % (total, size))
    print("分块  : %u 块 × %u 字节（最后一块 %u 字节）"
          % ((total + CHUNK - 1) // CHUNK, CHUNK, total - (total // CHUNK) * CHUNK or CHUNK))
    print("头    : %s" % " ".join("%02X" % b for b in hdr))

    if args.check:
        print("--check 指定，未写文件")
        return 0

    out = args.output or (os.path.splitext(args.bin)[0] + ".fw")
    with open(out, "wb") as f:
        f.write(hdr)
        f.write(image)

    # 写完立刻读回来验一遍，别信内存
    with open(out, "rb") as f:
        blob = f.read()
    h2 = parse_header(blob[:HDR_SIZE])
    body = blob[HDR_SIZE:]
    if len(blob) != total:
        raise SystemExit("写出的文件长度不对：%u != %u" % (len(blob), total))
    if (zlib.crc32(body) & 0xFFFFFFFF) != h2["crc"]:
        raise SystemExit("回读校验失败：镜像 CRC 与头里不一致")
    print("输出 : %s（回读校验通过）" % os.path.abspath(out))
    return 0


def do_dump(args):
    with open(args.dump, "rb") as f:
        blob = f.read()
    h = parse_header(blob[:HDR_SIZE])
    print("文件 : %s（%u 字节）" % (os.path.abspath(args.dump), len(blob)))
    print("magic : 0x%08X  %s" % (h["magic"], "OK" if h["magic"] == MAGIC else "BAD"))
    print("version: 0x%06X  (%s)" % (h["version"], u32_to_ver(h["version"])))
    print("size  : %u" % h["size"])
    print("crc32 : 0x%08X" % h["crc"])
    print("state : 0x%02X" % h["state"])
    print("时间戳: %u" % h["timestamp"])
    if not check_header(h):
        return 1
    body = blob[HDR_SIZE:]
    if len(body) != h["size"]:
        print("  [x] 实际镜像 %u 字节 != 头里写的 %u" % (len(body), h["size"]))
        return 1
    real = zlib.crc32(body) & 0xFFFFFFFF
    if real != h["crc"]:
        print("  [x] CRC 不符：算出 0x%08X，头写 0x%08X" % (real, h["crc"]))
        return 1
    print("  [v] 长度与 CRC 全部对得上")
    return 0


def main():
    ap = argparse.ArgumentParser(description="打包 OTA 固件包（32B 头 + 镜像）")
    ap.add_argument("bin", nargs="?", help="输入的 .bin")
    ap.add_argument("-o", "--output", help="输出的 .fw（默认与输入同名）")
    ap.add_argument("-v", "--version", default="0.0.1", help="版本号 MM.mm.pp，默认 0.0.1")
    ap.add_argument("-t", "--timestamp", default=None, help="时间戳，默认当前时间")
    ap.add_argument("--check", action="store_true", help="只校验不写文件")
    ap.add_argument("--dump", metavar="FW", help="解析已有的 .fw 文件")
    args = ap.parse_args()

    if args.dump:
        return do_dump(args)
    if not args.bin:
        ap.print_help()
        return 1
    return do_pack(args)


if __name__ == "__main__":
    sys.exit(main())
