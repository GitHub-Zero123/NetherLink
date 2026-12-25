#!/usr/bin/env python3
"""Cut the web console's fonts to the characters it needs: the full CJK files are 20 MB each.

ui-regular, ui-bold and code hold what the interface itself shows, so that it opens quickly on a slow
link. ui-full has the Chinese of logs and names; the page loads it afterwards.

Usage: fonts.py <output directory> --text DIR... [--cjk DIR] [--mono FILE]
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
    parser.add_argument("--text", type=Path, nargs="+", required=True, help="sources with the interface's texts")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    latin = {*range(0x20, 0x250), *range(0x2000, 0x2070), *range(0x2100, 0x2600), *range(0x3000, 0x3100),
             *range(0xFF00, 0xFFF0)}
    chinese = encodable("gb2312", range(0xA1, 0xF8), range(0xA1, 0xFF)) | encodable("big5", range(0xA1, 0xFA), range(0x40, 0xFF))
    files = [file for folder in args.text for file in folder.rglob("*") if file.suffix in (".cpp", ".hpp", ".rml", ".rcss", ".js", ".html")]
    shown = {ord(character) for file in files for character in file.read_text(encoding="utf-8")}
    if len(shown) < 300:
        raise SystemExit("The interface's texts are not in --text")
    interface = {*range(0x20, 0x180), *range(0x2000, 0x2070), *range(0x2190, 0x2200), *range(0x3000, 0x3020), *range(0xFF00, 0xFF60)} | shown
    simplified_chinese = 2  # face index of "Noto Sans CJK SC" in the collections
    cut(args.cjk / "NotoSansCJK-Regular.ttc", args.output / "ui-regular.otf", interface, simplified_chinese)
    cut(args.cjk / "NotoSansCJK-Regular.ttc", args.output / "ui-full.otf", latin | chinese, simplified_chinese)
    cut(args.cjk / "NotoSansCJK-Bold.ttc", args.output / "ui-bold.otf", interface, simplified_chinese)
    cut(args.mono, args.output / "code.ttf", {*range(0x20, 0x2C00)} & (interface | set(range(0x2500, 0x2800))))


if __name__ == "__main__":
    main()
