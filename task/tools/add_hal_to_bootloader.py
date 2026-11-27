#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
把 Bootloader 工程需要的 HAL 源文件加进 `Bootloader Core` 组。

为什么要这些（2026-11-26）：
    Bootloader 原来只有 startup + boot_main + system 三个文件，连 HAL_Init 都没有。
    OTA 要读 W25Q16（SPI1）+ 擦写内部 Flash，必须引入 HAL 的 SPI / FLASH / GPIO / RCC。

体积实测（从 App 的 map 抠出来的 Code+RO）：
    hal_rcc 1408 + hal_spi 2798 + hal_dma 1096 + hal_gpio 516 + hal 116 + cortex 158
    + w25q16 894 + crc32 1090 + flash 估算 2000 ≈ 11.3 KB
    16 KB 的 bootloader 区放得下，APP_BASE 不用改。

前提：uVision 必须先全部退出（它会按内存态整份写回工程文件）。
用法：
    python tools/add_hal_to_bootloader.py --verify
    python tools/add_hal_to_bootloader.py
"""
import sys
import shutil
import subprocess
import xml.etree.ElementTree as ET
from pathlib import Path

MDK = Path(__file__).resolve().parent.parent / 'MDK-ARM'
PROJ = MDK / 'Bootloader.uvprojx'
GROUP = 'Bootloader Core'

HAL_FILES = [
    ('stm32f4xx_hal.c',            r'..\Drivers\STM32F4xx_HAL_Driver\Src\stm32f4xx_hal.c'),
    ('stm32f4xx_hal_cortex.c',     r'..\Drivers\STM32F4xx_HAL_Driver\Src\stm32f4xx_hal_cortex.c'),
    ('stm32f4xx_hal_rcc.c',        r'..\Drivers\STM32F4xx_HAL_Driver\Src\stm32f4xx_hal_rcc.c'),
    ('stm32f4xx_hal_rcc_ex.c',     r'..\Drivers\STM32F4xx_HAL_Driver\Src\stm32f4xx_hal_rcc_ex.c'),
    ('stm32f4xx_hal_gpio.c',       r'..\Drivers\STM32F4xx_HAL_Driver\Src\stm32f4xx_hal_gpio.c'),
    ('stm32f4xx_hal_spi.c',        r'..\Drivers\STM32F4xx_HAL_Driver\Src\stm32f4xx_hal_spi.c'),
    # hal_spi.o 里的 DMA 相关函数引用了 HAL_DMA_*，不加会报 L6218E
    ('stm32f4xx_hal_dma.c',        r'..\Drivers\STM32F4xx_HAL_Driver\Src\stm32f4xx_hal_dma.c'),
]
# 第二步做 Flash 擦写时再加这三个（现在加了也编得过，只是体积 +2K）
FLASH_FILES = [
    ('stm32f4xx_hal_flash.c',         r'..\Drivers\STM32F4xx_HAL_Driver\Src\stm32f4xx_hal_flash.c'),
    ('stm32f4xx_hal_flash_ex.c',      r'..\Drivers\STM32F4xx_HAL_Driver\Src\stm32f4xx_hal_flash_ex.c'),
    ('stm32f4xx_hal_flash_ramfunc.c', r'..\Drivers\STM32F4xx_HAL_Driver\Src\stm32f4xx_hal_flash_ramfunc.c'),
]
BOOT_W25Q = ('boot_w25q.c', r'..\Bootloader\boot_w25q.c')
BOOT_OTA = ('boot_ota.c', r'..\Bootloader\boot_ota.c')
CRC32_C  = ('CRC32.c', r'..\Core\Src\Utils\CRC32.c')


def keil_running():
    try:
        raw = subprocess.run(['tasklist'], capture_output=True).stdout
        return 'uv4.exe' in raw.decode('gbk', 'ignore').lower() or b'UV4.exe' in raw
    except Exception:
        return False


def file_block(name, path):
    return '\n'.join([
        '            <File>',
        '              <FileName>%s</FileName>' % name,
        '              <FileType>1</FileType>',
        '              <FilePath>%s</FilePath>' % path,
        '            </File>',
    ])


def plan():
    items = list(HAL_FILES)
    if (MDK.parent / 'Bootloader' / 'boot_w25q.c').exists():
        items.append(BOOT_W25Q)
    if (MDK.parent / 'Bootloader' / 'boot_ota.c').exists():
        items.append(BOOT_OTA)
    if (MDK.parent / 'Core' / 'Src' / 'Utils' / 'CRC32.c').exists():
        items.append(CRC32_C)
    if '--with-flash' in sys.argv:
        items += FLASH_FILES
    return items


def report(path):
    root = ET.parse(path).getroot()
    tg = root.find('.//Targets/Target')
    names = [f.findtext('FileName') for f in tg.iter('File')]
    print('[Bootloader.uvprojx] %d 个文件:' % len(names))
    for n in names:
        print('   ', n)
    miss = [n for n, p in plan() if n not in names]
    print('缺:', miss if miss else '无')
    return not miss


def optx_block(gno, fno, name, path):
    return '\n'.join([
        '    <File>',
        '      <GroupNumber>%s</GroupNumber>' % gno,
        '      <FileNumber>%d</FileNumber>' % fno,
        '      <FileType>1</FileType>',
        '      <tvExp>0</tvExp>',
        '      <tvExpOptDlg>0</tvExpOptDlg>',
        '      <bDave2>0</bDave2>',
        '      <PathWithFileName>%s</PathWithFileName>' % path,
        '      <FilenameWithoutPath>%s</FilenameWithoutPath>' % name,
        '      <RteFlg>0</RteFlg>',
        '      <bShared>0</bShared>',
        '    </File>',
    ])


def sync_uvoptx(items):
    """uvoptx 里的 <Group> 列表才是 Project 窗口树的数据源，必须同步。"""
    import re
    p = MDK / 'Bootloader.uvoptx'
    if not p.exists():
        print('! 没有 Bootloader.uvoptx，跳过'); return []
    text = p.read_text(encoding='utf-8')
    have = set(re.findall(r'<FilenameWithoutPath>([^<]+)</FilenameWithoutPath>', text))
    todo = [(n, path) for n, path in items if n not in have]
    if not todo:
        return []
    gi = text.index('<GroupName>%s</GroupName>' % GROUP)
    ge = text.index('</Group>', gi)
    seg = text[gi:ge]
    nums = [int(x) for x in re.findall(r'<FileNumber>(\d+)</FileNumber>', seg)]
    gno = re.search(r'<GroupNumber>(\d+)</GroupNumber>', seg)
    gno = gno.group(1) if gno else '2'
    fno = max(nums) + 1 if nums else 1
    blocks = [optx_block(gno, fno + i, n, path) for i, (n, path) in enumerate(todo)]
    new = text[:ge] + '\n'.join(blocks) + '\n  ' + text[ge:]
    ET.fromstring(new)
    shutil.copy2(p, p.with_name(p.name + '.bak_hal'))
    p.write_text(new, encoding='utf-8')
    return [n for n, _ in todo]


def main():
    if not PROJ.exists():
        sys.exit('找不到 %s' % PROJ)
    if keil_running() and '--force' not in sys.argv:
        sys.exit('UV4.exe 还在运行 —— 先关掉所有 uVision 窗口再跑（否则改动会被覆盖）')

    if '--verify' in sys.argv:
        sys.exit(0 if report(PROJ) else 1)

    text = PROJ.read_text(encoding='utf-8')
    root = ET.fromstring(text)
    have = {f.findtext('FileName') for f in root.iter('File')}
    todo = [(n, p) for n, p in plan() if n not in have]
    if not todo:
        print('uvprojx 已经齐了')
    else:
        # 找到 Bootloader Core 组的 </Files>，在其前插入
        gi = text.index('<GroupName>%s</GroupName>' % GROUP)
        fi = text.index('</Files>', gi)
        ins = '\n'.join(file_block(n, p) for n, p in todo) + '\n'
        new = text[:fi] + ins + text[fi:]

        ET.fromstring(new)  # 确认仍是合法 XML
        shutil.copy2(PROJ, PROJ.with_name(PROJ.name + '.bak_hal'))
        PROJ.write_text(new, encoding='utf-8')
        print('uvprojx 已加入 %d 个文件（备份 %s.bak_hal）' % (len(todo), PROJ.name))
        for n, _ in todo:
            print('   ', n)

    added = sync_uvoptx(plan())
    if added:
        print('uvoptx 已同步 %d 个文件（备份 .uvoptx.bak_hal）' % len(added))
        for n in added:
            print('   ', n)
    else:
        print('uvoptx 无需改动')
    print()
    report(PROJ)


if __name__ == '__main__':
    main()
