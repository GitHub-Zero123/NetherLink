"""Regenerate the checked-in desktop atlas and Win32 icon using Playwright + Edge.

This is an artwork tool, not a build dependency. Slot order matches desktop.rml.
"""
from pathlib import Path
import struct

from playwright.sync_api import sync_playwright

GUI = Path(__file__).resolve().parents[2] / "src/host/gui"
MARK = ('<path d="M1 20 6 4h5L6 20zm12 0 5-16h5l-5 16z" fill="#6770ec"/>'
        '<path d="m6 4 7 16h5L11 4z" fill="#aaa2ff"/>')
GITHUB = 'M8 0C3.58 0 0 3.58 0 8c0 3.54 2.29 6.53 5.47 7.59.4.07.55-.17.55-.38 0-.19-.01-.82-.01-1.49-2.01.37-2.53-.49-2.69-.94-.09-.23-.48-.94-.82-1.13-.28-.15-.68-.52-.01-.53.63-.01 1.08.58 1.23.82.72 1.21 1.87.87 2.33.66.07-.52.28-.87.51-1.07-1.78-.2-3.64-.89-3.64-3.95 0-.87.31-1.59.82-2.15-.08-.2-.36-1.02.08-2.12 0 0 .67-.21 2.2.82A7.65 7.65 0 0 1 8 3.86c.68 0 1.36.09 2 .27 1.53-1.04 2.2-.82 2.2-.82.44 1.1.16 1.92.08 2.12.51.56.82 1.27.82 2.15 0 3.07-1.87 3.75-3.65 3.95.29.25.54.73.54 1.48 0 1.07-.01 1.93-.01 2.2 0 .21.15.46.55.38A8.01 8.01 0 0 0 16 8c0-4.42-3.58-8-8-8Z'
# Monochrome masks are tinted by RCSS; the two-colour brand keeps its own palette.
PATHS = (
    None,  # brand
    "M2 3h14v12H2ZM7 3v12",  # sidebar
    "M13 7.5a5.5 5.5 0 1 1-11 0 5.5 5.5 0 1 1 11 0Zm-1.6 4L16 16",
    "M9 2a7 7 0 1 0 .01 0M9 2v14M12 5v8M14 7v4",  # theme
    None,  # GitHub
    "M4 9h10", "M4 4h10v10H4Z", "m4 4 10 10M4 14 14 4",
    "m2 4 5 5-5 5m7 0h7",  # logs
    "M7 2H2v5M11 2h5v5M2 11v5h5M16 11v5h-5M6 6h6v6H6Z",
    "m5 5-4 4 4 4m8-8 4 4-4 4M11 3 7 15",
    "M1 9h4l3-6 3 12 2-6h4",
    "M2 4h5v3H2ZM9 11h7v3H9ZM2 10v4M16 4v4",
    "m5 7 4 4 4-4", "m11 4-5 5 5 5", "m7 4 5 5-5 5",
    "M9 3v12M3 9h12",  # add
    "m3 12 10-10 3 3L6 15l-4 1Zm8-8 3 3",
    "m2 5 7-3 7 3-7 3Zm0 4 7 3 7-3M2 13l7 3 7-3",
    "m3 9 4 4 8-8",
    "M2 4h5l2 2h7v9H2ZM2 8h14",
    "M7 4h.1M11 4h.1M7 9h.1M11 9h.1M7 14h.1M11 14h.1",
    "M3 3v4h4M3.2 7A6 6 0 1 1 4 13",
    "M6 1.5h6q2 0 2 2v11q0 2-2 2H6q-2 0-2-2v-11q0-2 2-2M8 14h2",
    "M5 3v12l10-6Z",  # execute
    "M3 6h9v9H3ZM6 6V3h9v9h-3",  # restore
    "M9 2v10m-4-4 4 4 4-4M3 15h12",
    "M5 5h8v8H5Z",
    "M3 5h12M3 9h8M3 13h5",
)


def atlas():
    cells = []
    for i, path in enumerate(PATHS):
        size = 24 if i == 0 else 16 if i == 4 else 18
        if i == 0:
            content = MARK
        elif i == 4:
            content = f'<path d="{GITHUB}" fill="white"/>'
        else:
            content = (f'<path d="{path}" fill="none" stroke="white" stroke-width="{2.3 if i == 21 else 1.5}" '
                       'stroke-linecap="round" stroke-linejoin="round"/>')
        cells.append(f'<svg x="{(i % 8)*48}" y="{(i // 8)*48}" viewBox="0 0 {size} {size}" '
                     f'width="48" height="48">{content}</svg>')
    return "".join(cells)


def main():
    with sync_playwright() as pw:
        browser = pw.chromium.launch(channel="msedge", headless=True)
        page = browser.new_page()

        def render(width, height, art):
            page.set_viewport_size({"width": width, "height": height})
            page.set_content(f'<style>body{{margin:0}}</style><svg xmlns="http://www.w3.org/2000/svg" '
                             f'width="{width}" height="{height}">{art}</svg>')
            return page.screenshot(omit_background=True)

        (GUI / "icons.png").write_bytes(render(384, 192, atlas()))
        sizes = [16, 24, 32, 48, 64, 128, 256]
        header = struct.pack("<HHH", 0, 1, len(sizes))
        images = bytearray()
        for size in sizes:
            art = ('<svg width="100%" height="100%" viewBox="0 0 24 24">'
                   '<rect width="24" height="24" rx="5" fill="#1e2024"/>'
                   f'<g transform="translate(2 2) scale(.83333)">{MARK}</g></svg>')
            blob = render(size, size, art)
            header += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32,
                                  len(blob), 6 + 16 * len(sizes) + len(images))
            images.extend(blob)
        (GUI / "desktop.ico").write_bytes(header + images)
        browser.close()


if __name__ == "__main__":
    main()
