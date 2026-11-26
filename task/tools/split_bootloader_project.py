#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
从 FreeRTOS_F407VET6.uvprojx 里把 Bootloader 拆成独立工程文件。

为什么这么干（2026-11-26 实测）：
    同一个 .uvprojx 里放两个 target，其中一个只含 3 个文件、另一个含 399 个时，
    uVision 打开后会把内存里的旧工程状态写回磁盘（实测 19:34:50 一次性回写了
    uvprojx/uvoptx/uvguix 三个文件），改好的 target 文件清单屡次被覆盖；
    .uvoptx 里的全局 <Group> 列表还会把两个 target 的分组混在一起。
    → 拆成两个独立的 .uvprojx/.uvoptx 对，物理隔离，各管各的树。

产物：
    MDK-ARM/Bootloader.uvprojx   只有 1 个 target（Bootloader），3 个文件，
                                 IROM 0x08000000/0x4000，输出 .\\Bootloader\\Bootloader.*
    MDK-ARM/Bootloader.uvoptx    只保留 Bootloader 的调试器/协议配置，不含分组树

注意：不改动 FreeRTOS_F407VET6.uvprojx（Keil 开着的话改了也会被写回）。
      以后想删掉 App 工程里那个多余的 Bootloader target，关掉 Keil 再跑 --clean-app。
"""
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

MDK = Path(__file__).resolve().parent.parent / 'MDK-ARM'
SRC_PROJ = MDK / 'FreeRTOS_F407VET6.uvprojx'
SRC_OPT = MDK / 'FreeRTOS_F407VET6.uvoptx'
OUT_PROJ = MDK / 'Bootloader.uvprojx'
OUT_OPT = MDK / 'Bootloader.uvoptx'

MIN_GROUPS = "\n".join([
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


def target_blocks(text):
    """返回 [(target_name, start, end)]，end 是 '</Target>' 之后的位置。"""
    out = []
    for m in re.finditer(r'<TargetName>([^<]+)</TargetName>', text):
        name = m.group(1)
        t0 = text.rindex('<Target>', 0, m.start())
        t1 = text.index('</Target>', m.end()) + len('</Target>')
        out.append((name, t0, t1))
    return out


def build_bootloader_project():
    text = SRC_PROJ.read_text(encoding='utf-8')
    blocks = dict((n, (a, b)) for n, a, b in target_blocks(text))
    if 'Bootloader' not in blocks:
        sys.exit('源工程里找不到 Bootloader target')
    a, b = blocks['Bootloader']
    boot = text[a:b]
    g0 = boot.index('<Groups>')
    g1 = boot.index('</Groups>') + len('</Groups>')
    boot = boot[:g0] + MIN_GROUPS + boot[g1:]

    i_ts = text.index('<Targets>') + len('<Targets>')
    head = text[:i_ts]
    tail = text[text.index('</Targets>'):]
    tail = tail.replace('<targetInfo name="FreeRTOS_F407VET6"/>', '<targetInfo name="Bootloader"/>')
    return head + '\n    ' + boot + '\n  ' + tail


def optx_group(name, files):
    """生成 uvoptx 里的 <Group> 段。files = [(文件名, FileType, 相对路径)]"""
    gno = optx_group.counter = getattr(optx_group, 'counter', 0) + 1
    out = ['  <Group>',
           '    <GroupName>%s</GroupName>' % name,
           '    <tvExp>1</tvExp>',
           '    <tvExpOptDlg>0</tvExpOptDlg>',
           '    <cbSel>0</cbSel>',
           '    <RteFlg>0</RteFlg>']
    for fno, (fn, ftype, path) in enumerate(files, 1):
        out += ['    <File>',
                '      <GroupNumber>%d</GroupNumber>' % gno,
                '      <FileNumber>%d</FileNumber>' % fno,
                '      <FileType>%d</FileType>' % ftype,
                '      <tvExp>0</tvExp>',
                '      <tvExpOptDlg>0</tvExpOptDlg>',
                '      <bDave2>0</bDave2>',
                '      <PathWithFileName>%s</PathWithFileName>' % path,
                '      <FilenameWithoutPath>%s</FilenameWithoutPath>' % fn,
                '      <RteFlg>0</RteFlg>',
                '      <bShared>0</bShared>',
                '    </File>']
    out.append('  </Group>')
    return '\n'.join(out)


def build_bootloader_optx():
    text = SRC_OPT.read_text(encoding='utf-8')
    m = re.search(r'<Target>\s*<TargetName>Bootloader</TargetName>', text)
    if not m:
        sys.exit('源 uvoptx 里找不到 Bootloader target')
    t0 = m.start()
    t1 = text.index('</Target>', m.end()) + len('</Target>')
    head = text[:text.index('<Target>')]

    groups = '\n\n'.join([
        optx_group('Application/MDK-ARM',
                   [('startup_stm32f407xx.s', 2, 'startup_stm32f407xx.s')]),
        optx_group('Bootloader Core',
                   [('boot_main.c', 1, '..\\Bootloader\\boot_main.c'),
                    ('system_stm32f4xx.c', 1, '..\\Core\\Src\\system_stm32f4xx.c')]),
    ])
    return head + text[t0:t1] + '\n\n' + groups + '\n\n</ProjectOpt>\n'


def verify(path, is_optx=False):
    root = ET.parse(path).getroot()
    if is_optx:
        tg = root.findall('Target')
        print('  %s: target=%s  顶层 Group=%d'
              % (path.name, [t.findtext('TargetName') for t in tg], len(root.findall('Group'))))
        return
    for tg in root.iter('Target'):
        groups = tg.findall('.//Groups/Group')
        files = [f.findtext('FileName') for f in tg.iter('File')]
        irom = tg.find('.//OnChipMemories/IROM')
        out = (tg.findtext('.//OutputDirectory'), tg.findtext('.//OutputName'))
        fem = tg.findtext('.//AfterMake/UserProg1Name') or ''
        print('  %s: %d 组 %d 文件  IROM=%s/%s  out=%s%s'
              % (path.name, len(groups), len(files), irom.findtext('StartAddress'),
                 irom.findtext('Size'), out, '  (fromelf->Bootloader)' if 'Bootloader.bin' in fem else ''))


def clean_app():
    """可选：从 App 工程里删掉那个多余的 Bootloader target（需先关 Keil）。"""
    text = SRC_PROJ.read_text(encoding='utf-8')
    blocks = [blk for blk in target_blocks(text) if blk[0] == 'Bootloader']
    if not blocks:
        print('App 工程里已经没有 Bootloader target')
        return
    _, a, b = blocks[0]
    new = text[:a].rstrip() + '\n' + text[b:].lstrip()
    if new == text:
        return
    SRC_PROJ.with_name(SRC_PROJ.name + '.bak_split').write_text(text, encoding='utf-8')
    SRC_PROJ.write_text(new, encoding='utf-8')
    print('App 工程已删除 Bootloader target（备份 .uvprojx.bak_split）')


def main():
    if '--clean-app' in sys.argv:
        clean_app()
        return
    OUT_PROJ.write_text(build_bootloader_project(), encoding='utf-8')
    OUT_OPT.write_text(build_bootloader_optx(), encoding='utf-8')
    print('已生成：')
    verify(OUT_PROJ)
    verify(OUT_OPT, is_optx=True)
    print('\n用 uVision 直接打开 %s 即可。' % OUT_PROJ.name)


if __name__ == '__main__':
    main()
