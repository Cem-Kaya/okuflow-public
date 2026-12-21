"""Manual, model-free checks for the standalone scorers and evidence rules."""

from contextlib import redirect_stderr
import io
from pathlib import Path
from types import SimpleNamespace
import tempfile
import unittest
from unittest.mock import patch

from PIL import Image

from bench_cli import options, schedule, selection, workers
from bench_report import combine, compare, compare_history, score
from bench_runtime import digest, load, save, validate_backend, write_request
from export_okuread import export, reference
from fixtures import screens, stress
from ocr_metrics import edits, location_scores, measure_ocr, summarize, timing
from rerender_metrics import layout_scores, pixel_scores, summarize_render


def word(text, center=10):
    return dict(text=text, center=[center, 10], fontPx=12, row=0, box=[center - 5, 4, 10, 12])


class Recognition(unittest.TestCase):
    def test_no_text_based_reassignment(self):
        truth = [word("03"), word("05", 42)]
        scores = location_scores(truth, [word("05"), word("03", 42)])
        self.assertEqual((scores["exact"], scores["substitutions"]), (0, 2))

    def test_repeated_words_and_extras(self):
        scores = location_scores([word("12"), word("12", 44)], [word("12"), word("12"), word("18", 150)])
        self.assertEqual((scores["exact"], scores["missing"], scores["extras"]), (1, 1, 2))

    def test_cell_and_reading_order_are_independent(self):
        truth = [word("14.54"), word("19:32", 42)]
        row = dict(candidates=truth, reading="19:32\n14.54", outputDigests=["a", "b"])
        score = measure_ocr(truth, row)
        self.assertEqual((score["exact"], score["wordEdits"], score["unstable"]), (2, 2, 1))
        self.assertEqual(edits("14.54", "1454"), 1)
        self.assertEqual(edits("19:32", "1932"), 1)
        self.assertEqual(edits([], ["extra"]), 1)

    def test_matching_prefix_and_suffix_are_not_counted_twice(self):
        for a, b, expected in (("10000", "10000", 0), ("000", "0000", 1),
                               ("1991", "191", 1), ("notice", "no ice", 1),
                               (["next", "exit"], ["next", "train", "exit"], 1)):
            self.assertEqual(edits(a, b), expected)
            self.assertEqual(edits(b, a), expected)

    def test_blank_controls_do_not_disappear(self):
        row = dict(candidates=[word("noise")], reading="noise", outputDigests=["a"])
        result = summarize([measure_ocr([], row)])
        self.assertIsNone(result["exactRate"])
        self.assertEqual((result["controlReadWords"], result["extras"], result["wordEdits"]), (1, 1, 1))
        self.assertIsNone(result["cer"])

    def test_tail_sample_and_invalid_times(self):
        self.assertEqual(timing(range(1, 21)), {"median": 10.5, "p95": 19})
        for samples in ([], [-1], [float("nan")]):
            with self.assertRaises(ValueError):
                timing(samples)


class Rendering(unittest.TestCase):
    def setUp(self):
        self.paper = Image.new("RGB", (12, 12), "white")
        self.ink = Image.new("L", self.paper.size)
        self.ink.putpixel((4, 6), 255)
        self.source = self.paper.copy()
        self.source.putpixel((4, 6), (0, 0, 0))

    def measure(self, layer, painted):
        return pixel_scores(self.paper, self.source, self.ink, layer, painted)

    def test_transparent_layer_gets_no_ink_credit(self):
        hidden = self.measure(Image.new("RGBA", self.paper.size), self.source)
        self.assertEqual((hidden["alignedReference"], hidden["uncoveredReference"]), (0, 1))
        exact = self.measure(self.source.convert("RGBA"), self.source)
        self.assertEqual((exact["intersection"], exact["inkError"], exact["paperError"]), (1, 0, 0))

    def test_one_pixel_tolerance_is_distinct_from_exact(self):
        shifted = self.paper.copy()
        shifted.putpixel((5, 6), (0, 0, 0))
        scores = self.measure(shifted.convert("RGBA"), shifted)
        self.assertEqual((scores["intersection"], scores["alignedReference"]), (0, 1))

    def test_background_error_and_drawn_gate(self):
        painted = self.source.copy()
        painted.putpixel((11, 11), (223, 255, 255))
        layout = layout_scores([word("x")], [dict(word("x"), drawn=False, wash=False)])
        result = summarize_render([{**layout, **self.measure(painted.convert("RGBA"), painted)}])
        self.assertEqual((result["changedPaperPixels"], result["paperError"]), (1, 32))
        self.assertEqual((result["exact"], result["omitted"]), (0, 1))

    def test_original_ink_is_reported_by_reason(self):
        omitted = dict(word("x"), drawn=False, wash=False, reason="protected ink")
        r = dict(layout_scores([word("x")], [omitted]), **self.measure(self.source.convert("RGBA"), self.source))
        self.assertEqual(summarize_render([r, r])["omissionsByReason"], {"protected ink": 2})

    def test_spacing_is_measured_only_on_correct_neighbors(self):
        truth = [word("a"), word("b", 50), word("c", 90)]
        shown = [dict(word("a"), drawn=True, wash=True), dict(word("b", 47), drawn=True, wash=False)]
        score = layout_scores(truth, shown)
        self.assertEqual((score["gaps"], score["gapError"], score["washes"]), (1, 3, 1))


