#!/usr/bin/env python3
"""Cut the web console's fonts to the characters it needs: the full CJK files are 20 MB each.

Usage: fonts.py <output directory> [--cjk DIR] [--mono FILE]
Needs fonttools and the Debian packages fonts-noto-cjk and fonts-dejavu-core.
"""
import argparse
from pathlib import Path

from fontTools import subset


def encodable(codec: str, first: range, second: range) -> set[int]:
    found = set()
    for a in first:
        for b in second:
            try:
                found.update(map(ord, bytes((a, b)).decode(codec)))
            except UnicodeDecodeError:
                pass
    return found


def cut(source: Path, target: Path, characters: set[int], number: int = -1) -> None:
    options = subset.Options(layout_features=[], hinting=False, font_number=number, notdef_outline=True)
    font = subset.load_font(str(source), options)
    cutter = subset.Subsetter(options)
    cutter.populate(unicodes=characters)
    cutter.subset(font)
    subset.save_font(font, str(target), options)
    print(f"{target.name}: {target.stat().st_size / 1e6:.1f} MB")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--cjk", type=Path, default=Path("/usr/share/fonts/opentype/noto"))
    parser.add_argument("--mono", type=Path, default=Path("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"))
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    latin = {*range(0x20, 0x250), *range(0x2000, 0x2070), *range(0x2100, 0x2600), *range(0x3000, 0x3100),
             *range(0xFF00, 0xFFF0)}
    simplified = latin | encodable("gb2312", range(0xA1, 0xF8), range(0xA1, 0xFF))
    # Logs and world names may be in traditional Chinese; headings rarely are.
    both = simplified | encodable("big5", range(0xA1, 0xFA), range(0x40, 0xFF))
    simplified_chinese = 2  # face index of "Noto Sans CJK SC" in the collections
    cut(args.cjk / "NotoSansCJK-Regular.ttc", args.output / "ui-regular.otf", both, simplified_chinese)
    cut(args.cjk / "NotoSansCJK-Bold.ttc", args.output / "ui-bold.otf", simplified, simplified_chinese)
    cut(args.mono, args.output / "code.ttf", {*range(0x20, 0x2C00)})


if __name__ == "__main__":
    main()
