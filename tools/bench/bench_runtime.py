"""Build, fixture, native process and evidence boundaries for tools/bench only."""

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

from fixtures import digest, screens


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
MODEL_FILES = ("det/medium/inference.onnx", "rec/medium/inference.onnx", "rec/medium/inference.yml")


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def save(path, data):
    with path.open("x", encoding="utf-8", newline="\n") as output:
        json.dump(data, output, indent=2, ensure_ascii=False, allow_nan=False)
        output.write("\n")


def load(path):
    return json.loads(path.read_text(encoding="utf-8"))


def build(args):
    command = ["pwsh", "-NoProfile", "-File", str(HERE / "build.ps1"),
               "-Target", args.target, "-Mode", args.mode]
    if args.no_build:
        command.append("-NoBuild")
    # The PowerShell resolver owns toolchain and linked-worktree discovery.
    paths = {}
    with subprocess.Popen(command, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, encoding="utf-8", errors="replace") as process:
        for line in process.stdout:
            if line.startswith("BENCH_PATHS "):
                paths = json.loads(line.removeprefix("BENCH_PATHS "))
            else:
                print(line, end="", flush=True)
    require(process.returncode == 0 and paths, "Benchmark build or path resolution failed")
    return {name: Path(path).resolve() for name, path in paths.items()}


def tree_digest(image):
    """Independent check of the resident BGRA media fingerprint."""
    data = image.convert("RGBA").tobytes("raw", "BGRA")
    nodes = [hashlib.sha256(b"\0" + data[i:i + 4096]).digest() for i in range(0, len(data), 4096)]
    while len(nodes) > 1:
        nodes = [hashlib.sha256(b"\1" + b"".join(nodes[i:i + 16])).digest()
                 for i in range(0, len(nodes), 16)]
    return nodes[0].hex()


def generate(inputs, args):
    inputs.mkdir()
    fixtures = []
    for screen in screens(args.suite):
        case = dict(name=screen.name, group=screen.group, size=screen.image.size, words=screen.words)
        pictures = [("image", "", screen.image)]
        if args.target == "rerender":
            pictures.extend([("ink", ".ink", screen.ink), ("paper", ".paper", screen.paper)])
        for key, suffix, image in pictures:
            file = inputs / (screen.name + suffix + ".png")
            with file.open("xb") as stream:
                image.save(stream, format="PNG", compress_level=2)
            case[key] = digest(file)
        if args.mode == "medium":
            case["treeDigest"] = tree_digest(screen.image)
        fixtures.append(case)
    save(inputs / "truth.json", fixtures)
    return fixtures


def write_request(inputs, cases, args, prepare=False):
    name = "prepare" if prepare else "measure"
    path = inputs / (name + ".json")
    # OCR is a blind read. A known-layout render explicitly receives the geometry.
    keys = ("name", "image", "words") if args.mode == "known" else ("name", "image")
    selected = cases[:1] if prepare else cases
    save(path, dict(schema=1, target=args.target, mode=args.mode, passes=args.passes,
                    shading=args.background == "preserve", prepare=prepare,
                    cases=[{key: item[key] for key in keys} for item in selected]))
    return path


def child_environment(paths):
    # Keep user tuning flags, profiling hooks and private experiments out of
    # both arms. Limit the Qt plug-in search to the resolved SDK.
    env = {key: value for key, value in os.environ.items() if not key.startswith(("OKUFLOW_", "QT_"))}
    qt = paths["qt"]
    app_data = paths["work"] / "bench" / "local"
    app_data.mkdir(parents=True, exist_ok=True)
    bins = [str(qt / "bin")]
    if "CUDA_PATH" in env:
        bins += [str(Path(env["CUDA_PATH"]) / "bin" / part) for part in ("x64", "")]
    env.update(LOCALAPPDATA=str(app_data), QT_QPA_PLATFORM="offscreen", QT_FORCE_STDERR_LOGGING="1",
               QT_SCALE_FACTOR="1", QT_PLUGIN_PATH=str(qt / "plugins"),
               PATH=os.pathsep.join([*bins, env.get("PATH", "")]))
    return env


