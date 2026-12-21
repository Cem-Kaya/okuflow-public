"""One-to-one location scores and order-sensitive text scores. No OCR dependencies."""

import math
from statistics import median
from unicodedata import normalize


def clean(text):
    # Preserve case, accents, signs, leading zeroes and decimal points.
    return " ".join(normalize("NFC", text).split())


def edits(expected, actual):
    """Unit-cost Levenshtein distance over a string or a list of words."""
    # Trim identical runs. A single typo on a 4K page should not require a
    # full-page dynamic programming table. Works on both strings and words.
    if len(expected) > len(actual):
        expected, actual = actual, expected
    start = end = 0
    while start < len(expected) and expected[start] == actual[start]:
        start += 1
    if start == len(expected):
        return len(actual) - start
    while end < len(expected) - start and expected[-end - 1] == actual[-end - 1]:
        end += 1
    expected = expected[start:len(expected) - end]
    actual = actual[start:len(actual) - end]
    previous = list(range(len(expected) + 1))
    for i, token in enumerate(actual, 1):
        current = [i]
        for j, ref in enumerate(expected, 1):
            current.append(min(previous[j] + 1, current[-1] + 1, previous[j - 1] + (ref != token)))
        previous = current
    return previous[-1]


def assign(truth, predictions):
    """Map each observed center to its nearest cell without looking at the text.

    One observation can claim at most one reference and vice versa. Keep the
    nearest prediction in a collision. All unused observations count as extras.
    """
    matches = {}
    for candidate in predictions:
        x, y, width, height = candidate["box"]
        if width <= 0 or height <= 0 or not all(map(math.isfinite, candidate["box"])):
            continue
        cx, cy = x + width / 2, y + height / 2
        distance, index = min((((cx - word["center"][0]) ** 2 + (cy - word["center"][1]) ** 2, i)
                               for i, word in enumerate(truth)), default=(math.inf, -1))
        if index < 0 or distance > (1.5 * truth[index]["fontPx"]) ** 2:
            continue
        if index not in matches or distance < matches[index][0]:
            matches[index] = distance, candidate
    return {idx: word for idx, (_, word) in matches.items()}


def location_scores(truth, predictions, matches=None):
    if matches is None:
        matches = assign(truth, predictions)
    correct = sorted(i for i, word in matches.items() if clean(word["text"]) == clean(truth[i]["text"]))
    return {
        "cells": len(truth),
        "observations": len(predictions),
        "exact": len(correct),
        "missing": len(truth) - len(matches),
        "substitutions": len(matches) - len(correct),
        "extras": len(predictions) - len(matches),
        "correctIndices": correct,
    }


def measure_ocr(truth, row):
    reference = clean(" ".join(word["text"] for word in truth))
    actual = clean(row["reading"])
    expected_words, read_words = reference.split(), actual.split()
    return {
        **location_scores(truth, row["candidates"]),
        "referenceCharacters": len(reference),
        "characterEdits": edits(reference, actual),
        "referenceWords": len(expected_words),
        "wordEdits": edits(expected_words, read_words),
        "controlReadWords": 0 if truth else len(read_words),
        "unstable": int(len(set(row["outputDigests"])) > 1),
    }


def ratio(a, b):
    return a / b if b else None


def timing(samples):
    if not samples or not all(math.isfinite(t) and t >= 0 for t in samples):
        raise ValueError("Missing or invalid timing samples")
    return {"median": median(samples), "p95": sorted(samples)[math.ceil(.95 * len(samples)) - 1]}


def summarize(rows):
    """Micro-average counts. Sum per-screen median times for the same suite."""
    totals = {key: sum(row[key] for row in rows) for key in rows[0] if isinstance(rows[0][key], (int, float))}
    totals.update(exactRate=ratio(totals["exact"], totals["cells"]),
                  precision=ratio(totals["exact"], totals["observations"]))
    if "wordEdits" in totals:
        totals.update(wer=ratio(totals["wordEdits"], totals["referenceWords"]),
                      cer=ratio(totals["characterEdits"], totals["referenceCharacters"]))
    return totals
