"""Standalone measurement workflow. No build, release or test gate invokes it."""

import argparse
from datetime import datetime, timezone
from pathlib import Path
import platform
import subprocess
import sys
import uuid

import PIL

from bench_report import combine, compare, compare_history, report, score
from bench_runtime import (build, child_environment, configure_gpu, digest, execute, generate, load,
                           model_files, plan_inventory, render_fonts, require, save, write_request)
from fixtures import SUITES


def options(target, argv=None):
    parser = argparse.ArgumentParser(description=f"Offscreen OkuFlow {target} measurements")
    parser.set_defaults(target=target, mode="medium", background=None)
    parser.add_argument("--suite", choices=SUITES, default="quick")
    parser.add_argument("--passes", type=int, default=3, help="Timed samples per screen after one warm-up")
    parser.add_argument("--no-build", action="store_true", help="Reuse the standalone executable")
    parser.add_argument("--model-root", type=Path, help="Pinned models folder containing det/ and rec/")
    parser.add_argument("--prepare-missing", action="store_true",
                        help="Allow a separate untimed process to prepare local TensorRT plans")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--baseline", type=Path, help="Compare to a compatible results.json")
    group.add_argument("--reference", type=Path, help="Alternate with a trusted benchmark executable under the work folder")
    group.add_argument("--paired", action="store_true",
                       help="Alternate reference and current settings on the same sources")
    parser.add_argument("--rounds", type=int, help="Even number of paired rounds, default 4")
    if target == "rerender":
        parser.add_argument("--mode", choices=("known", "medium"), default="known",
                            help="Render supplied layouts (CPU) or actual Medium reads (GPU)")
        parser.add_argument("--background", choices=("solid", "preserve"), default="preserve")
    args = parser.parse_args(argv)
    if args.mode == "known" and (args.prepare_missing or args.model_root):
        parser.error("Known layouts need no OCR models. Choose --mode medium for OCR.")
    if args.reference and args.prepare_missing:
        parser.error("Prepare the current build separately before comparing two builds.")
    if args.paired and target == "rerender" and args.background == "solid":
        parser.error("Paired rendering compares solid to preserve. Omit --background solid.")
    if not 1 <= args.passes <= 30:
        parser.error("--passes must be between 1 and 30")
    args.alternate = args.paired or args.reference is not None
    if args.rounds is not None and (not args.alternate or args.rounds not in range(2, 11, 2)):
        parser.error("Use --rounds with --paired or --reference and an even number between 2 and 10")
    args.rounds = (args.rounds or 4) if args.alternate else 1
    return args


def schedule(paired, rounds):
    if not paired:
        return [["current"]]
    arms = ["reference", "current"]
    return [arms if i % 4 in (0, 3) else arms[::-1] for i in range(rounds)]


def selection(args, request, env):
    """Hold the engine and every fixture fixed between comparison arms."""
    arms = {"current": (request, env)}
    if args.reference:
        arms["reference"] = (request, env)
    elif args.paired:
        if args.target == "rerender":
            alternate = load(request)
            alternate["shading"] = False
            solid = request.with_name("solid.json")
            save(solid, alternate)
            arms["reference"] = (solid, env)
        else:
            arms["reference"] = (request, dict(env, OKUFLOW_UCT_TRT_GRAPH="0",
                                                OKUFLOW_UCT_TRT_PACK="0", OKUFLOW_UCT_TRT_DENSE="0"))
    return arms


def workers(args, paths):
    # A results file cannot select a binary. Running another build always
    # requires an explicit local path supplied by the person invoking us.
    current = paths["exe"]
    exes = {"current": current}
    if args.reference:
        reference = args.reference.resolve(strict=True)
        require(reference.is_file() and reference.name == current.name and reference.is_relative_to(paths["work"]),
                f"Expected a trusted {current.name} under {paths['work']}")
        exes["reference"] = reference
    elif args.paired:
        exes["reference"] = current
    return exes


def measure(args):
    paths = build(args)
    binaries = workers(args, paths)
    expected = {arm: digest(path) for arm, path in binaries.items()}
    stamp = datetime.now(timezone.utc).strftime("%Y%m%d-%H%M%S")
    run = paths["work"] / "evidence" / f"{args.target}-accuracy-{stamp}-{uuid.uuid4().hex[:10]}"
    run.mkdir(parents=True)
    print("Evidence", run, flush=True)
    inputs = run / "inputs"
    cases = generate(inputs, args)
    env = child_environment(paths)
    setup = configure_gpu(args, paths, inputs, cases, env, run) if args.mode == "medium" else {}
    if args.target == "rerender":
        setup["renderFonts"] = render_fonts()
    request = write_request(inputs, cases, args)
    arms = selection(args, request, env)
    order = schedule(args.alternate, args.rounds)
    metadata = dict(schema=1, target=args.target, mode=args.mode, suite=args.suite,
                    passes=args.passes, order=order, background=args.background, executables=expected,
                    protocol="builds" if args.reference else "settings" if args.paired else "single",
                    truthSha256=digest(inputs / "truth.json"), setup=setup,
                    python=platform.python_version(), pillow=PIL.__version__)
    save(run / "plan.json", metadata)
    visits = {arm: [] for arm in arms}
    for i, pair in enumerate(order):
        for arm in pair:
            source, child = arms[arm]
            folder = run / f"{arm}-{i + 1:02}"
            native = execute(binaries[arm], source, folder, child,
                             120 + len(cases) * (args.passes + 1) * 5, expected[arm])
            if args.mode == "medium":
                require(plan_inventory(child) == setup["cache"], "Plan cache changed during measurement")
            visits[arm].append(score(run, inputs, cases, args, setup, native, folder))
    if args.mode == "medium":
        require(model_files(Path(env["OKUFLOW_UCT_ROOT"])) == setup["models"], "Model files changed")
    results = {**metadata, "arms": {name: combine(values) for name, values in visits.items()}}
    if args.alternate:
        results["comparison"] = compare(results["arms"]["reference"], results["arms"]["current"])
    if args.baseline:
        results["comparison"] = compare_history(load(args.baseline), results)
        results["baselineSha256"] = digest(args.baseline)
    save(run / "results.json", results)
    report(run, results)
    print("Results", run / "results.json")
    return run


def main(target):
    try:
        measure(options(target))
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        sys.exit(f"Measurement incomplete. {exc}")