class Protocol(unittest.TestCase):
    def test_blind_input_and_known_layout(self):
        cases = [dict(name="x", image="sha", words=[word("secret")])]
        for target, mode in (("ocr", "medium"), ("rerender", "medium"), ("rerender", "known")):
            args = options(target, ["--mode", mode] if target == "rerender" else [])
            with tempfile.TemporaryDirectory() as temp:
                request = write_request(Path(temp), cases, args)
                self.assertEqual("words" in load(request)["cases"][0], mode == "known")

    def test_paired_order_and_controls(self):
        self.assertEqual([row[0] for row in schedule(True, 4)], ["reference", "current", "current", "reference"])
        args = options("ocr", ["--paired"])
        arms = selection(args, Path("request"), {"PATH": "test"})
        self.assertEqual(arms["current"][1], {"PATH": "test"})
        self.assertEqual(arms["reference"][1]["OKUFLOW_UCT_TRT_PACK"], "0")
        with tempfile.TemporaryDirectory() as temp:
            args = options("rerender", ["--paired"])
            request = write_request(Path(temp), [dict(name="x", image="sha", words=[])], args)
            arms = selection(args, request, {})
            self.assertTrue(load(arms["current"][0])["shading"])
            self.assertFalse(load(arms["reference"][0])["shading"])

    def test_paired_builds_hold_settings_and_inputs_fixed(self):
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp).resolve()
            name = "okuflow_rerender_accuracy.exe"
            paths = {"work": work, "exe": work / name}
            saved = work / "saved" / name
            saved.parent.mkdir()
            saved.touch()
            args = options("rerender", ["--reference", str(saved), "--background", "solid", "--rounds", "2"])
            self.assertEqual(workers(args, paths), dict(current=work / name, reference=saved))
            arms = selection(args, work / "request", {"PATH": "sdk"})
            self.assertEqual(arms["reference"], arms["current"])
            self.assertTrue(args.alternate)
            with self.assertRaises(ValueError):
                workers(args, {"work": work / "elsewhere", "exe": work / name})
            with self.assertRaises(ValueError):
                workers(args, {"work": work, "exe": work / "different.exe"})

    def test_invalid_options(self):
        with redirect_stderr(io.StringIO()):
            for cmd in (["--passes", "0"], ["--paired", "--rounds", "3"], ["--rounds", "2"],
                        ["--prepare-missing"], ["--paired", "--background", "solid"],
                        ["--reference", "a", "--paired"], ["--reference", "a", "--baseline", "b"],
                        ["--mode", "medium", "--prepare-missing", "--reference", "a"]):
                with self.assertRaises(SystemExit):
                    options("rerender", cmd)

    def test_comparison_keeps_losses_even_if_total_improves(self):
        def arm(indices):
            return dict(identity={}, totals=dict(ocr={}),
                        cases=[dict(name="a", ocr=dict(correctIndices=indices))])
        result = compare(arm([0, 3]), arm([0, 1, 2]))
        self.assertEqual((result["ocr"]["lost"], result["ocr"]["gained"]), (1, 2))
        original = dict(schema=1, suite="quick", target="ocr", mode="medium", truthSha256="abc")
        with self.assertRaisesRegex(ValueError, "truthSha256"):
            compare_history(original, dict(original, truthSha256="def"))

    def test_later_unstable_visits_retain_a_single_truth(self):
        def visit(digests):
            row = dict(candidates=[word("test")], reading="test", outputDigests=digests)
            case = dict(name="one", group="simple", outputDigest=digests[0], timing={"workerMs": [1, 2]},
                        ocr=measure_ocr([word("test")], row))
            return dict(folder="work", cases=[case], identity={}, exe="fixed")
        a = visit(["a", "a"])
        merged = combine([a, visit(["a", "b"]), visit(["b", "b"])])
        self.assertEqual(merged["totals"]["ocr"]["cells"], 1)
        self.assertEqual(merged["totals"]["ocr"]["unstable"], 1)
        self.assertEqual(merged["differingScreens"], 1)
        self.assertEqual(a["cases"][0]["ocr"]["unstable"], 0)

    def test_reading_only_screens_are_counted(self):
        args = SimpleNamespace(mode="medium", target="ocr", passes=1)
        case = dict(name="arc", group="shapes", image="i", treeDigest="t", words=[word("test")])
        row = dict(name="arc", image="i", treeDigest="t", candidates=[], reading="test",
                   outputDigests=["a"], workerMs=[1.0], admission="readingOnly")
        native = dict(qt="6", backend=dict(detail=""), executableSha256="x", cases=[row])
        with patch("bench_report.validate_backend", return_value={}):
            result = score(Path("run"), None, [case], args, {}, native, Path("run/work"))
        self.assertEqual(result["cases"][0]["ocr"]["readingOnly"], 1)
        self.assertEqual(combine([result])["totals"]["ocr"]["readingOnly"], 1)

    def test_history_rejects_settings_changes_and_mismatched_timing(self):
        arm = dict(identity={}, totals=dict(workerMs={"sumOfMedians": 1}), cases=[])
        r = dict(schema=1, suite="quick", mode="known", target="rerender", truthSha256="x",
                 passes=2, order=[["current"]], background="preserve", pillow="12", setup={}, arms={"current": arm})
        self.assertIn("workerMs", compare_history(r, r))
        self.assertNotIn("workerMs", compare_history(r, dict(r, passes=3)))
        self.assertIn("skipped", compare_history(r, dict(r, order=[]))["timing"])
        with self.assertRaisesRegex(ValueError, "background"):
            compare_history(r, dict(r, background="solid"))
        with self.assertRaisesRegex(ValueError, "pillow"):
            compare_history(r, dict(r, pillow="13"))

    def test_loaded_cache_binding(self):
        key = "e" * 64
        backend = {"gpu": "A", "uuid": "B", "driverApi": 1,
                   "detail": "".join(f"{name}PlanKey={key};{name}PlanPayloadSha256={key};"
                                     for name in ("detector", "recognizer"))}
        with self.assertRaisesRegex(ValueError, "Unknown engine"):
            validate_backend(dict(backend=backend), dict(cache={}))

    def test_okuread_export_keeps_each_pixel_and_literal_row(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            inputs = folder / "inputs"
            inputs.mkdir()
            words = [word("14.54"), word("03"), dict(word("19:32"), row=1)]
            self.assertEqual(reference(words), "14.54 03\n19:32")
            self.assertEqual(reference([]), "")
            source = []
            for name in ("a", "b", "c"):
                path = inputs / (name + ".png")
                Image.new("RGB", (50, 25), "white").save(path)
                source.append(dict(name=name, image=digest(path), words=words, size=[50, 25]))
            save(inputs / "truth.json", source)
            results = folder / "results.json"
            save(results, dict(schema=1, suite="sample", truthSha256=digest(inputs / "truth.json"),
                              arms=dict(current=dict(cases=source))))
            with patch("export_okuread.BATCH_BYTES", 10000):
                dest = export(results, folder)
            self.assertEqual(len(load(dest / "index.json")["batches"]), 2)
            self.assertEqual(digest(dest / "a.png"), source[0]["image"])
            self.assertEqual(load(dest / "batch-02.json"), [dict(image="c.png", expected=reference(words))])
            (inputs / "a.png").write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "Input changed"):
                export(results, folder)

    def test_stress_population(self):
        # Count through the actual generator, without requiring Windows fonts in this test.
        with patch("fixtures.typeface", return_value=None), patch("fixtures.Screen.word", self.collect):
            counts = [len(screen.words) for screen in screens("stress")]
            self.assertEqual((len(counts), sum(counts)), (96, 18240))
            self.assertEqual(stress(4, 0).words, stress(4, 0).words)

    @staticmethod
    def collect(screen, *args):
        screen.words.append(args)


if __name__ == "__main__":
    unittest.main()
