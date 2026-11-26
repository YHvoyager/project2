#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
给 Bootloader 工程补上 ST-Link 的 Flash 下载算法记录。

现象：
    Error: Flash Download failed - "Cortex-M4"
    No Algorithm found for: 08000000H - 08000277H
    Erase skipped!

病因（2026-11-26 实测）：
    下载算法不是存在 .uvprojx，而是存在 .uvoptx 的
    <Target><TargetOption><TargetDriverDllRegistry> 里，按调试器分条：
        Key=UL2CM3                 ULINK 用的算法
        Key=ST-LINKIII-KEIL_SWO    ST-Link 用的算法（-FF0...FLM -FS -FL 就在这条里）
    原工程的 Bootloader target 是"复制出来的、从没下载过"的空壳，只有 UL2CM3 那条，
    所以 ST-Link 找不到算法。

做法：
    从 App 工程（FreeRTOS_F407VET6.uvoptx，已实测能烧）里整段复制
    <TargetDriverDllRegistry> 到 Bootloader.uvoptx，保留 UL2CM3 + ST-LINK 两条。

前提：先关 uVision，否则它退出时会把 uvoptx 整份写回。
用法：python tools/fix_flash_algorithm.py [--verify]
"""
import re
import sys
import shutil
import xml.etree.ElementTree as ET
from pathlib import Path

MDK = Path(__file__).resolve().parent.parent / 'MDK-ARM'
APP_OPT = MDK / 'FreeRTOS_F407VET6.uvoptx'
BOOT_OPT = MDK / 'Bootloader.uvoptx'

REG = re.compile(r'[ \t]*<TargetDriverDllRegistry>.*?</TargetDriverDllRegistry>', re.S)


def app_registry():
    text = APP_OPT.read_text(encoding='utf-8')
    m = REG.search(text)
    if not m:
        sys.exit('App 的 uvoptx 里找不到 TargetDriverDllRegistry，先确认工程文件没坏')
    return m.group(0)


def keys_of(text):
    return re.findall(r'<Key>([^<]+)</Key>', text)


def report(path):
    text = path.read_text(encoding='utf-8')
    ks = keys_of(text)
    print('  %s 的算法记录: %s' % (path.name, ks))
    ok = 'ST-LINKIII-KEIL_SWO' in ks
    print('  ST-Link 算法: %s' % ('OK' if ok else '缺失 ← 就是它在报 No Algorithm found'))
    return ok


def main():
    print('== App 工程（可烧录，作为模板）==')
    if not report(APP_OPT):
        sys.exit('模板本身就没有 ST-Link 算法，先修 App 工程')
    print('\n== Bootloader 工程（当前）==')
    ok = report(BOOT_OPT)

    if '--verify' in sys.argv:
        sys.exit(0 if ok else 1)
    if ok:
        print('\n已经是好的，不用改')
        return

    text = BOOT_OPT.read_text(encoding='utf-8')
    m = REG.search(text)
    if not m:
        sys.exit('Bootloader.uvoptx 里没有 TargetDriverDllRegistry 段，结构不对')
    new = text[:m.start()] + app_registry() + text[m.end():]
    ET.fromstring(new)  # 先确认改完仍是合法 XML
    shutil.copy2(BOOT_OPT, BOOT_OPT.with_name(BOOT_OPT.name + '.bak_alg'))
    BOOT_OPT.write_text(new, encoding='utf-8')
    print('\n== 改后 ==')
    report(BOOT_OPT)
    print('\n可以重开 uVision 直接 F8 下载了（Erase 保持 Erase Sectors）。')


if __name__ == '__main__':
    main()
