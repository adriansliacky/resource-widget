"""Bakes everything the widget draws into resource-widget-data.h: glyphs, blended colours, card
corners, line shapes. Drawn by Pillow with the fonts and colours of the Python version it replaced
(tests/python_version.py), so the look is that version's, pixel for pixel. Only the list of apps
under RAM and the disk row are new.

The glyphs come from the Segoe UI Variable font of the Windows it runs on. That font is Microsoft's
and may not be passed on, so the generated file is not in the repository; build.ps1 makes it.
"""
import os

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
WIDTH, HEIGHT, CORNER = 480, 776, 13
ACCENT = (150, 190, 215, 255)
DIGITS = "0123456789"
FONTS = {  # name: (size, style, anchor, characters)
    "LABEL": (15, "Semibold Small", "ls", "GPUVMCNetworkDis\ue000"),
    "DETAIL": (14, "Regular Small", "ls", "".join(map(chr, range(32, 127))) + "°·↑…"),
    "VALUE": (30, "Semibold Display", "rs", DIGITS + "%/. GBKMs↓unavilbefr"),
    "KEY": (13, "Semibold Small", "ls", "GPUVMC\ue000"),
    "FIGURE": (18, "Semibold Text", "rs", DIGITS + "%° .G–"),
    "NET": (13, "Regular Small", "rm", DIGITS + " .KMB/s↓↑–"),
}
PAIRS = {"\ue000": "RA"}  # drawn as one glyph: these two overlap, and the overlap adds up
CLEAR = (0, 0, 0, 0)


def bgra(image):
    """Premultiplied 0xAARRGGBB words, what UpdateLayeredWindow takes."""
    data = image.convert("RGBa").tobytes("raw", "BGRa")
    return [int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]


def array(kind, name, values, fmt="{}"):
    lines, row = [], ""
    for v in values:
        item = fmt.format(v) + ","
        if len(row) + len(item) > 116:
            lines.append(row)
            row = ""
        row += item
    return f"static const {kind} {name}[] = {{\n" + "\n".join(lines + [row]) + "\n};\n"


def words(name, image_words):
    return array("UINT32", name, image_words, "0x{:08x}")


def fonts():
    glyphs, bits, out = [], bytearray(), ""
    for name, (size, style, anchor, chars) in FONTS.items():
        font = ImageFont.truetype(os.path.join(os.environ["WINDIR"], "Fonts", "SegUIVar.ttf"), size)
        font.set_variation_by_name(style)
        chars = sorted(set(chars))
        out += f"#define {name} {{{len(glyphs)}, {len(chars)}}}\n"
        for c in chars:
            text = PAIRS.get(c, c)
            advance = font.getlength(text)
            assert advance == int(advance), "the C code places glyphs on whole pixels"
            assert all(font.getlength(text + other) == advance + font.getlength(other) for other in chars), "kerning"
            im = Image.new("L", (100, 100))
            ImageDraw.Draw(im).text((50, 50), text, font=font, fill=255, anchor=anchor)
            box = im.getbbox() or (50, 50, 50, 50)
            pen = 50 - int(advance) if anchor[0] == "r" else 50
            glyphs.append((ord(c), len(bits), int(advance), box[0] - pen, box[1] - 50, box[2] - box[0], box[3] - box[1]))
            bits += im.crop(box).tobytes()
    out += "static const Glyph glyphs[] = {\n" + "\n".join(
        "{" + ", ".join(map(str, g)) + "}," for g in glyphs) + "\n};\n"
    return out + array("BYTE", "glyph_bits", bits)


def inks():
    """What a glyph pixel of each coverage ends up as, per ink colour, on the card or on the strip."""
    mask = Image.frombytes("L", (256, 1), bytes(range(256)))
    out = ""
    for name, grey in (("ON_CARD_LABEL", (190,) * 3), ("ON_CARD_DETAIL", (150,) * 3), ("ON_CARD_VALUE", (255,) * 3)):
        ink = Image.new("RGBA", mask.size, CLEAR)
        ImageDraw.Draw(ink).bitmap((0, 0), mask, grey + (255,))
        card = Image.new("RGBA", mask.size, (30, 30, 30, 205))
        card.alpha_composite(ink)
        out += words(name, bgra(card))
    for name, colour in (("ON_STRIP_KEY", (190,) * 3), ("ON_STRIP_VALUE", (255,) * 3), ("ON_STRIP_NET", (230,) * 3),
                         ("ON_STRIP_ARROW", ACCENT[:3])):
        strip = Image.new("RGBA", mask.size, (0, 0, 0, 1))
        ImageDraw.Draw(strip).bitmap((0, 0), mask, colour + (255,))
        out += words(name, bgra(strip))
    return out


