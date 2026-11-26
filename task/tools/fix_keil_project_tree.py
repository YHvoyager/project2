#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
修 MDK 工程的"树和 target 对不上"问题。

病因（2026-11-26 实测）：
    uVision 的 Project 窗口分组树取自 .uvoptx 里的 <Group> 顶层列表，
    而 .uvprojx 里每个 target 有自己的 <Groups>。两者不同步时，
    树会显示 uvoptx 里的旧清单 —— 于是出现"uvprojx 里明明只有 3 个文件，
    树上还是 400 个"的假象，编译时 keil 仍按 uvprojx/target 文件走，但人会被骗。

做法：
    1) uvprojx：Bootloader target 只留 startup + boot_main + system_stm32f4xx
       （复用 tools/fix_bootloader_target.py 的逻辑，幂等）
    2) uvoptx：删掉顶层 <Group>...</Group> 全部 28 段，保留 <Target> 里的
       调试器 / 下载算法 / 断点配置，让 uVision 重新按 uvprojx 生成树

前提：uVision 必须先关闭，否则它退出时会把 uvoptx 再写回去。

用法：
    python tools/fix_keil_project_tree.py --verify
    python tools/fix_keil_project_tree.py
"""
import re
import sys
import shutil
import xml.etree.ElementTree as ET
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fix_bootloader_target import patch as patch_uvprojx, report as report_uvprojx, PROJ  # noqa: E402

UVOPTX = PROJ.with_name('FreeRTOS_F407VET6.uvoptx')


def strip_uvoptx_groups(path):
    """删掉 uvoptx 里所有顶层 <Group> 段，保留 <Target> 等其余内容。"""
    text = path.read_text(encoding='utf-8')
    before = text.count('<Group>')
    new = re.sub(r'[ \t]*<Group>.*?</Group>\r?\n?', '', text, flags=re.S)
    if new == text:
        return 0, 0
    bak = path.with_name(path.name + '.bak_autofix')
    shutil.copy2(path, bak)
    path.write_text(new, encoding='utf-8')
    return before, new.count('<Group>')


def report_uvoptx(path):
    root = ET.parse(path).getroot()
    groups = root.findall('Group')
    files = sum(len(g.findall('File')) for g in groups)
    names = [g.findtext('GroupName') for g in groups]
    print('[uvoptx] 顶层 Group=%d 个，合计文件=%d %s'
          % (len(groups), files, '' if groups else '(已清空，uVision 会按 uvprojx 重建)'))
    if groups:
        print('         分组：%s%s' % (', '.join(names[:6]), ' ...' if len(names) > 6 else ''))
    return groups


def main():
    verify_only = '--verify' in sys.argv
    print('== uvprojx ==')
    ok = report_uvprojx(PROJ)
    print('\n== uvoptx ==')
    groups = report_uvoptx(UVOPTX)

    if verify_only:
        sys.exit(0 if ok and not groups else 1)

    if not ok:
        text = PROJ.read_text(encoding='utf-8')
        stats = []
        new = patch_uvprojx(text, stats)
        if new != text:
            shutil.copy2(PROJ, PROJ.with_name(PROJ.name + '.bak_autofix'))
            PROJ.write_text(new, encoding='utf-8')
            print('\n'.join('* uvprojx: ' + s for s in stats))
            print('\n== uvprojx（改后）==')
            ok = report_uvprojx(PROJ)

    if groups:
        before, after = strip_uvoptx_groups(UVOPTX)
        if before:
            print('* uvoptx: 已删除 %d 段 <Group>（备份 %s.bak_autofix）'
                  % (before, UVOPTX.name))
        print('\n== uvoptx（改后）==')
        report_uvoptx(UVOPTX)

    print('\n现在可以重新打开 uVision，Project 窗口应显示：')
    print('  Bootloader            -> 2 组 3 文件')
    print('  FreeRTOS_F407VET6     -> 27 组 399 文件')


if __name__ == '__main__':
    main()
