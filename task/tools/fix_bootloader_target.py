#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
把 MDK 工程里 Bootloader 这个 target 的文件清单修成"最小三件套"，
并清掉误加到 App target 里的 Bootloader 分组。

背景 / 病因：
    Bootloader target 是 App target 的整份拷贝（400 多个文件全在里面），
    又额外挂了 boot_main.c，于是出现
        Error: L6200E: Symbol main multiply defined (by boot_main.o and main.o)
        Warning: L6304W: Duplicate input file startup_stm32f407xx_1.o
    其中 _1 后缀是 Keil 给"第二个同名源文件"自动改的名。

用法（工程务必先在 uVision 里关闭，uVision 不会自动重载磁盘上的工程文件）：
    python tools/fix_bootloader_target.py            # 打补丁（可重复执行）
    python tools/fix_bootloader_target.py --verify   # 只检查，不改文件
"""
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

PROJ = Path(__file__).resolve().parent.parent / "MDK-ARM" / "FreeRTOS_F407VET6.uvprojx"

BOOT_GROUPS = "\n".join([
'      <Groups>',
'        <Group>',
'          <GroupName>Application/MDK-ARM</GroupName>',
'          <Files>',
'            <File>',
'              <FileName>startup_stm32f407xx.s</FileName>',
'              <FileType>2</FileType>',
'              <FilePath>startup_stm32f407xx.s</FilePath>',
'            </File>',
'          </Files>',
'        </Group>',
'        <Group>',
'          <GroupName>Bootloader Core</GroupName>',
'          <Files>',
'            <File>',
'              <FileName>boot_main.c</FileName>',
'              <FileType>1</FileType>',
'              <FilePath>..\\Bootloader\\boot_main.c</FilePath>',
'            </File>',
'            <File>',
'              <FileName>system_stm32f4xx.c</FileName>',
'              <FileType>1</FileType>',
'              <FilePath>..\\Core\\Src\\system_stm32f4xx.c</FilePath>',
'            </File>',
'          </Files>',
'        </Group>',
'      </Groups>',
])

OLD_FROMELF = r'--output=.\FreeRTOS_F407VET6\FreeRTOS_F407VET6.bin .\FreeRTOS_F407VET6\FreeRTOS_F407VET6.axf'
NEW_FROMELF = r'--output=.\Bootloader\Bootloader.bin .\Bootloader\Bootloader.axf'


def spans(text, name):
    i = text.index('<TargetName>%s</TargetName>' % name)
    return text.rindex('<Target>', 0, i), text.index('</Target>', i)


def patch(text, stats):
    # --- 1) Bootloader target: Groups -> 最小三件套 ---
    b0, b1 = spans(text, 'Bootloader')
    seg = text[b0:b1]
    g = seg.index('<Groups>')
    ge = seg.index('</Groups>') + len('</Groups>')
    if seg[g:ge] != BOOT_GROUPS:
        seg = seg[:g] + BOOT_GROUPS + seg[ge:]
        stats.append('Bootloader target 文件清单已重写为 3 个文件')

    # --- 2) Bootloader target: fromelf 输出路径 ---
    if OLD_FROMELF in seg:
        seg = seg.replace(OLD_FROMELF, NEW_FROMELF)
        stats.append('Bootloader target 的 fromelf 输出改为 .\\Bootloader\\Bootloader.bin')

    text = text[:b0] + seg + text[b1:]

    # --- 3) App target: 删掉误加的 Bootloader 分组 ---
    a0, a1 = spans(text, 'FreeRTOS_F407VET6')
    app = text[a0:a1]
    pat = re.compile(r'[ \t]*<Group>\s*<GroupName>Bootloader (?:Startup|Core)</GroupName>.*?</Group>\n', re.S)
    app2 = pat.sub('', app)
    if app2 != app:
        stats.append('App target 已删除误加的 Bootloader Startup / Bootloader Core 分组')
        text = text[:a0] + app2 + text[a1:]
    return text


def report(path):
    root = ET.parse(path).getroot()
    ok = True
    for tg in root.iter('Target'):
        name = tg.findtext('TargetName')
        names = [f.findtext('FileName') for f in tg.iter('File')]
        mains = [n for n in names if n in ('main.c', 'boot_main.c')]
        dup = {n: names.count(n) for n in set(names) if names.count(n) > 1}
        print('[%s] 文件数=%d  main=%s  重复=%s' % (name, len(names), mains, dup or '无'))
        if dup or len(mains) != 1:
            ok = False
    print('结论：', 'OK，可以编译' if ok else '仍有重复，需要重新打补丁')
    return ok


def main():
    verify_only = '--verify' in sys.argv
    if not PROJ.exists():
        sys.exit('找不到工程文件：%s' % PROJ)

    if verify_only:
        sys.exit(0 if report(PROJ) else 1)

    text = PROJ.read_text(encoding='utf-8')
    stats = []
    new = patch(text, stats)
    if new != text:
        bak = PROJ.with_suffix('.uvprojx.bak_autofix')
        bak.write_text(text, encoding='utf-8')
        PROJ.write_text(new, encoding='utf-8')
        print('备份：%s' % bak.name)
    print('\n'.join('* ' + s for s in stats) if stats else '* 工程已经是修复后的状态，无需改动')
    print()
    report(PROJ)


if __name__ == '__main__':
    main()