def render_fonts():
    fonts = Path(os.environ["WINDIR"]) / "Fonts"
    return {name: digest(fonts / name) for name in ("segoeui.ttf", "seguisb.ttf", "segoeuib.ttf")}


def model_files(root):
    result = {}
    for name in MODEL_FILES:
        path = root / name
        require(path.is_file(), f"Missing pinned Medium source {path}. Supply --model-root.")
        result[name] = digest(path)
    return result


def plan_inventory(env):
    local = Path(env["LOCALAPPDATA"]) / "OkuFlow"
    return {str(path.relative_to(local)): digest(path)
            for folder in ("ocr-engines", "model-cache/engines")
            for path in sorted((local / folder).glob("*.plan"))}


def runtime_only(work, sdk):
    # Only the one inference DLL is reachable through the SDK root. Without
    # builder resources a cache miss cannot silently become a timed build.
    dll = sdk / "bin" / "nvinfer_11.dll"
    require(dll.is_file(), f"Missing TensorRT runtime {dll}")
    key = digest(dll)
    target = work / "bench" / "inference" / key / "bin"
    target.mkdir(parents=True, exist_ok=True)
    cached = target / dll.name
    if not cached.exists():
        with dll.open("rb") as source, cached.open("xb") as output:
            shutil.copyfileobj(source, output, length=4 * 1024 * 1024)
    require(set(target.iterdir()) == {cached} and digest(cached) == key, "Invalid inference-only SDK")
    return target.parent, key


def execute(exe, request, folder, env, seconds, expected_hash=None):
    folder.mkdir()
    print(f"Running {folder.name}", flush=True)
    before = digest(exe)
    require(expected_hash is None or before == expected_hash, "Benchmark executable changed before measurement")
    log = folder / "worker.log"
    with log.open("xb") as output:
        completed = subprocess.run([str(exe), str(request)], cwd=folder, env=env, stdout=output,
                                   stderr=subprocess.STDOUT, timeout=seconds, check=False)
    require(completed.returncode == 0, f"Native measurement failed ({completed.returncode}). See {log}")
    require(digest(exe) == before, "Executable changed during measurement")
    result = load(folder / "native.json")
    expected = load(request)
    require(all(result.get(key) == expected[key] for key in ("target", "mode", "schema", "prepare")),
            "Worker protocol or selection mismatch")
    result["executableSha256"] = before
    return result


def configure_gpu(args, paths, inputs, cases, env, run):
    explicit_root = args.model_root or os.environ.get("OKUFLOW_UCT_ROOT")
    private = paths["work"] / "bench" / "models"
    models = Path(explicit_root).resolve() if explicit_root else (private if private.is_dir() else paths["models"])
    sdk = Path(os.environ.get("TENSORRT_ROOT", "")).resolve()
    identities = model_files(models)
    runtime, key = runtime_only(paths["work"], sdk)
    env.update(OKUFLOW_UCT_ROOT=str(models), OKUFLOW_UCT_TRT_BATCH="8", OKUFLOW_UCT_TRT_WIDTH="fixed1024")
    if args.prepare_missing:
        execute(paths["exe"], write_request(inputs, cases, args, True), run / "setup",
                dict(env, OKUFLOW_UCT_TENSORRT_ROOT=str(sdk)), 720)
    env["OKUFLOW_UCT_TENSORRT_ROOT"] = str(runtime)
    plans = plan_inventory(env)
    require(len(plans) >= 2, "Warm Medium plans missing. Run once with --prepare-missing.")
    return dict(models=identities, runtimeSha256=key, cache=plans)


def validate_backend(native, setup):
    backend = native["backend"]
    detail = backend["detail"]
    identity = {"gpu": backend["gpu"], "uuid": backend["uuid"], "driverApi": backend["driverApi"]}
    for role, directory in (("detector", "ocr-engines"), ("recognizer", "model-cache/engines")):
        for field in ("PlanKey", "PlanPayloadSha256"):
            match = re.search(role + field + r"=([0-9a-f]{64});", detail)
            require(match, f"Missing {role} {field} in native receipt")
            identity[role + field] = match[1]
        key = identity[role + "PlanKey"]
        require(str(Path(directory) / (key + ".plan")) in setup["cache"], "Unknown engine plan")
    return identity
