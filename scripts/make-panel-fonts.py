"""Cuts the settings panel's fonts out of Noto Sans SC and Noto Serif SC (SIL Open Font License 1.1).

  python scripts/make-panel-fonts.py [folder with NotoSansSC-VF.ttf and NotoSerifSC-VF.ttf]

Each font keeps one weight, the characters the repository's texts use and the 3755 most common ones (GB 2312 level 1);
the panel takes anything else from a system font. The line box is set to the em square, so a size in the panel is the
size of a character and Chinese text sits centred in its row. Run it again when a new text uses a rare character.
Windows 11 ships both variable fonts in C:\\Windows\\Fonts. Needs fontTools.
"""

import concurrent.futures
import pathlib
import re
import sys

from fontTools import subset
from fontTools.ttLib import TTFont
from fontTools.varLib import instancer

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "package" / "F4SE" / "Plugins" / "FO4CommunityShaders" / "Fonts"
# File, weight, letter spacing in thousandths of the size, name of the result.
FONTS = (
    ("NotoSansSC-VF.ttf", 400, 30, "PanelSans.ttf"),
    ("NotoSerifSC-VF.ttf", 540, 40, "PanelSerif.ttf"),
)
ASCENT, DESCENT = 880, -120
WIDE = re.compile("[\u2e80-\u9fff\uf900-\ufaff\uff00-\uffef]")


def characters() -> set[int]:
    wanted = set(range(0x20, 0x7F)) | set(range(0xA0, 0x180))
    wanted |= {ord(c) for c in "–—‘’“”•…‰′″‹›×÷−≈≠≤≥∞°·←↑→↓√ΔΣμπσ、。〈〉《》「」『』【】〜"}
    wanted |= {ord(bytes((high, low)).decode("gb2312")) for high in range(0xB0, 0xD8) for low in range(0xA1, 0xFF) if (high, low) < (0xD7, 0xFA)}
    for pattern in ("src/**/*.h", "src/**/*.cpp", "features/*/src/**/*.h", "features/*/src/**/*.cpp", "package/F4SE/**/*.toml"):
        for path in ROOT.glob(pattern):
            wanted |= {ord(c) for c in WIDE.findall(path.read_text(encoding="utf-8", errors="ignore"))}
    return wanted


def cut(source: pathlib.Path, weight: int, spacing: int, target: pathlib.Path, wanted: set[int]) -> str:
    font = instancer.instantiateVariableFont(TTFont(source), {"wght": weight}, inplace=True)
    options = subset.Options(layout_features=[], hinting=False, name_IDs=[0, 1, 2, 3, 4, 5, 6, 7, 13, 14], notdef_outline=True)
    subsetter = subset.Subsetter(options)
    subsetter.populate(unicodes=wanted)
    subsetter.subset(font)
    for table in ("vhea", "vmtx", "VORG", "BASE", "GSUB", "GPOS", "GDEF", "STAT"):
        if table in font:
            del font[table]
    # Spacing goes half before and half after each Chinese character.
    glyf, metrics = font["glyf"], font["hmtx"]
    for code, name in font.getBestCmap().items():
        if WIDE.match(chr(code)):
            advance, bearing = metrics[name]
            metrics[name] = (advance + spacing, bearing + spacing // 2)
            glyph = glyf[name]
            if glyph.numberOfContours != 0:
                shift(glyph, glyf, spacing // 2)
    for table, up, down, gap in ((font["hhea"], "ascent", "descent", "lineGap"), (font["OS/2"], "sTypoAscender", "sTypoDescender", "sTypoLineGap")):
        setattr(table, up, ASCENT)
        setattr(table, down, DESCENT)
        setattr(table, gap, 0)
    font.save(target)
    return f"{target.name}: {len(font.getGlyphOrder())} glyphs, {target.stat().st_size / 1e6:.2f} MB"


def shift(glyph, glyf, by: int) -> None:
    if glyph.isComposite():
        for component in glyph.components:
            component.x += by
    else:
        glyph.coordinates.translate((by, 0))
    glyph.recalcBounds(glyf)


def main() -> None:
    folder = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else r"C:\Windows\Fonts")
    OUT.mkdir(parents=True, exist_ok=True)
    wanted = characters()
    with concurrent.futures.ProcessPoolExecutor() as pool:
        for job in [pool.submit(cut, folder / source, weight, spacing, OUT / target, wanted) for source, weight, spacing, target in FONTS]:
            print(job.result())


if __name__ == "__main__":
    main()
