#!/usr/bin/env python3
"""uefi/board-pkg.py BOARD OUT: the Mu-Silicium device package for BOARD, written to OUT (OUT/BOARD.dsc, ...).

popsicle (Xiaomi 17 Pro Max) is uefi/popsiclePkg as it is. pandora (Xiaomi 17 Pro) is the same package under its own
name: the same SM8850, the same memory map, the same FD place and the same XNU payload region (the mofasama branch's
pandoraPkg, booted on a 17 Pro 2026-12-16, was exactly this). Only these differ:

  the panel (Simple Frame Buffer)   1220 x 2656 (popsicle's 1200 x 2608): the loader tells the phones apart by it
                                    (arch/arm64/boot/dts/pandora/board.dts loader { fb-width })
  SMBIOS model, retail SKU          "17 Pro", 25098PN5AC

Made from popsiclePkg at every build, so that whatever upstream changes in it reaches pandora too.
"""
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SRC = HERE / 'popsiclePkg'
TEXT = {'.fdf', '.dsc', '.dec', '.inc', '.inf', '.txt', '.py', '.c', '.h', '.toml'}

BOARDS = {
    'pandora': [
        ('PcdFrameBufferWidth|1200', 'PcdFrameBufferWidth|1220'),
        ('PcdFrameBufferHeight|2608', 'PcdFrameBufferHeight|2656'),
        ('PcdSmbiosSystemModel|"17 Pro Max"', 'PcdSmbiosSystemModel|"17 Pro"'),
        ('PcdSmbiosSystemRetailSku|"2509FPN0BC"', 'PcdSmbiosSystemRetailSku|"25098PN5AC"'),
    ],
}


def main():
    if len(sys.argv) != 3:
        sys.exit('usage: board-pkg.py BOARD OUT')
    board, out = sys.argv[1], Path(sys.argv[2])
    if out.exists():
        shutil.rmtree(out)
    shutil.copytree(SRC, out)
    if board == 'popsicle':
        return
    if board not in BOARDS:
        sys.exit(f'board-pkg.py: no package for {board} (popsicle, {", ".join(BOARDS)})')
    for old in ('popsicle.dsc', 'popsicle.fdf', 'popsicle.dec'):
        if (out / old).exists():
            (out / old).rename(out / old.replace('popsicle', board))
    must = dict.fromkeys(a for a, _ in BOARDS[board])
    for p in sorted(out.rglob('*')):
        if not p.is_file() or p.suffix.lower() not in TEXT:
            continue
        try:
            s = p.read_text(encoding='utf-8')
        except UnicodeDecodeError:
            continue
        t = s
        for a, b in BOARDS[board]:
            if a in t:
                t = t.replace(a, b)
                must.pop(a, None)
        t = t.replace('popsicle', board).replace('Popsicle', board.capitalize())
        if t != s:
            p.write_text(t, encoding='utf-8', newline='')
    if must:
        sys.exit(f'board-pkg.py: popsiclePkg no longer has {", ".join(must)}: see what upstream changed')
    (out / 'FdtBlob' / 'Source.txt').write_text(
        f'SOURCE: the live device tree of YOUR phone ({board}), /sys/firmware/fdt under HyperOS, as\n'
        'tools/ios-hyper/phone/pull-phone.sh copies it (arrange-phone-files.py: PHONE/uefi/BOARD.dtb). Never published.\n',
        encoding='utf-8')


if __name__ == '__main__':
    main()
