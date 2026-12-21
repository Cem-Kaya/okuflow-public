"""Stable summaries for single runs and matched comparisons."""

from bench_runtime import digest, require, validate_backend
from ocr_metrics import measure_ocr, summarize, timing
from rerender_metrics import measure_render, summarize_render


def score(run, inputs, cases, args, setup, native, folder):
    require(len(native["cases"]) == len(cases), "Incomplete native results")
    identity = {"qt": native["qt"]}
    replay = None
    if args.mode == "medium":
        identity.update(validate_backend(native, setup))
        detail = native["backend"]["detail"]
        replay = ("verified" if "N8 replay parity verified." in detail else
                  "declined" if "N8 replay declined." in detail else "inactive")
    results = []
    for case, row in zip(cases, native["cases"], strict=True):
        require(row["name"] == case["name"] and row["image"] == case["image"], "Unexpected worker input")
        item = dict(name=case["name"], group=case["group"], timing={})
        if args.mode == "medium":
            require(row["treeDigest"] == case["treeDigest"], "GPU fingerprint mismatch")
            require(len(row["outputDigests"]) == len(row["workerMs"]) == args.passes, "Incomplete OCR passes")
            item["ocr"] = measure_ocr(case["words"], row)
            # Readable text with no word eligible for replacement (for example tight curves).
            item["ocr"]["readingOnly"] = int(row.get("admission") == "readingOnly")
            item["timing"]["workerMs"] = row["workerMs"]
            item["outputDigest"] = row["outputDigests"][0]
        if args.target == "rerender":
            require(len(row["snapshotMs"]) == args.passes, "Incomplete snapshot passes")
            item["render"] = measure_render(inputs, folder, case, row)
            item["timing"]["snapshotMs"] = row["snapshotMs"]
            item["paintedSha256"] = digest(folder / (case["name"] + ".painted.png"))
            item["layerSha256"] = digest(folder / (case["name"] + ".layer.png"))
        results.append(item)
    return {"folder": folder.relative_to(run).as_posix(), "identity": identity, "replay": replay,
            "exe": native["executableSha256"], "cases": results}


def aggregate(cases):
    result = {"screens": len(cases)}
    for stage, summarize_stage in (("ocr", summarize), ("render", summarize_render)):
        if stage in cases[0]:
            result[stage] = summarize_stage([case[stage] for case in cases])
    for timer in cases[0]["timing"]:
        times = [case["timing"][timer] for case in cases]
        result[timer] = {"sumOfMedians": sum(timing(values)["median"] for values in times),
                         "allSamples": timing([v for values in times for v in values])}
    return result


def combine(visits):
    """One accuracy score per fixture. Never multiply the truth by timing passes."""
    first = visits[0]
    cases = []
    for index, case in enumerate(first["cases"]):
        samples = [visit["cases"][index] for visit in visits]
        require(all(x["name"] == case["name"] for x in samples), "Case order changed")
        combined = dict(case)
        combined["timing"] = {clock: [v for x in samples for v in x["timing"][clock]]
                              for clock in case["timing"]}
        combined["latency"] = {clock: timing(values) for clock, values in combined["timing"].items()}
        combined["differentVisits"] = sum(
            any(sample.get(k) != case.get(k) for k in ("outputDigest", "paintedSha256", "layerSha256"))
            for sample in samples[1:])
        if "ocr" in case:
            # Count a screen once even when a later visit alone varied.
            combined["ocr"] = dict(case["ocr"], unstable=max(x["ocr"]["unstable"] for x in samples))
        cases.append(combined)
    require(all(v["identity"] == first["identity"] and v["exe"] == first["exe"] for v in visits),
            "Engine, device or executable changed between visits")
    groups = sorted({case["group"] for case in cases})
    return dict(identity=first["identity"], executableSha256=first["exe"], cases=cases,
                visits=[v["folder"] for v in visits], totals=aggregate(cases),
                replayByVisit=[v["replay"] for v in visits if v.get("replay")],
                differingScreens=sum(bool(c["differentVisits"]) for c in cases),
                groups={key: aggregate([c for c in cases if c["group"] == key]) for key in groups})


def compare(before, after):
    require(before["identity"] == after["identity"], "Engines, toolchain or GPU differ")
    require([c["name"] for c in before["cases"]] == [c["name"] for c in after["cases"]],
            "Mismatched screen order")
    diff = {}
    for stage in ("ocr", "render"):
        if stage not in after["totals"]:
            continue
        shifts = []
        for old, new in zip(before["cases"], after["cases"], strict=True):
            a, b = (set(c[stage]["correctIndices"]) for c in (old, new))
            if a != b:
                shifts.append(dict(name=new["name"], lost=sorted(a - b), gained=sorted(b - a)))
        diff[stage] = dict(lost=sum(len(s["lost"]) for s in shifts),
                           gained=sum(len(s["gained"]) for s in shifts), changes=shifts)
    for timer in ("workerMs", "snapshotMs"):
        if timer in after["totals"]:
            a, b = (arm["totals"][timer]["sumOfMedians"] for arm in (before, after))
            diff[timer] = dict(before=a, after=b, percentChange=(b / a - 1) * 100 if a else None)
    return diff


