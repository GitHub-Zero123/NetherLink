"""Regenerate the checked-in desktop icon atlas (and Win32 icon) with headless Edge or Chrome.

This is an artwork tool, not a build dependency. Slot order matches desktop.rml.
Run from anywhere: python tools/dev/gui_icons.py [--ico]
Set NLK_BROWSER to the browser executable when it is not in a standard place.
"""
import os
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GUI = ROOT / "src/host/gui"
WORK = ROOT / ".tmp/icons"
CELL = 48
MARK = ('<path d="M1 20 6 4h5L6 20zm12 0 5-16h5l-5 16z" fill="#6770ec"/>'
        '<path d="m6 4 7 16h5L11 4z" fill="#aaa2ff"/>')
GITHUB = 'M8 0C3.58 0 0 3.58 0 8c0 3.54 2.29 6.53 5.47 7.59.4.07.55-.17.55-.38 0-.19-.01-.82-.01-1.49-2.01.37-2.53-.49-2.69-.94-.09-.23-.48-.94-.82-1.13-.28-.15-.68-.52-.01-.53.63-.01 1.08.58 1.23.82.72 1.21 1.87.87 2.33.66.07-.52.28-.87.51-1.07-1.78-.2-3.64-.89-3.64-3.95 0-.87.31-1.59.82-2.15-.08-.2-.36-1.02.08-2.12 0 0 .67-.21 2.2.82A7.65 7.65 0 0 1 8 3.86c.68 0 1.36.09 2 .27 1.53-1.04 2.2-.82 2.2-.82.44 1.1.16 1.92.08 2.12.51.56.82 1.27.82 2.15 0 3.07-1.87 3.75-3.65 3.95.29.25.54.73.54 1.48 0 1.07-.01 1.93-.01 2.2 0 .21.15.46.55.38A8.01 8.01 0 0 0 16 8c0-4.42-3.58-8-8-8Z'


def line(path, width=1.6, box=16):
    """A stroked, white mask that RCSS tints."""
    return box, (f'<g fill="none" stroke="white" stroke-width="{width}" stroke-linecap="round" '
                 f'stroke-linejoin="round">{path}</g>')


def d(data):
    return f'<path d="{data}"/>'


CROSS = d("m4 4 8 8M12 4l-8 8")
ICONS = (
    (24, MARK),                                                     # 0 brand
    line(d("M2 3h12v10H2ZM6 3v10")),                                # 1 panel
    line('<circle cx="7" cy="7" r="4.5"/>' + d("m10.5 10.5 3 3")),  # 2 search
    line('<circle cx="8" cy="8" r="5.7"/><path d="M8 2.3a5.7 5.7 0 0 1 0 11.4z" fill="white"/>'),  # 3 theme
    (16, f'<path d="{GITHUB}" fill="white"/>'),                     # 4 github
    line(d("M1 5.5h8"), 1.1, 10),                                   # 5 minimize
    line('<rect x="1" y="1" width="8" height="8" rx="1.5"/>', 1.1, 10),  # 6 maximize
    line(d("m1 1 8 8M9 1 1 9"), 1.1, 10),                           # 7 window close
    line(d("M3 4.5h10M3 8h10M3 11.5h5.5")),                         # 8 logs
    line('<rect x="2.5" y="3" width="11" height="10" rx="2.2"/>' + d("M2.5 6.5h11M6.5 6.5V13")),  # 9 inspect
    line(d("m3 4.5 3.5 3.5L3 11.5M8.5 11.5H13")),                   # 10 code
    line(d("M2 8.5h2.5L6.5 4l3 8 1.7-3.5H14")),                     # 11 performance
    line('<circle cx="8" cy="8" r="5.5"/>' + d("M8 5v3l2 1.5")),    # 12 runs
    line(d("m2.5 4 2.5 2.5L7.5 4"), 1.3, 10),                       # 13 down
    line(d("m10 4-4 4 4 4")),                                       # 14 left
    line(d("m6 4 4 4-4 4")),                                        # 15 right
    line(d("M8 3.5v9M3.5 8h9")),                                    # 16 add
    line(d("m3 11 8-8 2 2-8 8H3Z")),                                # 17 edit
    line(d("m5 6.5 3-3 3 3M5 9.5l3 3 3-3")),                        # 18 switch
    line(d("m3 8 3.5 3.5L13 5")),                                   # 19 check
    line(d("M2 4h4l1.5 1.5H14V13H2Z")),                             # 20 folder
    line(CROSS),                                                    # 21 remove
    line(d("M3 3.5v3h3M3.3 6.5A5 5 0 1 1 3 9")),                    # 22 refresh
    line('<rect x="2" y="2.8" width="12" height="8" rx="1.8"/>' + d("M5.8 13.3h4.4")),  # 23 device
    line(d("M5 3.3v9.4L12.7 8z")),                                  # 24 play
    line('<rect x="1" y="3" width="6" height="6" rx="1"/>' + d("M3 3V1h6v6H7"), 1.1, 10),  # 25 restore
    line(d("M8 3v8M5 8l3 3 3-3M4 13h8")),                           # 26 latest
    line('<rect x="4" y="4" width="8" height="8" rx="1.5"/>'),      # 27 stop
    line(d("M3 4.5h10M3 8h7M3 11.5h4")),                            # 28 more lines
    line(d("M9 2 3.5 9H8l-1 5 5.5-7H8z")),                          # 29 bolt
    line(d("M2.3 5.5h2.5L6 3.7h4l1.2 1.8h2.5v7H2.3z") + '<circle cx="8" cy="8.8" r="2"/>'),  # 30 camera
    line(d("M3.5 8h.01M8 8h.01M12.5 8h.01"), 2.2),                  # 31 dots
)


