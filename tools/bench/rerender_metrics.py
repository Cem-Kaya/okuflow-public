"""Score native snapshots, not text inferred from the reference layout."""

from collections import Counter
import math
from pathlib import Path
from PIL import Image, ImageChops as ops, ImageFilter

from ocr_metrics import assign, location_scores, ratio, summarize


def at_least(channel, limit):
    return channel.point([0] * limit + [255] * (256 - limit))


def count(binary):
    return binary.histogram()[255]


def expand(mask):
    return mask.filter(ImageFilter.MaxFilter(3))


def masked_error(delta, mask):
    return sum((i % 256) * n for i, n in enumerate(delta.histogram(mask=mask)))


def load(folder: Path, name, mode):
    with Image.open(folder / name) as image:
        return image.convert(mode)


def pixel_scores(paper, source, reference, layer, painted):
    if len({image.size for image in (paper, source, reference, layer, painted)}) != 1:
        raise ValueError("Snapshot dimensions differ from the fixture")
    # Controlled backgrounds vary by at most 54 intensity levels. The 80
    # threshold selects a contrasting stroke, not a solid rectangle on paper.
    # Alpha excludes untouched source letters even if their color is perfect.
    opaque = at_least(layer.getchannel("A"), 128)
    target = at_least(reference, 128)
    contrast = ops.difference(painted.convert("L"), paper.convert("L"))
    stroke = ops.darker(opaque, at_least(contrast, 80))
    near_target, near_stroke = expand(target), expand(stroke)
    untouched = ops.invert(ops.lighter(near_target, near_stroke))
    delta = ops.difference(paper, painted)
    red, green, blue = delta.split()
    changed = at_least(ops.lighter(ops.lighter(red, green), blue), 9)
    overlap = ops.darker(stroke, at_least(reference, 245))
    return {
        "referenceInk": count(target),
        "renderedInk": count(stroke),
        "intersection": count(ops.darker(target, stroke)),
        "alignedReference": count(ops.darker(target, near_stroke)),
        "alignedRendered": count(ops.darker(stroke, near_target)),
        "uncoveredReference": count(ops.subtract(target, opaque)),
        "inkPixelsScored": count(overlap),
        "inkError": masked_error(ops.difference(painted, source), overlap),
        "paperPixelsScored": count(untouched),
        "paperError": masked_error(delta, untouched),
        "changedPaperPixels": count(ops.darker(untouched, changed)),
    }


def layout_scores(truth, geometry):
    drawn = [word for word in geometry if word["drawn"]]
    matches = assign(truth, drawn)
    scores = location_scores(truth, drawn, matches)
    scores["omissionsByReason"] = dict(Counter(
        word.get("reason") or "unspecified" for word in geometry if not word["drawn"]))
    centers = gaps = 0
    center_error = gap_error = 0.0
    previous = None
    for i in scores["correctIndices"]:
        x, y, w, h = truth[i]["box"]
        a, b, c, d = matches[i]["box"]
        center_error += math.hypot(x + w / 2 - a - c / 2, y + h / 2 - b - d / 2)
        centers += 1
        if previous and previous[0] + 1 == i and truth[previous[0]]["row"] == truth[i]["row"]:
            gap_error += abs((x - previous[1]) - (a - previous[2]))
            gaps += 1
        previous = i, x + w, a + c
    scores.update(omitted=len(geometry) - len(drawn), washes=sum(w["wash"] for w in drawn),
                  centers=centers, centerError=center_error, gaps=gaps, gapError=gap_error)
    return scores


def measure_render(inputs, folder, case, row):
    name = case["name"]
    return {
        **layout_scores(case["words"], row["geometry"]),
        **pixel_scores(load(inputs, name + ".paper.png", "RGB"), load(inputs, name + ".png", "RGB"),
                       load(inputs, name + ".ink.png", "L"), load(folder, name + ".layer.png", "RGBA"),
                       load(folder, name + ".painted.png", "RGB")),
        "outlines": row["outlines"],
    }


def summarize_render(rows):
    s = summarize(rows)
    reasons = Counter()
    for row in rows:
        reasons.update(row["omissionsByReason"])
    s.update(
        omissionsByReason=dict(sorted(reasons.items())),
        inkIoU=ratio(s["intersection"], s["renderedInk"] + s["referenceInk"] - s["intersection"]),
        recall1px=ratio(s["alignedReference"], s["referenceInk"]),
        precision1px=ratio(s["alignedRendered"], s["renderedInk"]),
        uncoveredRate=ratio(s["uncoveredReference"], s["referenceInk"]),
        paperMeanError=ratio(s["paperError"], 3 * s["paperPixelsScored"]),
        changedPaperRate=ratio(s["changedPaperPixels"], s["paperPixelsScored"]),
        inkMeanError=ratio(s["inkError"], 3 * s["inkPixelsScored"]),
        centerErrorPx=ratio(s["centerError"], s["centers"]),
        gapErrorPx=ratio(s["gapError"], s["gaps"]),
    )
    return s