def card():
    im = Image.new("RGBA", (WIDTH, HEIGHT), CLEAR)
    ImageDraw.Draw(im).rounded_rectangle((0, 0, WIDTH - 1, HEIGHT - 1), radius=12,
                                         fill=(30, 30, 30, 205), outline=(255, 255, 255, 28))
    px, n = bgra(im), CORNER
    out = f"#define CORNER {n}\n#define CARD 0x{px[HEIGHT // 2 * WIDTH + 200]:08x}\n#define EDGE 0x{px[200]:08x}\n"
    out += words("corners", [px[y * WIDTH + x] for y in list(range(n)) + list(range(HEIGHT - n, HEIGHT))
                             for x in list(range(n)) + list(range(WIDTH - n, WIDTH))])
    for name, alpha in (("FILL", 30), ("TRACK", 30)):  # under the line; the empty part of a meter
        base = Image.new("RGBA", (1, 1), (30, 30, 30, 205))
        base.alpha_composite(Image.new("RGBA", (1, 1), (ACCENT[:3] if name == "FILL" else (255,) * 3) + (alpha,)))
        out += f"#define CARD_{name} 0x{bgra(base)[0]:08x}\n"
    out += f"#define STRIP_BASE 0x{bgra(Image.new('RGBA', (1, 1), (0, 0, 0, 1)))[0]:08x}\n"
    out += f"#define STRIP_TRACK 0x{bgra(Image.new('RGBA', (1, 1), (255, 255, 255, 30)))[0]:08x}\n"
    return out + f"#define ACCENT 0x{bgra(Image.new('RGBA', (1, 1), ACCENT))[0]:08x}\n"


def bars():
    """Left and right inset of each row of a rounded bar, by its width; the last entry fits all wider ones."""
    out = ""
    for name, radius, rows in (("panel_bar", 2, 4), ("strip_bar", 1, 3)):
        table = []
        for extent in range(2, 440):  # x1 - x0; both ends are drawn
            im = Image.new("L", (extent + 5, rows))
            ImageDraw.Draw(im).rounded_rectangle((2, 0, 2 + extent, rows - 1), radius=radius, fill=255)
            entry = []
            for y in range(rows):
                box = im.crop((0, y, im.width, y + 1)).getbbox()
                assert set(im.crop((box[0], y, box[2], y + 1)).tobytes()) == {255}
                entry += [box[0] - 2, extent + 3 - box[2]]
            table.append(entry)
        while len(table) > 1 and table[-1] == table[-2]:
            table.pop()
        out += f"#define {name.upper()}_SIZES {len(table)}\n#define {name.upper()}_ROWS {rows}\n"
        out += array("signed char", name, [v for entry in table for v in entry])
    return out


def lines():
    """Pixel spans of a 2 px wide graph segment, by its x step (6 or 7) and y step (-36..36)."""
    index, spans = [], []
    for dx in (6, 7):
        for dy in range(-36, 37):
            shapes = set()
            for x in (24, 193, 449):
                im = Image.new("L", (WIDTH, 100))
                ImageDraw.Draw(im).line([(x, 50), (x + dx, 50 + dy)], fill=255, width=2)
                top, bottom = im.getbbox()[1::2]
                shape = [top - 50, bottom - top]
                for y in range(top, bottom):
                    box = im.crop((0, y, WIDTH, y + 1)).getbbox()
                    assert set(im.crop((box[0], y, box[2], y + 1)).tobytes()) == {255}
                    shape += [box[0] - x, box[2] - x]
                shapes.add(tuple(shape))
            assert len(shapes) == 1, (dx, dy)
            index.append(len(spans))
            spans += shapes.pop()
    return array("UINT16", "line_index", index) + array("signed char", "line_spans", spans)


if __name__ == "__main__":
    with open(os.path.join(HERE, "resource-widget-data.h"), "w", encoding="ascii", newline="\n") as f:
        f.write("// Generated by gen.py; do not edit.\n" + fonts() + inks() + card() + bars() + lines())