def browser():
    candidates = [os.environ.get("NLK_BROWSER"),
                  r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",
                  r"C:\Program Files\Microsoft\Edge\Application\msedge.exe",
                  "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
                  shutil.which("chromium"), shutil.which("google-chrome")]
    for candidate in candidates:
        if candidate and Path(candidate).exists():
            return candidate
    raise SystemExit("No Edge or Chrome found; set NLK_BROWSER")


def chunks(png):
    at = 8
    while at < len(png):
        size = struct.unpack(">I", png[at:at + 4])[0]
        yield png[at + 4:at + 8], png[at + 8:at + 8 + size]
        at += size + 12


def crop(png, width, height):
    """Cuts the top-left corner out of an 8-bit RGBA PNG; headless windows have a minimum size."""
    head, data = None, b""
    for kind, body in chunks(png):
        if kind == b"IHDR":
            head = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            data += body
    full, _, depth, colour = head[0], head[1], head[2], head[3]
    if depth != 8 or colour != 6:
        raise SystemExit(f"Unexpected screenshot format: depth {depth}, colour type {colour}")
    raw, stride, previous, rows, at = zlib.decompress(data), full * 4, bytearray(full * 4), [], 0
    for _ in range(height):
        mode, row = raw[at], bytearray(raw[at + 1:at + 1 + stride])
        at += stride + 1
        for i in range(stride):
            left = row[i - 4] if i >= 4 else 0
            up = previous[i]
            corner = previous[i - 4] if i >= 4 else 0
            if mode == 1:
                row[i] = (row[i] + left) & 255
            elif mode == 2:
                row[i] = (row[i] + up) & 255
            elif mode == 3:
                row[i] = (row[i] + (left + up) // 2) & 255
            elif mode == 4:
                p = left + up - corner
                pa, pb, pc = abs(p - left), abs(p - up), abs(p - corner)
                row[i] = (row[i] + (left if pa <= pb and pa <= pc else up if pb <= pc else corner)) & 255
        previous = row
        rows.append(bytes(row[:width * 4]))

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(b"".join(b"\0" + r for r in rows), 9)) + chunk(b"IEND", b""))


def render(width, height, art):
    WORK.mkdir(parents=True, exist_ok=True)
    page, shot = WORK / "page.html", WORK / "shot.png"
    page.write_text(f'<style>html,body{{margin:0;overflow:hidden;background:transparent}}svg{{display:block}}</style>'
                    f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}">{art}</svg>',
                    encoding="utf-8")
    shot.unlink(missing_ok=True)
    subprocess.run([browser(), "--headless=new", "--disable-gpu", "--hide-scrollbars",
                    "--default-background-color=00000000", "--force-device-scale-factor=1",
                    f"--window-size={max(width, 800)},{max(height, 600)}", f"--user-data-dir={WORK / 'profile'}",
                    f"--screenshot={shot}", page.as_uri()], check=True, capture_output=True, timeout=120)
    return crop(shot.read_bytes(), width, height)


def atlas():
    cells = []
    for i, (box, content) in enumerate(ICONS):
        cells.append(f'<svg x="{(i % 8) * CELL}" y="{(i // 8) * CELL}" viewBox="0 0 {box} {box}" '
                     f'width="{CELL}" height="{CELL}">{content}</svg>')
    return "".join(cells)


def main():
    (GUI / "icons.png").write_bytes(render(8 * CELL, 4 * CELL, atlas()))
    print("wrote", GUI / "icons.png")
    if "--ico" not in sys.argv:
        return
    sizes = [16, 24, 32, 48, 64, 128, 256]
    header = struct.pack("<HHH", 0, 1, len(sizes))
    images = bytearray()
    for size in sizes:
        art = (f'<svg width="{size}" height="{size}" viewBox="0 0 24 24">'
               '<rect width="24" height="24" rx="5" fill="#1e2024"/>'
               f'<g transform="translate(2 2) scale(.83333)">{MARK}</g></svg>')
        blob = render(size, size, art)
        header += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32,
                              len(blob), 6 + 16 * len(sizes) + len(images))
        images.extend(blob)
    (GUI / "desktop.ico").write_bytes(header + images)
    print("wrote", GUI / "desktop.ico")


if __name__ == "__main__":
    main()