def compare_history(old, current):
    for key in ("schema", "suite", "mode", "target", "truthSha256"):
        require(old.get(key) == current[key], f"Cannot compare different {key}")
    for key in ("background", "pillow"):
        require(old.get(key) == current.get(key), f"Cannot compare different {key}")
    for key in ("models", "runtimeSha256", "renderFonts"):
        require(old["setup"].get(key) == current["setup"].get(key), f"Different {key}")
    changes = compare(old["arms"]["current"], current["arms"]["current"])
    # A new build may be checked against a longer historical run for output
    # quality. Do not claim a speed delta from two different protocols.
    if old["passes"] != current["passes"] or old["order"] != current["order"]:
        for timer in ("workerMs", "snapshotMs"):
            changes.pop(timer, None)
        changes["timing"] = {"skipped": "The pass count or visit schedule differs."}
    return changes


def percent(value):
    return "n/a" if value is None else f"{value:.2%}"


def quality(lines, arm):
    totals = arm["totals"]
    columns = ["Group", "Screens"]
    if "ocr" in totals:
        columns.extend(["OCR matches", "Word error", "Character error"])
    if "render" in totals:
        columns.extend(["Drawn matches", "Omitted", "Ink recall within 1 px", "Changed paper pixels"])
    lines.extend(["", "| " + " | ".join(columns) + " |", "| --- |" + " ---: |" * (len(columns) - 1)])
    for group, item in arm["groups"].items():
        row = [group, str(item["screens"])]
        if "ocr" in item:
            o = item["ocr"]
            row.extend([f"{o['exact']}/{o['cells']}", percent(o["wer"]), percent(o["cer"])])
        if "render" in item:
            r = item["render"]
            row.extend([f"{r['exact']}/{r['cells']}", str(r["omitted"]), percent(r["recall1px"]),
                        str(r["changedPaperPixels"])])
        lines.append("| " + " | ".join(row) + " |")
    if "render" in totals:
        r = totals["render"]
        lines.extend(["", f"Stroke overlap (IoU) was {percent(r['inkIoU'])}. "
                      f"Within one pixel, precision was {percent(r['precision1px'])} "
                      f"and recall was {percent(r['recall1px'])}."])
        reasons = r["omissionsByReason"]
        if reasons:
            lines.extend(["", "The painter left these original words in place.", ""])
            lines.extend(f"- {reason.capitalize()} ({n})" for reason, n in reasons.items())


def report(run, result):
    lines = [f"# OkuFlow {result['target']} measurements", "",
             f"Suite **{result['suite']}** · Mode **{result['mode']}** · "
             f"{result['passes']} measured passes per visit", ""]
    if result["protocol"] == "builds":
        lines.extend(["The reference and current executables used the same settings.", ""])
    elif result["protocol"] == "settings":
        selection = ("solid and local backgrounds" if result["target"] == "rerender"
                     else "independent recognition without graph replay and the normal Medium settings")
        lines.extend([f"The same executable compared {selection}.", ""])
    for name, arm in result["arms"].items():
        lines.extend([f"## {name.title()}", ""])
        totals = arm["totals"]
        lines.append(f"{totals['screens']} screens, {arm['differingScreens']} differed across visits.")
        if "ocr" in totals:
            o = totals["ocr"]
            replay = ", ".join(arm["replayByVisit"])
            lines.append(f"Graph replay eligibility by visit was {replay}.")
            lines.append(f"OCR recovered {o['exact']}/{o['cells']} cells. "
                         f"The reading had {o['wordEdits']} word edits and {o['characterEdits']} character edits. "
                         f"Output varied across passes on {o['unstable']} screens.")
            if o.get("readingOnly"):
                lines.append(f"{o['readingOnly']} screens were reading-only: the text was read, "
                             "but no word qualified for replacement.")
        if "render" in totals:
            r = totals["render"]
            lines.append(f"The overlay drew {r['exact']}/{r['cells']} exact cells. "
                         f"{r['washes']} words used the local background. "
                         f"{r['changedPaperPixels']} background pixels changed by more than eight levels.")
        lines.extend(["", "| Stage | Sum of screen medians | Median | p95 |",
                      "| --- | ---: | ---: | ---: |"])
        for stage, label in (("workerMs", "GPU worker"), ("snapshotMs", "Snapshot")):
            if stage in totals:
                t = totals[stage]
                lines.append(f"| {label} | {t['sumOfMedians']:.2f} ms | {t['allSamples']['median']:.2f} ms "
                             f"| {t['allSamples']['p95']:.2f} ms |")
        quality(lines, arm)
        lines.extend(["", "Per-screen scores and timing samples are in [results.json](results.json).", ""])
    if "comparison" in result:
        lines.extend(["## Matched changes", ""])
        for stage, values in result["comparison"].items():
            if "gained" in values:
                lines.append(f"{stage.title()} gained {values['gained']} correct cells and lost {values['lost']}.")
            elif "skipped" in values:
                lines.append(f"Timing comparison skipped. {values['skipped']}")
            elif values.get("percentChange") is not None:
                lines.append(f"{stage} changed by {values['percentChange']:+.2f}% across the same screens.")
        lines.append("")
    lines.append("Warm worker and snapshot measurements exclude first use, upload and presentation. "
                 "Scores measure generated screens. They do not certify release quality or camera latency.")
    text = "\n".join(lines) + "\n"
    with (run / "report.md").open("x", encoding="utf-8", newline="\n") as out:
        out.write(text)
    print(text)
