"""Owned, deterministic screen generators shared by the two manual UCT benchmarks."""

from dataclasses import dataclass, field
from functools import lru_cache
import hashlib
import math
import os
from pathlib import Path
import random

from PIL import Image, ImageColor, ImageDraw, ImageFont


SUITES = ("quick", "desktop", "reading", "stress", "shading", "full")
FONTS = ("arial arialbd calibri calibrib segoeui segoeuib segoeuil tahoma "
         "verdana trebuc georgia times consola cour").split()
COLORS = [
    ("#fbfbfb", "#171717", "#666666"), ("#fff3e1", "#342107", "#c07020"),
    ("#122336", "#e8faff", "#778ba5"), ("#121212", "#efefef", "#6e6e6e"),
    ("#141928", "#ead72f", "#a89642"), ("#fffdee", "#912427", "#b76868"),
]
SIZES = [(1184, 734, 12, 10), (1366, 768, 13, 9), (1600, 900, 17, 14), (1892, 997, 19, 15)]


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


@lru_cache(maxsize=96)
def typeface(family, pixels):
    return ImageFont.truetype(str(Path(os.environ["WINDIR"]) / "Fonts" / (family + ".ttf")), pixels)


@dataclass
class Screen:
    name: str
    group: str
    paper: Image.Image
    words: list[dict] = field(default_factory=list)

    def __post_init__(self):
        self.image = self.paper.copy()
        self.ink = Image.new("L", self.image.size)
        self.canvas = ImageDraw.Draw(self.image)
        self.mask = ImageDraw.Draw(self.ink)

    def line(self, x, y, text, face, px, color, row):
        font = typeface(face, px)
        gap = math.ceil(font.getlength(" "))
        for word in text.split():
            length = math.ceil(font.getlength(word))
            self.word(x + length // 2, y, word, face, px, color, row)
            x += length + gap

    def word(self, x, y, text, face, px, color, row):
        font = typeface(face, px)
        args = dict(font=font, anchor="mm")
        outer = self.canvas.textbbox((x, y), text, **args)
        self.canvas.text((x, y), text, **args, fill=color)
        self.mask.text((x, y), text, **args, fill=255)
        local = self.ink.crop(outer).getbbox()
        if local is None:
            raise ValueError(f"Missing reference ink for {text!r}")
        left, top = outer[0] + local[0], outer[1] + local[1]
        width, height = local[2] - local[0], local[3] - local[1]
        if left < 0 or top < 0 or left + width > self.image.width or top + height > self.image.height:
            raise ValueError(f"Clipped reference in {self.name}")
        self.words.append(dict(text=text, box=[left, top, width, height], center=[x, y],
                               fontPx=px, row=row, ink=list(ImageColor.getrgb(color)),
                               paper=list(self.paper.getpixel((x, y)))))


def stress(i, j):
    """The 96-screen retry experiment, including jitter and sparse distractors."""
    rng = random.Random(9380721 + 94601 * i + 83224 * j)
    digits = (2, 2, 3, 4)[i % 4]
    kind = ("money", "numbers", "similar", "weak", "neighbor", "letters")[i // 4]
    w, h, cols, rows = SIZES[j]
    px = rng.choice([15, 17, 18, 19, 21, 24, 26, 28])
    if digits >= 4:
        px = min(px, 22)
    face = rng.choice(FONTS)
    bg, fg, weak = rng.choice(COLORS)
    case = Screen(f"{kind}_{i:02}_{j}_{face}_{px}", kind, Image.new("RGB", (w, h), bg))
    for k in range(cols * rows):
        r, c = divmod(k, cols)
        x = round(w * (c + .5) / cols)
        y = round(h * (r + .5) / rows)
        value = f"{rng.randrange(10 ** digits):0{digits}d}"
        if kind == "neighbor":
            value = (("0", "1", "7", "8", "99", "64")[k % 6] * digits)[:digits]
        if kind == "letters":
            value = rng.choice("ACEFGHJKLMNPRSUVWXY") + value[1:]
        ink = fg
        if k >= 9:
            rare = k % [17, 23, 37, 43][j] == 11
            if kind == "money" and rare:
                value = rng.choice(["-", "+", "€", "$", "£", "−", ""]) + value
            if kind == "numbers" and rare:
                value = value[:-1] + rng.choice([".", ":", ",", "'", "/", ";", "°"]) + value[-1]
            if kind == "similar" and rare:
                pos = rng.randrange(digits)
                value = value[:pos] + rng.choice("ºOBDSZIloEs£AqQBGg") + value[pos + 1:]
            if kind == "weak" and (rare or k % 8 == 4):
                ink = weak
                if k % 3 == 0:
                    value = value[:-1] + "." + value[-1]
            if kind == "neighbor" and k % 27 == 12:
                value = "6" * (digits - 1) + "9"
        if j in (1, 3):
            x += rng.randrange(-5, 6)
            y += rng.randrange(-4, 5) + round(3 * math.sin(5.5 * x / w))
        case.word(x, y, value, face, px, ink, r)
    return case


def paragraph(i):
    bg, fg, _ = COLORS[i % len(COLORS)]
    face = ("segoeui", "arial", "georgia", "tahoma", "consola", "calibri")[i % 6]
    px = (22, 16, 26, 14, 21, 18)[i % 6]
    lines = [
        "The morning service stops at every station.",
        "Read the small print before the next stop.",
        "Save the file before closing the window.",
        "An open door lets light into the library.",
        "Monday 09:15 Platform B5 Route 017",
        "Balance £14.54 Credit $19.32 Fee 0.75%",
        "Version 1.02 File report_2026.log",
        "Istanbul London Berlin Madrid Paris",
    ]
    case = Screen(f"page_{face}_{px}", "prose", Image.new("RGB", (960, 520), bg))
    for r, line in enumerate(lines):
        case.line(42, 50 + r * 55, line, face, px, fg, r)
    return case


def reading_cases():
    # The same source text at three scales separates resolution from content.
    paragraph_lines = (
        "The new timetable starts on Friday. Keep your ticket until you reach the exit.",
        "Take the footbridge to platform seven and follow the signs to Lake Street.",
        "For the early service, doors close two minutes before the time shown below.",
        "Passengers with luggage can take the lift beside the information desk.",
        "A quiet waiting room is available at the north end of the station.",
        "Our afternoon service calls at West Park, Union Square and South Pier.",
        "The last return train on Sunday leaves at 19:32 and arrives at 20:05.",
        "Please read the printed ticket again if the departure time changes.",
    )
    for w, h in ((1280, 720), (1920, 1080), (3840, 2160)):
        case = Screen(f"notice_{w}", "notices", Image.new("RGB", (w, h), "#faf9f6"))
        scale = w / 1280
        case.line(round(64 * scale), round(76 * scale), "Passenger information", "segoeuib",
                  round(36 * scale), "#142b44", 0)
        for i, line in enumerate(paragraph_lines, 1):
            case.line(round(64 * scale), round((100 + i * 61) * scale), line,
                      "georgia", round(25 * scale), "#202126", i)
        yield case

    for px, dark in ((11, False), (12, True), (14, False)):
        bg, fg, _ = COLORS[2 if dark else 0]
        case = Screen(f"small_type_{px}", "small_type", Image.new("RGB", (1024, 640), bg))
        for i, line in enumerate(paragraph_lines):
            case.line(29, 36 + 40 * i, line, "segoeui", px, fg, i)
        case.line(29, 480, "Copy    CTRL+C    Zoom    125%    Page    1/3", "tahoma", px, fg, 8)
        case.line(29, 546, "File  view_019.txt  Type  Text  Size  12.5 KB", "consola", px, fg, 9)
        yield case

    identifiers = (
        r"C:\Reports\North_Station\Archive\2026-12-09\departures-v17.csv",
        "https://example.org/travel/timetable?route=019&departure=19%3A32",
        "departure_confirmation_a2b143d5f5024a80a9123c49d67fd1db.pdf",
        "item_00169_invoice_02_total_14.54_EUR_verified_2026-12-09.txt",
        '{"platform":"B5","arrives":"18:09","booking":"00019460","seats":[7,8,9]}',
        "The same line length with shorter words provides a reading control.",
    )
    for dark in (False, True):
        bg, fg, _ = COLORS[3 if dark else 0]
        case = Screen(f"identifiers_{int(dark)}", "identifiers", Image.new("RGB", (1600, 600), bg))
        for i, line in enumerate(identifiers):
            case.line(36, 55 + 84 * i, line, "consola", 24, fg, i)
        yield case

    for dark in (False, True):
        bg, fg, _ = COLORS[2 if dark else 1]
        case = Screen(f"prices_{int(dark)}", "prices", Image.new("RGB", (1440, 900), bg))
        rng = random.Random(3711)
        for i in range(108):
            hour, minute = rng.randrange(24), rng.randrange(60)
            amount = f"{rng.randrange(20):02}.{rng.randrange(100):02}"
            value = (f"{hour:02}:{minute:02}", "$" + amount, "£" + amount, amount + "%")[i % 4]
            if i < 4:
                value = ("14.54", "19:32", "0.05", "-3.70")[i]
            case.word(80 + i % 9 * 160, 38 + i // 9 * 75, value, "arial", 24, fg, i // 9)
        yield case

    for cells, cols, w, h in ((96, 12, 1366, 768), (240, 16, 1920, 1080)):
        case = Screen(f"scores_{cells}", "scores", Image.new("RGB", (w, h), "#f6f6f6"))
        rng = random.Random(9401)
        for i in range(cells):
            row, col = divmod(i, cols)
            case.word(round((col + .5) * w / cols), round((row + .5) * h / (cells // cols)),
                      f"{rng.randrange(100):02}", "arial", 22, "#181818", row)
        yield case


def surface(i):
    dark = i % 2
    style = ("flat", "gradient", "gradient_y", "step", "noise", "texture")[i // 2]
    w, h = 920, 450
    rng = random.Random(749012 + i)
    paper = Image.new("RGB", (w, h))
    bg = (16, 23, 32) if dark else (244, 240, 235)
    ink = "#fffadd" if dark else "#121316"
    if style == "flat":
        paper.paste(bg, (0, 0, w, h))
    else:
        def shade(x, y):
            if style == "gradient":
                return round(54 * (x % 184) / 184)
            if style == "gradient_y":
                return round(54 * (y % 75) / 75)
            if style == "step":
                return 48 if x % 184 > 92 else 0
            if style == "noise":
                return rng.randrange(8)
            return 52 * ((x // 6 + y // 7) % 2)

        palette = [tuple(t + (n if dark else -n) for t in bg) for n in range(55)]
        paper.putdata([palette[shade(x, y)] for y in range(h) for x in range(w)])
    case = Screen(f"{style}_{'dark' if dark else 'light'}", "shading", paper)
    words = "read scale edit gold light fee code edge ring help".split()
    for k in range(30):
        r, c = divmod(k, 5)
        case.word(c * 184 + 92, r * 75 + 37, words[k % len(words)], "segoeuib", 24, ink, r)
    return case


def control(marked):
    paper = Image.new("RGB", (960, 540), "#f6f4ef")
    if marked:
        draw = ImageDraw.Draw(paper)
        for y in range(20, 540, 52):
            draw.line((30, y, 930, y), fill="#bababf", width=1)
        for x in range(30, 960, 150):
            draw.line((x, 20, x, 488), fill="#bababf", width=1)
    return Screen("rules" if marked else "blank", "control", paper)


def screens(suite):
    if suite not in SUITES:
        raise ValueError(suite)
    if suite == "quick":
        yield paragraph(0)
        yield stress(0, 0)
        yield stress(4, 2)
        yield stress(18, 1)
        yield surface(2)
        yield surface(7)
        yield control(False)
        yield control(True)
    if suite in ("desktop", "full"):
        for i in range(6):
            yield paragraph(i)
        yield control(False)
        yield control(True)
    if suite in ("shading", "desktop", "full"):
        for i in range(12):
            yield surface(i)
    if suite in ("reading", "full"):
        yield from reading_cases()
    if suite in ("stress", "full"):
        for i in range(24):
            for j in range(4):
                yield stress(i, j)
