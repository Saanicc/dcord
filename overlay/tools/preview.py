#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Draws the overlay previews tests/preview.cpp wrote (<dir>/*.txt) to <dir>/*.png, over a
dim game-like backdrop, with the overlay's art (app/assets/overlay) and the app's font.
Labels approximate PUI fonts and respect recorded vertical alignment.
Scenes render at 2x to preserve the pill's half-pixel geometry."""
import glob
import os
import sys

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(__file__)
ART = os.path.join(HERE, "../../app/assets/overlay")
BOLD = os.path.join(HERE, "../../app/third_party/fonts/NunitoSans-Bold.ttf")
REGULAR = next((p for p in (
    "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
) if os.path.isfile(p)), "DejaVuSans.ttf")  # the preview only


def console_width(text, size):
    """Match discord_app.inc help_width: conservative PUI advances, one per codepoint."""
    return size * sum(0.3 if c == " " else 0.35 if c in "ilI.,:;'!|" else
                      1.0 if c in "mwMW@" or ord(c) >= 128 else 0.7 for c in text)


def console_line(text, size, width):
    # MaxLineCount=1 applies to every worker label, including authored newlines.
    line = text.split("\n", 1)[0]
    if console_width(line, size) <= width:
        return line
    while line and console_width(line + "…", size) > width:
        line = line[:-1]
    return line + "…"


def tinted(img, tint):
    r, g, b, a = (int(round(v * 255)) for v in tint)
    px = img.split()
    out = [p.point(lambda v, m=m: v * m // 255) for p, m in zip(px, (r, g, b, a))]
    return Image.merge("RGBA", out)


def avatar(size):
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    ImageDraw.Draw(img).ellipse((0, 0, size - 1, size - 1), fill=(120, 140, 200, 255))
    return img


def render(txt):
    scale = 2
    screen = Image.new("RGBA", (1920 * scale, 1080 * scale), (40, 60, 90, 255))
    d0 = ImageDraw.Draw(screen)
    for y in range(1080 * scale):  # a game-ish gradient
        d0.line((0, y, 1920 * scale, y), fill=(30 + y // (20 * scale), 50 + y // (30 * scale), 80 + y // (25 * scale), 255))
    for line in open(txt, encoding="utf-8"):
        f = line.rstrip("\n").split("\t")
        kind, x, y, w, h = f[0], *map(float, f[1:5])
        valign = int(f[12]) if len(f) > 12 else 2
        path, tint, size, weight, ink, align, text = f[5], f[6], float(f[7]), int(f[8]), f[9], int(f[10]), f[11]
        text = text.replace("\\n", "\n")
        size *= scale
        box = (int(round(x * scale)), int(round(y * scale)), max(1, int(round(w * scale))), max(1, int(round(h * scale))))
        if kind == "i":
            name = os.path.basename(path)
            if "/av/" in path:
                img = avatar(box[2])
            elif path and os.path.isfile(path):
                # Runtime PNGs (including lab *-pill.png) are scene widgets: composite
                # in recorded order, behind native labels, rather than leave as sidecars.
                img = Image.open(path).convert("RGBA")
            elif name and os.path.isfile(os.path.join(os.path.dirname(txt), name)):
                img = Image.open(os.path.join(os.path.dirname(txt), name)).convert("RGBA")
            elif name and os.path.isfile(os.path.join(os.path.dirname(txt), "pill", name)):
                img = Image.open(os.path.join(os.path.dirname(txt), "pill", name)).convert("RGBA")
            elif not name or not os.path.exists(os.path.join(ART, name)):
                continue
            else:
                img = Image.open(os.path.join(ART, name)).convert("RGBA")
            img = tinted(img.resize((box[2], box[3]), Image.LANCZOS), tuple(map(float, tint.split(","))))
            screen.alpha_composite(img, (box[0], box[1]))
        elif kind == "p":
            panel = Image.new("RGBA", (box[2], box[3]), tuple(int(round(v * 255)) for v in map(float, tint.split(","))))
            screen.alpha_composite(panel, (box[0], box[1]))
        elif kind == "l" and text:
            font = ImageFont.truetype(BOLD if weight in (1, 3) else REGULAR, max(8, int(size)))
            col = tuple(int(round(v * 255)) for v in map(float, ink.split(",")))
            if col[3] == 0:  # inkless labels only measure text (the console draws nothing)
                continue
            lines = [console_line(text, size, box[2])]
            line_height = size * 1.1
            block_height = line_height * len(lines)
            top = box[1] + (box[3] - block_height) / 2 if valign == 2 else box[1] if valign == 0 else box[1] + box[3] - block_height
            pad = max(32, int(size) * 2)
            x0 = max(0, box[0] - pad)
            y0 = max(0, int(min(box[1], top)) - pad)
            x1 = min(screen.width, box[0] + box[2] + pad)
            y1 = min(screen.height, int(max(box[1] + box[3], top + block_height)) + pad)
            if x1 > x0 and y1 > y0:
                layer = Image.new("RGBA", (x1 - x0, y1 - y0), (0, 0, 0, 0))
                d = ImageDraw.Draw(layer)
                for index, line in enumerate(lines):
                    tw = d.textlength(line, font=font)
                    while tw > box[2] and len(line) > 1:  # PUI ends long text in an ellipsis
                        line = line[:-2] + "…"
                        tw = d.textlength(line, font=font)
                    tx = box[0] if align == 0 else box[0] + (box[2] - tw) / 2 if align == 1 else box[0] + box[2] - tw
                    d.text((tx - x0, top - y0 + index * line_height + size / 2), line, font=font, fill=col, anchor="lm")
                if os.environ.get("OVERLAY_PREVIEW_BOXES"):
                    d.rectangle((box[0] - x0, box[1] - y0, box[0] + box[2] - x0, box[1] + box[3] - y0), outline=(255, 0, 255, 60))
                screen.alpha_composite(layer, (x0, y0))
    out = txt[:-4] + ".png"
    screen.resize((1920, 1080), Image.LANCZOS).convert("RGB").save(out)
    return out


if __name__ == "__main__":
    for txt in sorted(glob.glob(os.path.join(sys.argv[1] if len(sys.argv) > 1 else ".", "*.txt"))):
        print(render(txt))
