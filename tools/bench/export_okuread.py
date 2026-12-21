"""Export the exact generated screens from a completed run for OkuRead's --manifest."""

import argparse
from itertools import groupby
from pathlib import Path
import re
import uuid

from PIL import Image

from bench_runtime import digest, load, require, save


# Stay within OkuRead's private PNG corpus limits. Smaller groups also
# let a head-to-head run alternate configurations between groups.
BATCH_SIZE = 16
BATCH_BYTES = 128 * 1024 * 1024


def reference(words):
    rows = groupby(words, key=lambda word: word["row"])
    return "\n".join(" ".join(word["text"] for word in row) for _, row in rows)


def export(results, work):
    info = load(results)
    inputs = results.resolve(strict=True).parent / "inputs"
    truth = inputs / "truth.json"
    require(info["schema"] == 1 and digest(truth) == info["truthSha256"], "Unexpected fixture metadata")
    cases = load(truth)
    names = [row["name"] for row in info["arms"]["current"]["cases"]]
    require(names and len(set(names)) == len(names) and names == [row["name"] for row in cases],
            "Missing or repeated screens")
    out = work.resolve(strict=True) / "evidence" / ("okuflow-" + uuid.uuid4().hex)
    out.mkdir(parents=True)
    index = dict(suite=info["suite"], truthSha256=info["truthSha256"], batches=[])
    batch, rows, used = [], [], 0

    def flush():
        name = f"batch-{len(index['batches']) + 1:02}.json"
        save(out / name, batch)
        index["batches"].append(dict(manifest=name, screens=list(rows)))
        batch.clear()
        rows.clear()

    for case in cases:
        name = case["name"]
        require(re.fullmatch(r"[a-zA-Z0-9_]{1,96}", name), "Invalid screen name")
        filename = name + ".png"
        path = inputs / filename
        require(path.resolve(strict=True).parent == inputs.resolve() and digest(path) == case["image"],
                f"Input changed for {name}")
        with Image.open(path, formats=["PNG"]) as image:
            size = image.width * image.height * 4
            require(list(image.size) == case["size"] and size <= 64 * 1024 * 1024 and max(image.size) <= 8192
                    and image.mode == "RGB" and not image.is_animated and "transparency" not in image.info,
                    f"Unsupported image for {name}")
        text = reference(case["words"])
        require(len(text) <= 4096, f"Reference too long for {name}")
        if len(batch) == BATCH_SIZE or used + size > BATCH_BYTES:
            flush()
            used = 0
        with (out / filename).open("xb") as dest:
            dest.write(path.read_bytes())
        require(digest(out / filename) == case["image"], f"Copy changed for {name}")
        batch.append(dict(image=filename, expected=text))
        rows.append(dict(name=name, imageSha256=case["image"], cells=len(case["words"])))
        used += size
    flush()
    save(out / "index.json", index)
    return out


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("results", type=Path, help="OkuFlow benchmark results.json")
    parser.add_argument("--work-dir", required=True, type=Path, help="Existing local OkuRead work directory")
    args = parser.parse_args()
    try:
        print(export(args.results, args.work_dir))
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.error(str(error))
