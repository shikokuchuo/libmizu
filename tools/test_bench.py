#!/usr/bin/env python3
"""Tests for tools/bench.py.

They build no arm, take no benchmark timing and read no sibling repository:
the real driver runs against a stub adapter and stub runners in a temporary
Git repository, under a temporary MIZU_BENCH_CACHE. Synthetic paired samples
are the neutral and costly controls for the decision arithmetic.
"""

from __future__ import annotations

import contextlib
import copy
import io
import json
import math
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
import unittest.mock
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench  # noqa: E402

DRIVER = Path(bench.__file__).resolve()

STUB = r'''#!/usr/bin/env python3
import json, os, subprocess, sys, time
S = json.load(open(os.environ["STUB_SCENARIO"]))
def log(*a):
    with open(os.environ["STUB_LOG"], "a") as f:
        f.write(" ".join(str(x) for x in a) + "\n")
verb = sys.argv[1]
if verb == "list":
    log("list")
    if S.get("list_fail"):
        sys.stderr.write("list broke\n")
        sys.exit(3)
    if "list_raw" in S:
        sys.stdout.write(S["list_raw"])
        sys.exit(0)
    for row in S["registry"]:
        print(json.dumps(row))
elif verb == "build":
    src, arm = sys.argv[2:4]
    variant = open(os.path.join(src, "impl.txt")).read().strip()
    log("build", os.path.basename(arm), variant, len(arm), len(src),
        os.environ["MIZU_BENCH_SOURCE_REF"] or "-",
        os.environ["MIZU_BENCH_SOURCE_ID"])
    if S.get("build_fail") == variant:
        print("compiling")
        sys.stderr.write("cc: error: boom\n")
        sys.exit(1)
    os.makedirs(os.path.join(arm, "lib"))
    open(os.path.join(arm, "variant"), "w").write(variant)
    tool = {"language": "Stub 1.0", "compiler": "stubcc 2", "flags": "-O2",
            "dependencies": {"dep": "0.1"}}
    tool.update(S.get("toolchain", {}).get(variant, {}))
    json.dump(tool, open(os.path.join(arm, "toolchain.json"), "w"))
elif verb == "run":
    arm, args = sys.argv[2], sys.argv[3:]
    variant = open(os.path.join(arm, "variant")).read()
    if args == ["--selftest"]:
        log("selftest", os.path.basename(arm), variant)
        paths = S.get("selftest_paths", {}).get(variant)
        print(json.dumps({"paths": paths or [os.path.join(arm, "lib", "pkg")],
                          "arm": arm}))
        sys.exit(0)
    group = args[1]
    counter = os.path.join(arm, "count-" + group)
    n = int(open(counter).read()) if os.path.exists(counter) else 0
    open(counter, "w").write(str(n + 1))
    log("run", os.path.basename(arm), variant, group, n)
    if S.get("spawn"):
        subprocess.Popen([sys.executable, "-c", "import time; time.sleep(120)"],
                         start_new_session=True)
    if S.get("run_sleep"):
        time.sleep(S["run_sleep"])
    raw = S.get("raw", {}).get(variant, {}).get(group)
    if raw is not None:
        sys.stdout.write(raw)
        sys.exit(0)
    if S.get("unavailable", {}).get(variant) == group:
        print(json.dumps({"group": group,
                          "unavailable": "bench_x.c:1: error: no mizu_x"}))
        sys.exit(0)
    for row in S["registry"]:
        if row["group"] != group:
            continue
        spec = S.get("values", {}).get(variant, {}).get(row["id"], 1.0)
        if isinstance(spec, list):
            spec = spec[min(n, len(spec) - 1)]
        if isinstance(spec, dict):
            print(json.dumps({"row": row["id"], "unit": row["unit"],
                              "na": spec["na"]}))
            continue
        print(json.dumps({"row": row["id"], "unit": row["unit"],
                          "samples": [spec] * 5,
                          "min_ms": S.get("min_ms", {}).get(row["id"], 20.0)}))
'''

NOTES = """# Benchmark records

## Records

<!-- bench:records -->

## Calibration

Hand-edited.
"""


def row(ident, group="g", better="lower", tags=("core",), unit="us/op"):
    return {
        "id": ident,
        "group": group,
        "unit": unit,
        "better": better,
        "tags": list(tags),
        "doc": f"stub row {ident}",
    }


def after_discard(*stages):
    """Per-invocation values: index 0 is the discarded invocation."""
    out = [1.0]
    for stage in stages:
        out.extend(stage)
    return out


def git(repo, *args):
    return subprocess.run(
        ["git", "-C", str(repo), *args],
        check=True,
        capture_output=True,
        text=True,
    ).stdout.strip()


class Fixture(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="bench-test-")).resolve()
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.repo = self.tmp / "repo"
        self.cache = self.tmp / "cache"
        self.scenario_path = self.tmp / "scenario.json"
        self.log_path = self.tmp / "log"
        (self.repo / "tools").mkdir(parents=True)
        (self.repo / "bench").mkdir()
        adapter = self.repo / "tools" / "bench-arm.sh"
        adapter.write_text(STUB)
        adapter.chmod(0o755)
        (self.repo / "bench" / "notes.md").write_text(NOTES)
        (self.repo / "impl.txt").write_text("base\n")
        git(self.repo, "init", "-q", "-b", "main")
        git(self.repo, "config", "user.email", "bench@example.invalid")
        git(self.repo, "config", "user.name", "bench")
        git(self.repo, "config", "commit.gpgsign", "false")
        git(self.repo, "config", "tag.gpgsign", "false")
        self.commit("first")
        git(self.repo, "tag", "v0.1.0")
        self.push()
        saved = {
            key: os.environ.get(key)
            for key in ("MIZU_BENCH_CACHE", "STUB_SCENARIO", "STUB_LOG")
        }
        self.addCleanup(self.restore_env, saved)
        os.environ["MIZU_BENCH_CACHE"] = str(self.cache)
        os.environ["STUB_SCENARIO"] = str(self.scenario_path)
        os.environ["STUB_LOG"] = str(self.log_path)
        cwd = os.getcwd()
        self.addCleanup(os.chdir, cwd)
        os.chdir(self.repo)
        self.scenario(registry=[row("s.a"), row("s.b", tags=())])
        patch = unittest.mock.patch.object(
            bench, "read_host_state", lambda: {}
        )
        patch.start()
        self.addCleanup(patch.stop)

    @staticmethod
    def restore_env(saved):
        for key, value in saved.items():
            if value is None:
                os.environ.pop(key, None)
            else:
                os.environ[key] = value

    def commit(self, message):
        git(self.repo, "add", "-A")
        git(self.repo, "commit", "-q", "-m", message)
        return git(self.repo, "rev-parse", "HEAD")

    def push(self):
        git(self.repo, "update-ref", "refs/remotes/origin/main", "HEAD")

    def scenario(self, **fields):
        self.scenario_path.write_text(json.dumps(fields))

    def candidate(self, variant="cand"):
        (self.repo / "impl.txt").write_text(variant + "\n")

    def run_driver(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            try:
                code = bench.main(list(argv))
            except SystemExit as exc:
                code = exc.code
        return code, out.getvalue(), err.getvalue()

    def ab(self, *argv):
        self.out_n = getattr(self, "out_n", 0) + 1
        path = self.tmp / f"result-{self.out_n}.json"
        code, out, err = self.run_driver(
            "ab", "--base", "v0.1.0", "--output", str(path), *argv
        )
        result = json.loads(path.read_text()) if path.exists() else None
        return code, out, err, result

    def log(self):
        if not self.log_path.exists():
            return []
        return [line.split() for line in self.log_path.read_text().splitlines()]

    def runs(self, group="g"):
        return [
            (line[1], int(line[4]))
            for line in self.log()
            if line[0] == "run" and line[3] == group
        ]

    def spawn_driver(self, *argv):
        proc = subprocess.Popen(
            [sys.executable, str(DRIVER), *argv],
            cwd=self.repo,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        self.addCleanup(self.reap, proc)
        return proc

    @staticmethod
    def reap(proc):
        if proc.poll() is None:
            proc.kill()
        proc.wait()
        for pipe in (proc.stdout, proc.stderr):
            if pipe is not None and not pipe.closed:
                pipe.close()

    def wait_for_log(self, word, timeout=30):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if any(line[0] == word for line in self.log()):
                return
            time.sleep(0.02)
        self.fail(f"the stub never logged {word}")


# --- arithmetic ------------------------------------------------------------


class Arithmetic(unittest.TestCase):
    def test_ranks_cover_99_percent_and_the_next_pair_inward_does_not(self):
        self.assertGreaterEqual(bench.coverage(20, 4, 17), 0.99)
        self.assertGreaterEqual(bench.coverage(40, 12, 29), 0.99)
        self.assertLess(bench.coverage(20, 5, 16), 0.99)
        self.assertLess(bench.coverage(40, 13, 28), 0.99)
        # moving one rank alone is not the test: it still covers
        self.assertGreater(bench.coverage(20, 5, 17), 0.99)
        self.assertEqual(bench.RANKS, {20: (4, 17), 40: (12, 29)})

    def test_coverage_matches_brute_force_binomial(self):
        n, lo, hi = 20, 4, 17
        inside = sum(
            1
            for bits in range(2**n)
            if lo <= bin(bits).count("1") <= hi - 1
        )
        self.assertEqual(bench.coverage(n, lo, hi), inside / 2**n)

    def test_two_looks_stay_inside_the_one_sided_budget(self):
        first = bench.one_sided_error(20, 4)
        second = bench.one_sided_error(40, 12)
        self.assertAlmostEqual(first, 0.00129, places=5)
        self.assertAlmostEqual(second, 0.00321, places=5)
        self.assertLess(first + second, 0.005)
        self.assertEqual(sorted(bench.check_ranks()), ["20", "40"])

    def test_threshold_formulas(self):
        self.assertAlmostEqual(
            bench.threshold(0.05, "lower"), math.log(1.05), places=15
        )
        self.assertAlmostEqual(
            bench.threshold(0.05, "higher"), -math.log(0.95), places=15
        )
        self.assertGreater(
            bench.threshold(0.05, "higher"), bench.threshold(0.05, "lower")
        )

    def test_worse_is_positive_in_both_directions(self):
        self.assertGreater(bench.worse_log_ratio(1.0, 1.2, "lower"), 0)
        self.assertLess(bench.worse_log_ratio(1.0, 0.8, "lower"), 0)
        self.assertGreater(bench.worse_log_ratio(100.0, 80.0, "higher"), 0)
        self.assertLess(bench.worse_log_ratio(100.0, 120.0, "higher"), 0)

    def test_verdict_boundaries_are_strict(self):
        limit = bench.threshold(0.05, "lower")
        self.assertEqual(bench.verdict(limit + 1e-9, 1.0, limit), "regressed")
        self.assertEqual(bench.verdict(-1.0, limit - 1e-9, limit), "passed")
        self.assertEqual(bench.verdict(limit, 1.0, limit), "inconclusive")
        self.assertEqual(bench.verdict(-1.0, limit, limit), "inconclusive")
        self.assertEqual(bench.verdict(-1.0, 1.0, limit), "inconclusive")

    def test_interval_uses_the_pinned_order_statistics(self):
        self.assertEqual(bench.interval(list(range(1, 21))), (4, 17))
        self.assertEqual(bench.interval(list(range(40, 0, -1))), (12, 29))

    def test_judge_neutral_and_costly_controls(self):
        base = [1.0] * 20
        neutral = bench.judge(base, [1.0] * 20, "lower", 0.05)
        self.assertEqual(neutral["verdict"], "passed")
        self.assertEqual(neutral["slower_pairs"], 0)
        costly = bench.judge(base, [1.5] * 20, "lower", 0.05)
        self.assertEqual(costly["verdict"], "regressed")
        self.assertAlmostEqual(costly["worse_ratio"], 1.5)
        self.assertEqual(costly["slower_pairs"], 20)
        small = bench.judge(base, [1.04] * 20, "lower", 0.05)
        self.assertEqual(small["verdict"], "passed")  # a loss below tau passes
        # higher is better: a rate that falls by more than tau regresses
        rate = bench.judge([100.0] * 20, [90.0] * 20, "higher", 0.05)
        self.assertEqual(rate["verdict"], "regressed")
        faster = bench.judge([100.0] * 20, [120.0] * 20, "higher", 0.05)
        self.assertEqual(faster["verdict"], "passed")
        self.assertLess(faster["worse_ratio"], 1.0)

    def test_exit_precedence(self):
        status = bench.aggregate_status
        self.assertEqual(status(["passed", "inconclusive", "regressed"]), "regressed")
        self.assertEqual(status(["passed", "inconclusive"]), "inconclusive")
        self.assertEqual(status(["passed"]), "passed")
        self.assertEqual(
            bench.EXIT,
            {"passed": 0, "regressed": 1, "error": 2, "inconclusive": 3},
        )

    def test_protocol_pins_the_sampling_and_reduction_constants(self):
        pinned = {
            1: {
                "samples": 5,
                "warmup_samples": 1,
                "discarded": 1,
                "invocations": 20,
                "max_stages": 2,
                "ranks": {"20": [4, 17], "40": [12, 29]},
                "coverage": 0.99,
                "floor_ms": 5.0,
                "schedule": "interleaved",
                "reduction": "median-of-medians, mad, min",
            }
        }
        self.assertEqual(
            bench.protocol_constants(),
            pinned.get(bench.PROTOCOL),
            "a sampling or reduction constant changed: bump PROTOCOL and "
            "pin the new set here",
        )

    def test_figures_have_three_significant_digits(self):
        cases = {
            0.79: "0.790",
            0.7412: "0.741",
            12.34: "12.3",
            1234.5: "1,230",
            18400000: "18,400,000",
            0.9996: "1.00",
        }
        for value, text in cases.items():
            self.assertEqual(bench.figure(value), text)

    def test_only_the_managed_commands_exist(self):
        self.assertEqual(
            sorted(bench.COMMANDS), ["ab", "lint", "list", "record", "render"]
        )
        usage = bench.parser().format_help()
        self.assertNotIn("family-wise coverage", usage)
        self.assertIn(
            "nothing here is a family-wise claim", " ".join(usage.split())
        )


# --- strict parsers --------------------------------------------------------


class Parsers(unittest.TestCase):
    rows = [row("s.a"), row("s.b")]

    def measure(self, *objects):
        text = "".join(
            o if isinstance(o, str) else json.dumps(o) + "\n" for o in objects
        )
        return bench.parse_measurement(text, "g", self.rows, "a")

    def good(self, ident, **over):
        out = {
            "row": ident,
            "unit": "us/op",
            "samples": [1.0, 1.1, 1.2, 1.3, 1.4],
            "min_ms": 20.0,
        }
        out.update(over)
        return out

    def rejected(self, *objects):
        with self.assertRaises(bench.HarnessError) as caught:
            self.measure(*objects)
        return caught.exception

    def test_accepts_measured_and_na_rows(self):
        parsed = self.measure(
            self.good("s.a"), {"row": "s.b", "unit": "us/op", "na": "absent"}
        )["rows"]
        self.assertEqual(parsed["s.a"]["median"], 1.2)
        self.assertEqual(parsed["s.b"], {"na": "absent"})

    def test_rejects_malformed_output(self):
        b = self.good("s.b")
        self.assertIn("not JSON", self.rejected("{nope\n", b).message)
        self.assertIn("not a JSON object", self.rejected("[1]\n", b).message)
        self.assertIn("unknown row", self.rejected(self.good("s.z"), b).message)
        dup = self.rejected(self.good("s.a"), self.good("s.a"), b)
        self.assertEqual((dup.message, dup.row), ("duplicate row", "s.a"))
        missing = self.rejected(self.good("s.a"))
        self.assertEqual((missing.message, missing.row), ("missing row", "s.b"))
        self.assertIn("unit", self.rejected(self.good("s.a", unit="ms"), b).message)
        self.assertIn(
            "out of registry order", self.rejected(b, self.good("s.a")).message
        )

    def test_rejects_bad_samples(self):
        b = self.good("s.b")
        for samples in ([1.0] * 4, [1.0] * 6, [1.0, 1.0, 1.0, 1.0, 0.0],
                        [1.0, 1.0, 1.0, 1.0, -1.0], [1.0, 1.0, 1.0, 1.0, "x"],
                        [1.0, 1.0, 1.0, 1.0, True]):
            self.rejected(self.good("s.a", samples=samples), b)
        for text in ("NaN", "Infinity"):
            line = json.dumps(self.good("s.a")).replace("1.4", text) + "\n"
            self.rejected(line, b)
        self.rejected(self.good("s.a", min_ms=0), b)

    def test_rejects_wrong_row_shape(self):
        b = self.good("s.b")
        both = self.good("s.a", na="x")
        self.assertIn("exactly one", self.rejected(both, b).message)
        neither = {"row": "s.a", "unit": "us/op"}
        self.assertIn("exactly one", self.rejected(neither, b).message)
        no_min = self.good("s.a")
        del no_min["min_ms"]
        self.rejected(no_min, b)
        with_min = {"row": "s.a", "unit": "us/op", "na": "x", "min_ms": 9.0}
        self.assertIn("extra field", self.rejected(with_min, b).message)
        self.rejected({"row": "s.a", "unit": "us/op", "na": ""}, b)

    def test_floor_is_applied_by_the_driver(self):
        parsed = self.measure(self.good("s.a", min_ms=4.9), self.good("s.b"))
        self.assertTrue(bench.under_floor(parsed["rows"]["s.a"]))
        self.assertFalse(bench.under_floor(parsed["rows"]["s.b"]))
        self.assertFalse(bench.under_floor({"na": "x"}))

    def test_group_unavailable(self):
        parsed = self.measure({"group": "g", "unavailable": "no api"})
        self.assertEqual(parsed, {"unavailable": "no api"})
        self.rejected({"group": "other", "unavailable": "no api"})

    def test_registry(self):
        text = "".join(json.dumps(r) + "\n" for r in self.rows)
        self.assertEqual(bench.parse_registry(text), self.rows)
        for broken in (
            dict(self.rows[0], better="faster"),
            dict(self.rows[0], tags=["core", "core"]),
            dict(self.rows[0], tags="core"),
            dict(self.rows[0], id="has space"),
            dict(self.rows[0], extra=1),
        ):
            with self.assertRaises(bench.HarnessError):
                bench.parse_registry(json.dumps(broken) + "\n")
        with self.assertRaises(bench.HarnessError):
            bench.parse_registry(text + json.dumps(self.rows[0]) + "\n")
        with self.assertRaises(bench.HarnessError):
            bench.parse_registry("")


# --- list and ab against the stub adapter ----------------------------------


class ListCommand(Fixture):
    def test_passes_the_registry_through_without_measuring(self):
        code, out, _ = self.run_driver("list")
        self.assertEqual(code, 0)
        expected = "".join(
            json.dumps(r) + "\n" for r in [row("s.a"), row("s.b", tags=())]
        )
        self.assertEqual(out, expected)
        self.assertEqual(self.log(), [["list"]])
        self.assertEqual(list((self.cache / "runs").iterdir()), [])

    def test_discovery_failure_exits_2(self):
        self.scenario(list_fail=True)
        code, out, err = self.run_driver("list")
        self.assertEqual((code, out), (2, ""))
        self.assertIn("list broke", err)
        self.scenario(list_raw="not json\n")
        self.assertEqual(self.run_driver("list")[0], 2)


class AbCommand(Fixture):
    def test_neutral_control_passes_on_exactly_20_pairs(self):
        self.candidate()
        code, out, err, result = self.ab()
        self.assertEqual(code, 0, err)
        self.assertEqual(result["status"], "passed")
        self.assertEqual(result["schema"], 1)
        self.assertEqual([r["id"] for r in result["rows"]], ["s.a"])
        self.assertEqual(result["rows"][0]["pairs"], 20)
        self.assertEqual(result["selection"], {"mode": "core", "rows": ["s.a"]})
        self.assertFalse(result["candidate"]["clean"])
        self.assertEqual(result["base"]["ref"], "v0.1.0")
        self.assertEqual(result["protocol"], bench.PROTOCOL)
        self.assertEqual(result["runner"], git(self.repo, "rev-parse", "HEAD"))
        self.assertEqual(
            result["driver"]["source_sha256"], bench.driver_digest()
        )
        self.assertRegex(result["driver"]["commit"], "^[0-9a-f]{40}$")
        self.assertIsNone(result["coverage"]["family_wise"])

        # two fresh arms with equal-length paths, built once each
        builds = [line for line in self.log() if line[0] == "build"]
        self.assertEqual([b[1:3] for b in builds], [["a", "base"], ["b", "cand"]])
        self.assertEqual(builds[0][3:5], builds[1][3:5])
        # a scratch source has no Git metadata: the adapter is told its
        # ref and the commit or tree digest that identifies it
        self.assertEqual(builds[0][5:], ["v0.1.0", result["base"]["commit"]])
        self.assertEqual(builds[1][5:], ["-", result["candidate"]["tree_sha256"]])
        # each arm's discarded invocation precedes the first pair, and the
        # two invocations of a pair are consecutive, alternating AB and BA
        runs = self.runs()
        self.assertEqual(runs[:2], [("a", 0), ("b", 0)])
        self.assertEqual(len(runs), 42)
        for pair in range(20):
            first, second = runs[2 + 2 * pair], runs[3 + 2 * pair]
            order = ("a", "b") if pair % 2 == 0 else ("b", "a")
            self.assertEqual((first[0], second[0]), order)
            self.assertEqual((first[1], second[1]), (pair + 1, pair + 1))
        stored = result["groups"]["g"]["invocations"]
        self.assertEqual(len(stored), 42)
        self.assertEqual(stored[0]["stage"], "discard")
        self.assertEqual(stored[2]["rows"]["s.a"]["samples"], [1.0] * 5)

        # stdout: one pipe table, a blank line, then result: and next:
        lines = out.splitlines()
        self.assertTrue(lines[0].startswith("| row | unit | pairs |"))
        self.assertRegex(lines[1], r"^\|[-:|]+\|$")
        self.assertTrue(all(line.count("|") == 10 for line in lines[:3]))
        self.assertIn("| s.a | us/op | 20 |", lines[2])
        self.assertEqual(lines[3], "")
        self.assertTrue(lines[4].startswith("result: passed"))
        self.assertIn("not the run", lines[4])
        self.assertTrue(lines[5].startswith("next:"))
        self.assertEqual(len(lines), 6)
        # progress stays on stderr
        for needle in ("build arm a: start", "build arm b: done",
                       "selftest arm a: start", "group g: first stage",
                       "group g: pair 5", "group g: pair 20"):
            self.assertIn(needle, err)
        self.assertNotIn("bench:", out)
        # the run directory is gone; no record file was touched
        self.assertEqual(list((self.cache / "runs").iterdir()), [])
        self.assertFalse((self.repo / "bench" / "records").exists())
        self.assertEqual(git(self.repo, "status", "--porcelain"), "M impl.txt")

    def test_costly_control_regresses(self):
        self.candidate()
        self.scenario(
            registry=[row("s.a"), row("s.b", tags=())],
            values={"cand": {"s.a": 1.5}},
        )
        code, out, _, result = self.ab()
        self.assertEqual((code, result["status"]), (1, "regressed"))
        self.assertAlmostEqual(result["rows"][0]["worse_ratio"], 1.5)
        self.assertEqual(result["rows"][0]["slower_pairs"], 20)
        self.assertIn("next: investigate s.a", out)
        self.assertIn("do not rerun", out)

    def test_higher_is_better_row(self):
        self.candidate()
        self.scenario(
            registry=[row("s.a", better="higher", unit="ops/s")],
            values={"base": {"s.a": 100.0}, "cand": {"s.a": 80.0}},
        )
        code, _, _, result = self.ab()
        self.assertEqual((code, result["rows"][0]["verdict"]), (1, "regressed"))
        self.assertAlmostEqual(result["rows"][0]["worse_ratio"], 1.25)

    def test_second_stage_reuses_the_arms_and_judges_on_40(self):
        mixed = [1.0, 1.2] * 10  # half the pairs over the limit
        self.candidate()
        self.scenario(
            registry=[row("s.a"), row("s.b")],
            values={
                "cand": {
                    # inconclusive at 20, decided by a clean second stage
                    "s.a": after_discard(mixed, [1.0] * 20),
                    # decided at 20: the second stage cannot change it
                    "s.b": after_discard([1.0] * 20, [2.0] * 20),
                }
            },
        )
        code, out, err, result = self.ab()
        self.assertEqual(code, 0, err)
        by_id = {r["id"]: r for r in result["rows"]}
        self.assertEqual(by_id["s.a"]["pairs"], 40)
        self.assertEqual(by_id["s.a"]["verdict"], "passed")
        self.assertEqual(by_id["s.a"]["first_stage"]["verdict"], "inconclusive")
        self.assertEqual(by_id["s.a"]["first_stage"]["pairs"], 20)
        self.assertEqual(by_id["s.b"]["pairs"], 20)
        self.assertEqual(by_id["s.b"]["verdict"], "passed")
        # 40 pairs in the same two arms, with no second discarded invocation
        self.assertEqual(len([l for l in self.log() if l[0] == "build"]), 2)
        runs = self.runs()
        self.assertEqual(len(runs), 82)
        self.assertEqual([n for arm, n in runs if arm == "a"], list(range(41)))
        self.assertEqual(len(result["groups"]["g"]["invocations"]), 82)
        self.assertIn("group g: second stage", err)
        self.assertIn("| s.a | us/op | 40 |", out)
        self.assertIn("| s.b | us/op | 20 |", out)

    def test_still_inconclusive_at_40_exits_3(self):
        self.candidate()
        self.scenario(
            registry=[row("s.a")],
            values={"cand": {"s.a": after_discard([1.0, 1.2] * 20)}},
        )
        code, out, _, result = self.ab()
        self.assertEqual((code, result["status"]), (3, "inconclusive"))
        self.assertEqual(result["rows"][0]["pairs"], 40)
        self.assertEqual(len(self.runs()), 82)
        self.assertIn("inconclusive at 40 pairs", out)
        self.assertIn("do not rerun automatically", out)
        self.assertIn("not covered by this run's per-row error budget", out)

    def test_regression_outranks_inconclusive(self):
        self.candidate()
        self.scenario(
            registry=[row("s.a"), row("s.b")],
            values={
                "cand": {"s.a": after_discard([1.0, 1.2] * 20), "s.b": 2.0}
            },
        )
        code, _, _, result = self.ab()
        self.assertEqual((code, result["status"]), (1, "regressed"))

    def test_row_and_tag_selection_use_the_same_protocol(self):
        self.candidate()
        self.scenario(
            registry=[
                row("s.a"),
                row("s.b", tags=("slow",)),
                row("t.c", group="h", tags=()),
            ]
        )
        code, out, _, result = self.ab("--row", "t.c")
        self.assertEqual(code, 0)
        self.assertEqual(result["selection"], {"mode": "row", "rows": ["t.c"]})
        self.assertEqual(result["rows"][0]["pairs"], 20)
        self.assertEqual(len(self.runs("h")), 42)
        self.assertEqual(self.runs("g"), [])  # an unselected group never runs
        self.assertEqual(len(result["selftest"]["a"]), 1)
        self.assertIn("next: core rows not in this run: s.a", out)
        code, _, _, result = self.ab("--tag", "slow")
        self.assertEqual(code, 0)
        self.assertEqual(
            result["selection"], {"mode": "tag", "tag": "slow", "rows": ["s.b"]}
        )
        self.assertEqual(self.ab("--row", "nope")[0], 2)
        self.assertEqual(self.ab("--tag", "nope")[0], 2)
        self.assertEqual(self.run_driver("ab", "--base", "v0.1.0", "--tag", "x",
                                         "--row", "s.a")[0], 2)

    def test_na_rules(self):
        self.candidate()
        na = {"na": "could not find function"}
        registry = [row("s.a"), row("s.b", tags=())]
        # a selected row that is na in an arm: exit 2
        self.scenario(registry=registry, values={"base": {"s.a": na}})
        code, _, _, result = self.ab()
        self.assertEqual(code, 2)
        self.assertEqual(result["error"]["row"], "s.a")
        self.assertEqual(result["error"]["arm"], "a")
        # an unselected row that is na throughout changes nothing
        self.scenario(
            registry=registry, values={"base": {"s.b": na}, "cand": {"s.b": na}}
        )
        self.assertEqual(self.ab()[0], 0)
        # na in one arm only: exit 2, naming the row
        self.scenario(registry=registry, values={"base": {"s.b": na}})
        code, _, err, result = self.ab()
        self.assertEqual(code, 2)
        self.assertEqual(result["error"]["row"], "s.b")
        self.assertIn("s.b", err)
        # na in some invocations only: exit 2, naming the row
        self.scenario(
            registry=registry,
            values={"cand": {"s.b": [1.0, 1.0, 1.0, 1.0, na]}},
        )
        code, _, _, result = self.ab()
        self.assertEqual(code, 2)
        self.assertEqual(result["error"]["row"], "s.b")
        self.assertEqual(result["status"], "error")

    def test_floor_applies_to_selected_rows_only(self):
        self.candidate()
        registry = [row("s.a"), row("s.b", tags=())]
        self.scenario(registry=registry, min_ms={"s.b": 1.0})
        self.assertEqual(self.ab()[0], 0)
        self.scenario(registry=registry, min_ms={"s.a": 4.99})
        code, _, _, result = self.ab()
        self.assertEqual(code, 2)
        self.assertEqual(result["error"]["row"], "s.a")
        self.assertIn("floor", result["error"]["message"])

    def test_malformed_runner_output_is_an_error_with_captured_stdout(self):
        self.candidate()
        self.scenario(
            registry=[row("s.a")],
            raw={"cand": {"g": '{"row": "s.a", "unit": "ms", "na": "x"}\n'}},
        )
        code, out, _, result = self.ab()
        self.assertEqual((code, result["status"]), (2, "error"))
        self.assertEqual(result["error"]["stage"], "measure")
        self.assertEqual(result["error"]["arm"], "b")
        self.assertIn('"unit": "ms"', result["error"]["stdout"])
        self.assertTrue(out.startswith("result: error in measure"))
        self.assertIn("next: fix the measure (row s.a) failure", out)
        # the base arm's discarded invocation is retained as partial data
        self.assertEqual(len(result["groups"]["g"]["invocations"]), 1)

    def test_build_failure_writes_a_structured_error(self):
        self.candidate()
        self.scenario(registry=[row("s.a")], build_fail="cand")
        code, out, err, result = self.ab()
        self.assertEqual(code, 2)
        self.assertEqual(result["error"]["stage"], "build")
        self.assertEqual(result["error"]["arm"], "b")
        self.assertIn("cc: error: boom", result["error"]["stderr"])
        self.assertIn("compiling", result["error"]["stdout"])
        self.assertIn("cc: error: boom", err)
        self.assertNotIn("|", out)
        self.assertEqual(list((self.cache / "runs").iterdir()), [])

    def test_group_that_did_not_build_is_an_error(self):
        self.candidate()
        self.scenario(registry=[row("s.a")], unavailable={"base": "g"})
        code, _, _, result = self.ab()
        self.assertEqual(code, 2)
        self.assertEqual(result["error"]["stage"], "build")
        self.assertIn("no mizu_x", result["error"]["message"])

    def test_identity_and_toolchain_mismatches_are_errors(self):
        self.candidate()
        self.scenario(
            registry=[row("s.a")],
            selftest_paths={"cand": ["/usr/lib/ambient/pkg"]},
        )
        code, _, _, result = self.ab()
        self.assertEqual(code, 2)
        self.assertEqual(result["error"]["stage"], "selftest")
        self.assertIn("outside the arm", result["error"]["message"])
        self.assertEqual(self.runs(), [])
        self.scenario(
            registry=[row("s.a")], toolchain={"cand": {"flags": "-O3"}}
        )
        code, _, _, result = self.ab()
        self.assertEqual(code, 2)
        self.assertIn("different toolchains", result["error"]["message"])

    def test_timeout_kills_the_child_and_reports_an_error(self):
        self.candidate()
        self.scenario(registry=[row("s.a")], run_sleep=30)
        started = time.monotonic()
        code, _, _, result = self.ab("--timeout", "0.5")
        self.assertLess(time.monotonic() - started, 20)
        self.assertEqual((code, result["status"]), (2, "error"))
        self.assertEqual(result["error"]["stage"], "measure")
        self.assertIn("timed out", result["error"]["message"])
        self.assertEqual(bench.marked_pids(str(self.cache)), [])
        self.assertEqual(self.ab("--timeout", "0")[0], 2)
        self.assertEqual(self.ab("--tau", "1")[0], 2)
        self.assertEqual(self.ab("--tau", "0")[0], 2)

    def test_heartbeat_during_a_quiet_child(self):
        self.candidate()
        self.scenario(registry=[row("s.a")], run_sleep=0.7)
        with unittest.mock.patch.object(bench, "HEARTBEAT", 0.2):
            _, _, err, _ = self.ab("--timeout", "2")
        self.assertRegex(err, r"still running measure, arm a \(\d+ s\)")

    def test_unexpected_exception_is_an_internal_error(self):
        self.candidate()

        def boom(*args, **kwargs):
            raise RuntimeError("injected")

        with unittest.mock.patch.object(bench, "ab_group", boom):
            code, out, err, result = self.ab()
        self.assertEqual((code, result["status"]), (2, "error"))
        self.assertEqual(result["error"]["stage"], "internal")
        self.assertIn("injected", result["error"]["message"])
        self.assertIn("Traceback", err)
        self.assertTrue(out.startswith("result: error in internal"))
        self.assertEqual(list((self.cache / "runs").iterdir()), [])

    def test_output_path_rules(self):
        self.candidate()
        inside = self.repo / "result.json"
        code, _, err = self.run_driver(
            "ab", "--base", "v0.1.0", "--output", str(inside)
        )
        self.assertEqual(code, 2)
        self.assertIn("inside the measured repository", err)
        self.assertFalse(inside.exists())
        missing = self.tmp / "no-such-dir" / "r.json"
        self.assertEqual(
            self.run_driver("ab", "--base", "v0.1.0", "--output", str(missing))[0],
            2,
        )
        existing = self.tmp / "existing.json"
        existing.write_text("keep me")
        code, _, err = self.run_driver(
            "ab", "--base", "v0.1.0", "--output", str(existing)
        )
        self.assertEqual(code, 2)
        self.assertIn("exists", err)
        self.assertEqual(existing.read_text(), "keep me")
        self.assertEqual(self.log(), [])  # refused before any child ran

    def test_two_default_results_in_one_second_are_both_kept(self):
        class Frozen(bench.dt.datetime):
            @classmethod
            def now(cls, tz=None):
                return cls(2026, 1, 2, 3, 4, 5, tzinfo=tz)

        self.candidate()
        self.scenario(registry=[row("s.a")], build_fail="base")
        with unittest.mock.patch.object(bench.dt, "datetime", Frozen):
            runs = [self.run_driver("ab", "--base", "v0.1.0") for _ in "12"]
        self.assertEqual([code for code, _, _ in runs], [2, 2])
        paths = [
            Path(out.splitlines()[0].rsplit("json ", 1)[1])
            for _, out, _ in runs
        ]
        self.assertNotEqual(*paths)
        for path in paths:
            self.assertEqual(json.loads(path.read_text())["status"], "error")

    def test_replication_keeps_the_earlier_result_and_retention_is_bounded(self):
        self.candidate()
        self.scenario(registry=[row("s.a")], build_fail="base")
        explicit = self.tmp / "kept.json"
        self.assertEqual(
            self.run_driver("ab", "--base", "v0.1.0", "--output", str(explicit))[0],
            2,
        )
        results = self.cache / "results" / "repo"
        for index in range(25):
            stale = results / f"old-{index:02d}.json"
            stale.write_text("{}")
            os.utime(stale, (1000 + index, 1000 + index))
        code, out, _ = self.run_driver("ab", "--base", "v0.1.0")
        self.assertEqual(code, 2)
        kept = sorted(p.name for p in results.glob("*.json"))
        self.assertEqual(len(kept), bench.RETAINED_RESULTS)
        self.assertEqual(
            [name for name in kept if name.startswith("old-")],
            [f"old-{index:02d}.json" for index in range(6, 25)],
        )
        written = out.splitlines()[0].rsplit("json ", 1)[1]
        self.assertTrue(Path(written).is_file())
        self.assertEqual(json.loads(Path(written).read_text())["status"], "error")
        # a second default-cache result keeps the first; --output is untouched
        self.run_driver("ab", "--base", "v0.1.0")
        self.assertTrue(Path(written).is_file())
        self.assertTrue(explicit.is_file())

    def test_bad_base_ref(self):
        code, _, _, result = self.ab()  # clean tree: still fine
        self.assertEqual(code, 0)
        self.assertTrue(result["candidate"]["clean"])
        code, _, err = self.run_driver("ab", "--base", "no-such-ref")
        self.assertEqual(code, 2)
        self.assertIn("is not a commit", err)

    def test_candidate_is_the_working_tree_not_ignored_files(self):
        (self.repo / ".gitignore").write_text("ignored.txt\n")
        self.commit("ignore")
        (self.repo / "ignored.txt").write_text("x")
        (self.repo / "untracked.txt").write_text("y")
        git(self.repo, "rm", "-q", "--cached", "bench/notes.md")
        os.remove(self.repo / "bench" / "notes.md")
        (self.repo / "bench" / "notes.md").write_text(NOTES)
        with bench.Session(bench.managed_repo(self.repo), "ab", 60) as session:
            source, digest = session.source_from_tree("b")
            names = sorted(
                str(p.relative_to(source)) for p in source.rglob("*") if p.is_file()
            )
            (self.repo / "untracked.txt").write_text("z")
            (self.repo / "impl.txt").unlink()
            shutil.rmtree(source)
            source, changed = session.source_from_tree("b")
            self.assertFalse((source / "impl.txt").exists())
        self.assertEqual(
            names,
            [".gitignore", "bench/notes.md", "impl.txt", "tools/bench-arm.sh",
             "untracked.txt"],
        )
        self.assertNotEqual(digest, changed)


# --- processes: lock, signals, sweep ---------------------------------------


class Processes(Fixture):
    def test_second_command_waits_on_the_host_lock_and_names_the_holder(self):
        self.scenario(registry=[row("s.a")], run_sleep=30)
        first = self.spawn_driver("ab", "--base", "v0.1.0")
        self.wait_for_log("run")
        second = self.spawn_driver("list")
        line = second.stderr.readline()
        self.assertIn("waiting for the host lock held by pid", line)
        self.assertIn(str(first.pid), line)
        self.assertIn("repo ab", line)
        self.assertIn("started 20", line)
        first.send_signal(signal.SIGTERM)
        self.assertEqual(first.wait(timeout=30), 2)
        out, _ = second.communicate(timeout=30)
        self.assertEqual(second.returncode, 0)
        self.assertEqual(out, json.dumps(row("s.a")) + "\n")

    def test_sigterm_leaves_no_child_and_no_run_directory(self):
        self.scenario(registry=[row("s.a")], run_sleep=60, spawn=True)
        output = self.tmp / "term.json"
        proc = self.spawn_driver(
            "ab", "--base", "v0.1.0", "--output", str(output)
        )
        self.wait_for_log("run")
        time.sleep(0.2)
        proc.send_signal(signal.SIGTERM)
        self.assertEqual(proc.wait(timeout=30), 2)
        self.assertEqual(bench.marked_pids(str(self.cache)), [])
        self.assertEqual(list((self.cache / "runs").iterdir()), [])
        result = json.loads(output.read_text())
        self.assertEqual(result["error"]["stage"], "signal")
        self.assertIn("SIGTERM", result["error"]["message"])

    def test_sigkill_is_repaired_by_the_next_command(self):
        self.scenario(registry=[row("s.a")], run_sleep=120)
        proc = self.spawn_driver("ab", "--base", "v0.1.0")
        self.wait_for_log("run")
        proc.kill()
        proc.wait(timeout=30)
        run_dirs = list((self.cache / "runs").iterdir())
        self.assertEqual(len(run_dirs), 1)
        survivors = bench.marked_pids(str(self.cache))
        if not survivors:
            self.skipTest("this host hides the environment of the stub")
        for pid in survivors:
            self.addCleanup(lambda p=pid: bench._alive(p) and os.kill(p, 9))
        # one of this user's processes that does not carry the mark
        env = {k: v for k, v in os.environ.items() if k != "MIZU_BENCH_RUN"}
        bystander = subprocess.Popen(
            [sys.executable, "-c", "import time; time.sleep(120)"], env=env
        )
        self.addCleanup(self.reap, bystander)
        self.scenario(registry=[row("s.a")])
        code, _, err = self.run_driver("list")
        self.assertEqual(code, 0)
        self.assertIn("removing interrupted run directory", err)
        self.assertEqual(bench.marked_pids(str(self.cache)), [])
        self.assertFalse(run_dirs[0].exists())
        self.assertIsNone(bystander.poll())


# --- records, render, lint -------------------------------------------------


def sample_record(platform="m4pro-macos"):
    return {
        "schema": 1,
        "protocol": 1,
        "driver": {"commit": "a" * 40, "source_sha256": "b" * 64},
        "platform": {"id": platform, "cpu": "Apple M4 Pro", "os_family": "macos"},
        "toolchain": {
            "language": "R 4.6.2",
            "compiler": "Apple clang 21",
            "flags": "-O2",
            "dependencies": {"bench": "1.1.4"},
        },
        "runner": "c" * 40,
        "date": "2026-12-08",
        "os": "macOS 27.2",
        "rows": [
            {"id": "seq.channel", "unit": "us/rt", "better": "lower",
             "tags": ["core", "channel"]},
            {"id": "future.row", "unit": "us/task", "better": "lower",
             "tags": ["pool"]},
        ],
        "slots": {
            "minor": {
                "ref": "v0.1.0",
                "commit": "d" * 40,
                "values": {
                    "seq.channel": {"median": 0.790, "mad": 0.012, "min": 0.771},
                    "future.row": {"na": "API absent in this ref"},
                },
            },
            "latest": {
                "ref": "v0.1.1",
                "commit": "e" * 40,
                "values": {
                    "seq.channel": {"median": 0.741, "mad": 0.011, "min": 0.722},
                    "future.row": {"na": "API absent in this ref"},
                },
            },
        },
    }


BLOCK = """<!-- bench:begin m4pro-macos -->
### m4pro-macos — R 4.6.2, Apple clang 21, -O2

| row | unit | minor v0.1.0 | latest v0.1.1 |
|---|---|---:|---:|
| seq.channel | us/rt | 0.790 | 0.741 |
| future.row | us/task | — | — |
<!-- bench:end m4pro-macos -->
"""


class Records(unittest.TestCase):
    def test_block_is_a_pure_function_of_its_record(self):
        record = sample_record()
        self.assertEqual(bench.render_block(record), BLOCK)
        fixed = len(BLOCK.splitlines()) - len(record["rows"])
        more = copy.deepcopy(record)
        more["rows"].append(
            {"id": "x.y", "unit": "ms", "better": "lower", "tags": []}
        )
        for slot in more["slots"].values():
            slot["values"]["x.y"] = {"median": 1234.5, "mad": 0.0, "min": 1200.0}
        self.assertEqual(
            len(bench.render_block(more).splitlines()), fixed + 3
        )
        self.assertIn("| x.y | ms | 1,230 | 1,230 |", bench.render_block(more))
        # tags are provenance: they never reach the rendering
        retagged = copy.deepcopy(record)
        retagged["rows"][0]["tags"] = ["other"]
        self.assertEqual(bench.render_block(retagged), BLOCK)

    def test_schema_round_trip(self):
        record = sample_record()
        text = bench.dump_record(record)
        self.assertEqual(json.loads(text), record)
        self.assertEqual(bench.dump_record(json.loads(text)), text)
        self.assertEqual(bench.record_problems(record, "m4pro-macos"), [])

    def test_record_validation(self):
        def problems(mutate):
            record = sample_record()
            mutate(record)
            return bench.record_problems(record, "m4pro-macos")

        def setter(path, value):
            def mutate(record):
                node = record
                for key in path[:-1]:
                    node = node[key]
                node[path[-1]] = value
            return mutate

        values = ["slots", "minor", "values", "seq.channel"]
        for mutate in (
            setter(["schema"], 2),
            setter(["protocol"], "1"),
            setter(["driver", "source_sha256"], "xyz"),
            setter(["driver", "commit"], "abc"),
            setter(["platform", "id"], "other"),
            setter(["runner"], "main"),
            setter(["date"], "8 Dec"),
            setter(["toolchain", "flags"], ""),
            setter(["rows", 0, "tags"], ["core", "core"]),
            setter(["rows", 0, "tags"], ["core", 1]),
            setter(["rows", 0, "tags"], "core"),
            setter(["rows", 1, "id"], "seq.channel"),
            setter(["rows", 0, "better"], "faster"),
            setter(values, {"median": 0.0, "mad": 0.0, "min": 0.1}),
            setter(values, {"median": float("nan"), "mad": 0.0, "min": 0.1}),
            setter(values, {"median": 1.0, "mad": -1.0, "min": 0.1}),
            setter(values, {"median": 1.0, "min": 0.1}),
            setter(values, {"na": "x", "median": 1.0}),
            setter(values, {"na": ""}),
            setter(["slots", "minor", "values", "extra.row"], {"na": "x"}),
            setter(["slots", "latest", "commit"], "tag"),
            lambda r: r["slots"]["minor"]["values"].pop("future.row"),
            lambda r: r["slots"].pop("latest"),
        ):
            self.assertTrue(problems(mutate), mutate)
        # one commit never shows two different figures side by side
        self.assertTrue(
            problems(setter(["slots", "latest", "commit"], "d" * 40))
        )
        # a zero spread is a legitimate measurement
        self.assertEqual(
            problems(setter(values, {"median": 1.0, "mad": 0.0, "min": 1.0})), []
        )
        # stored tags are validated for shape only, never re-evaluated
        self.assertEqual(problems(setter(["rows", 0, "tags"], [])), [])

    def test_render_places_replaces_and_removes_blocks(self):
        record = sample_record()
        placed = bench.render_notes(NOTES, {"m4pro-macos": record})
        self.assertEqual(
            placed, NOTES.replace("-->\n", "-->\n\n" + BLOCK, 1)
        )
        self.assertEqual(bench.lint_problems(placed, {"m4pro-macos": record}), [])
        self.assertEqual(bench.render_notes(placed, {"m4pro-macos": record}), placed)
        # recording again with the same registry changes no line count
        changed = copy.deepcopy(record)
        changed["slots"]["latest"]["values"]["seq.channel"]["median"] = 0.5
        again = bench.render_notes(placed, {"m4pro-macos": changed})
        self.assertEqual(len(again.splitlines()), len(placed.splitlines()))
        self.assertIn("| seq.channel | us/rt | 0.790 | 0.500 |", again)
        # a second platform lands after the last block; removal restores
        other = sample_record("linux-x86")
        both = bench.render_notes(
            placed, {"m4pro-macos": record, "linux-x86": other}
        )
        self.assertEqual(
            bench.lint_problems(both, {"m4pro-macos": record, "linux-x86": other}),
            [],
        )
        self.assertLess(both.index("m4pro-macos"), both.index("linux-x86"))
        self.assertEqual(bench.render_notes(both, {"m4pro-macos": record}), placed)
        self.assertEqual(bench.render_notes(placed, {}), NOTES)
        with self.assertRaises(bench.HarnessError):
            bench.render_notes("# no anchor\n", {"m4pro-macos": record})

    def test_lint_findings(self):
        record = sample_record()
        records = {"m4pro-macos": record}
        placed = bench.render_notes(NOTES, records)
        self.assertEqual(bench.lint_problems(placed, records), [])
        edited = placed.replace("0.741", "0.641")
        self.assertIn("differs from its record", bench.lint_problems(edited, records)[0])
        self.assertIn(
            "record file without a block", bench.lint_problems(NOTES, records)[0]
        )
        self.assertIn(
            "block in notes.md without a record file",
            bench.lint_problems(placed, {})[0],
        )
        stale = copy.deepcopy(record)
        stale["slots"]["latest"]["values"]["seq.channel"]["median"] = 0.5
        self.assertIn(
            "differs", bench.lint_problems(placed, {"m4pro-macos": stale})[0]
        )
        unclosed = placed.replace("<!-- bench:end m4pro-macos -->\n", "")
        self.assertTrue(bench.lint_problems(unclosed, records))
        self.assertTrue(bench.lint_problems(placed + BLOCK, records))
        self.assertIn(
            "unparseable",
            bench.lint_problems(placed, {"m4pro-macos": "unparseable: x"})[0],
        )

    def test_render_and_lint_need_no_git_no_adapter_and_no_tags(self):
        tmp = Path(tempfile.mkdtemp(prefix="bench-lint-")).resolve()
        self.addCleanup(shutil.rmtree, tmp, True)
        (tmp / "benchmarks" / "records").mkdir(parents=True)
        (tmp / "benchmarks" / "notes.md").write_text(NOTES)
        (tmp / "benchmarks" / "records" / "m4pro-macos.json").write_text(
            bench.dump_record(sample_record())
        )
        env = {**os.environ, "GIT_DIR": str(tmp / "nowhere"), "PATH": "/nonexistent"}

        def run(command, cwd=tmp):
            return subprocess.run(
                [sys.executable, str(DRIVER), command],
                cwd=cwd, env=env, capture_output=True, text=True,
            )

        lint = run("lint")
        self.assertEqual(lint.returncode, 1)
        self.assertIn("record file without a block", lint.stderr)
        self.assertEqual(run("render", tmp / "benchmarks").returncode, 0)
        self.assertEqual(run("lint").returncode, 0, lint.stderr)
        notes = (tmp / "benchmarks" / "notes.md").read_text()
        self.assertIn(BLOCK, notes)
        (tmp / "benchmarks" / "notes.md").write_text(notes.replace("0.790", "0.79"))
        self.assertEqual(run("lint").returncode, 1)
        self.assertEqual(run("render").returncode, 0)
        self.assertEqual((tmp / "benchmarks" / "notes.md").read_text(), notes)


class RecordCommand(Fixture):
    def setUp(self):
        super().setUp()
        self.records = self.repo / "bench" / "records"
        self.notes = self.repo / "bench" / "notes.md"

    def release(self, tag="v0.1.1", variant="next"):
        self.candidate(variant)
        head = self.commit(f"release {tag}")
        git(self.repo, "tag", tag)
        self.push()
        return head

    def record(self, *argv):
        return self.run_driver("record", *argv)

    def test_first_record_creates_the_file_and_its_block(self):
        self.scenario(
            registry=[row("s.a", tags=("core", "pool")), row("s.b", tags=())],
            values={"base": {"s.a": after_discard(list(range(1, 21))),
                             "s.b": {"na": "could not find function"}}},
        )
        code, out, err = self.record(
            "--platform", "stub-host", "--minor", "v0.1.0", "--latest", "v0.1.0"
        )
        self.assertEqual(code, 0, err)
        record = json.loads((self.records / "stub-host.json").read_text())
        self.assertEqual(bench.record_problems(record, "stub-host"), [])
        # two tags on one commit: one arm, identical values in both slots
        self.assertEqual(len([l for l in self.log() if l[0] == "build"]), 1)
        self.assertEqual(record["slots"]["minor"], record["slots"]["latest"])
        # one invocation discarded ahead of the 20 that are stored
        self.assertEqual(self.runs(), [("a", n) for n in range(21)])
        self.assertEqual(
            record["slots"]["minor"]["values"]["s.a"],
            {"median": 10.5, "mad": 5.0, "min": 1.0},
        )
        self.assertEqual(
            record["slots"]["minor"]["values"]["s.b"],
            {"na": "could not find function"},
        )
        self.assertEqual(
            record["rows"],
            [{"id": "s.a", "unit": "us/op", "better": "lower",
              "tags": ["core", "pool"]},
             {"id": "s.b", "unit": "us/op", "better": "lower", "tags": []}],
        )
        head = git(self.repo, "rev-parse", "HEAD")
        self.assertEqual(record["runner"], head)
        self.assertEqual(record["slots"]["latest"]["commit"], head)
        self.assertEqual(record["protocol"], bench.PROTOCOL)
        self.assertEqual(record["driver"]["source_sha256"], bench.driver_digest())
        self.assertEqual(record["toolchain"]["language"], "Stub 1.0")
        self.assertEqual(record["platform"]["id"], "stub-host")
        self.assertNotIn("ratio", json.dumps(record))
        notes = self.notes.read_text()
        self.assertIn("| s.a | us/op | 10.5 | 10.5 |", notes)
        self.assertIn("| s.b | us/op | — | — |", notes)
        self.assertEqual(self.run_driver("lint")[0], 0)
        # every na is printed for review; the raw samples stay in the cache
        self.assertIn("na: minor v0.1.0 s.b: could not find function", out)
        self.assertIn("na values to review: 2", out)
        raw_path = [l for l in out.splitlines() if l.startswith("raw result: ")]
        raw = json.loads(Path(raw_path[0].split(": ", 1)[1]).read_text())
        self.assertEqual(len(raw["groups"]["g"]["invocations"]), 21)
        self.assertEqual(raw["record"], record)
        # the platform flag may be omitted once exactly one file exists
        self.commit("record")
        self.push()
        code, _, err = self.record("--minor", "v0.1.0", "--latest", "v0.1.0")
        self.assertEqual(code, 0, err)
        self.assertEqual(len(self.notes.read_text().splitlines()),
                         len(notes.splitlines()))

    def test_two_commits_interleave_and_store_no_paired_statistic(self):
        self.release()
        self.scenario(
            registry=[row("s.a"), row("t.c", group="h", tags=())],
            values={"base": {"s.a": 2.0}, "next": {"s.a": 1.0}},
            toolchain={},
        )
        code, _, err = self.record(
            "--platform", "stub-host", "--minor", "v0.1.0", "--latest", "v0.1.1"
        )
        self.assertEqual(code, 0, err)
        builds = [l[1:3] for l in self.log() if l[0] == "build"]
        self.assertEqual(builds, [["a", "base"], ["b", "next"]])
        runs = self.runs()
        self.assertEqual(runs[:2], [("a", 0), ("b", 0)])
        self.assertEqual(len(runs), 42)
        for round_ in range(20):
            pair = (runs[2 + 2 * round_][0], runs[3 + 2 * round_][0])
            self.assertEqual(pair, ("a", "b") if round_ % 2 == 0 else ("b", "a"))
        self.assertEqual(len(self.runs("h")), 42)
        record = json.loads((self.records / "stub-host.json").read_text())
        self.assertEqual(record["slots"]["minor"]["values"]["s.a"]["median"], 2.0)
        self.assertEqual(record["slots"]["latest"]["values"]["s.a"]["median"], 1.0)
        self.assertEqual(
            sorted(record["slots"]["minor"]["values"]["s.a"]),
            ["mad", "median", "min"],
        )
        self.assertEqual(sorted(record), sorted(sample_record()))
        self.assertIn("| s.a | us/op | 2.00 | 1.00 |", self.notes.read_text())

    def unchanged(self, *argv, expect):
        before = (
            self.notes.read_bytes(),
            sorted((p.name, p.read_bytes()) for p in self.records.glob("*"))
            if self.records.exists()
            else None,
        )
        code, out, err = self.record(*argv)
        self.assertEqual(code, 2, err)
        self.assertIn(expect, err)
        after = (
            self.notes.read_bytes(),
            sorted((p.name, p.read_bytes()) for p in self.records.glob("*"))
            if self.records.exists()
            else None,
        )
        self.assertEqual(before, after)
        return err

    ARGS = ("--platform", "stub-host", "--minor", "v0.1.0", "--latest", "v0.1.0")

    def test_preconditions(self):
        (self.repo / "untracked.txt").write_text("x")
        self.unchanged(*self.ARGS, expect="clean tree")
        os.remove(self.repo / "untracked.txt")
        self.candidate("dirty")
        self.unchanged(*self.ARGS, expect="clean tree")
        git(self.repo, "checkout", "-q", "impl.txt")
        git(self.repo, "checkout", "-q", "-b", "feature")
        self.candidate("branch")
        self.commit("on a branch")
        self.unchanged(*self.ARGS, expect="not the local main commit")
        git(self.repo, "checkout", "-q", "main")
        self.candidate("unpushed")
        self.commit("unpushed")
        self.unchanged(*self.ARGS, expect="not reachable from origin/main")
        self.push()
        self.unchanged(
            "--platform", "stub-host", "--minor", "v0.1.0", "--latest", "v9",
            expect="is not a tag",
        )
        self.unchanged("--minor", "v0.1.0", "--latest", "v0.1.0",
                       expect="name one with --platform")
        self.unchanged("--platform", "Bad_Id", "--minor", "v0.1.0",
                       "--latest", "v0.1.0", expect="invalid platform id")
        self.assertEqual(self.log(), [])  # refused before any child ran
        confined = {"darwin_background": True, "qos_class": 0x21}
        with unittest.mock.patch.object(bench, "read_host_state", lambda: confined):
            self.unchanged(*self.ARGS, expect="confined")
        clamped = {"darwin_background": False, "qos_class": 0x09}
        with unittest.mock.patch.object(bench, "read_host_state", lambda: clamped):
            self.unchanged(*self.ARGS, expect="QoS class 0x09")
        self.assertIsNone(
            bench.confinement({"darwin_background": False, "qos_class": 0x21})
        )
        self.assertIsNotNone(
            bench.confinement({"darwin_background": False, "qos_class": 0x05})
        )

    def test_failures_leave_both_files_unchanged(self):
        self.assertEqual(self.record(*self.ARGS)[0], 0)
        self.commit("record")
        self.push()
        registry = [row("s.a"), row("s.b", tags=())]
        # under the floor in either slot, selected or not
        self.scenario(registry=registry, min_ms={"s.b": 4.0})
        self.unchanged(*self.ARGS, expect="floor")
        # na in some invocations only cannot be reduced
        self.scenario(
            registry=registry,
            values={"base": {"s.b": [1.0, 1.0, {"na": "flaky"}]}},
        )
        self.unchanged(*self.ARGS, expect="some invocations only")
        self.scenario(registry=registry, build_fail="base")
        self.unchanged(*self.ARGS, expect="cc: error: boom")
        self.scenario(registry=registry)
        # the driver source changed while the run was measuring
        digests = iter([bench.driver_digest(), "0" * 64])
        with unittest.mock.patch.object(
            bench, "driver_digest", lambda: next(digests)
        ):
            self.unchanged(*self.ARGS, expect="changed during the run")
        # another host's file is refused; the OS version is never compared
        path = self.records / "stub-host.json"
        record = json.loads(path.read_text())
        record["platform"]["cpu"] = "Some Other CPU"
        record["os"] = "Other OS 1.0"
        path.write_text(bench.dump_record(record))
        self.commit("foreign record")
        self.push()
        self.unchanged(*self.ARGS, expect="this host is")
        record["platform"]["cpu"] = bench.host_platform()["cpu"]
        path.write_text(bench.dump_record(record))
        self.commit("os upgrade")
        self.push()
        self.assertEqual(self.record(*self.ARGS)[0], 0)
        self.assertEqual(json.loads(path.read_text())["os"], bench.host_os())

    def test_group_that_did_not_build_is_na_in_a_record(self):
        self.release()
        self.scenario(registry=[row("s.a")], unavailable={"base": "g"})
        code, out, err = self.record(
            "--platform", "stub-host", "--minor", "v0.1.0", "--latest", "v0.1.1"
        )
        self.assertEqual(code, 0, err)
        record = json.loads((self.records / "stub-host.json").read_text())
        self.assertEqual(
            record["slots"]["minor"]["values"]["s.a"],
            {"na": "bench_x.c:1: error: no mizu_x"},
        )
        self.assertEqual(record["slots"]["latest"]["values"]["s.a"]["median"], 1.0)
        self.assertIn("| s.a | us/op | — | 1.00 |", self.notes.read_text())
        self.assertIn("na: minor v0.1.0 s.a", out)

    def test_release_ab_check(self):
        head = self.release()
        release = self.tmp / "release.json"
        code, _, err = self.run_driver(
            "ab", "--base", "v0.1.0", "--output", str(release)
        )
        self.assertEqual(code, 0, err)
        good = json.loads(release.read_text())
        self.assertTrue(good["candidate"]["clean"])
        args = ("--platform", "stub-host", "--minor", "v0.1.0", "--latest",
                "v0.1.1", "--release-ab")

        def variant(name, **changes):
            result = copy.deepcopy(good)
            for key, value in changes.items():
                node = result
                *path, last = key.split("__")
                for part in path:
                    node = node[part]
                node[last] = value
            path = self.tmp / f"{name}.json"
            path.write_text(json.dumps(result))
            return str(path)

        self.log_path.unlink()
        for name, changes, expect in (
            ("error", {"status": "error"}, "status is 'error'"),
            ("dirty", {"candidate__clean": False}, "not a clean working tree"),
            ("runner", {"runner": "f" * 40}, "runner commit is not HEAD"),
            ("rows", {"selection__mode": "row"}, "default core set"),
            ("tag", {"selection__mode": "tag"}, "default core set"),
            ("protocol", {"protocol": bench.PROTOCOL + 1}, "protocol"),
            ("schema", {"schema": 2}, "schema 1 ab result"),
            ("command", {"command": "record"}, "not an ab result"),
        ):
            self.unchanged(*args, variant(name, **changes), expect=expect)
        self.unchanged(*args, str(self.tmp / "absent.json"), expect="cannot read")
        # the tag must name the exact candidate commit
        self.unchanged(
            "--platform", "stub-host", "--minor", "v0.1.0", "--latest", "v0.1.0",
            "--release-ab", str(release), expect="does not resolve to HEAD",
        )
        self.assertEqual(self.log(), [])  # every refusal came before a build
        # the verdict is advisory: regressed and inconclusive results pass
        for status in ("regressed", "inconclusive"):
            code, out, err = self.record(*args, variant(status, status=status))
            self.assertEqual(code, 0, err)
            self.assertIn(f"release ab: {status} against base v0.1.0", out)
            self.commit(f"record after {status}")
            self.push()
            git(self.repo, "tag", "-f", "v0.1.1")
            good["runner"] = git(self.repo, "rev-parse", "HEAD")
        self.assertNotEqual(good["runner"], head)

    def test_ab_and_record_share_provenance(self):
        self.release()
        release = self.tmp / "release.json"
        self.assertEqual(
            self.run_driver("ab", "--base", "v0.1.0", "--output", str(release))[0],
            0,
        )
        code, _, err = self.record(
            "--platform", "stub-host", "--minor", "v0.1.0", "--latest", "v0.1.1",
            "--release-ab", str(release),
        )
        self.assertEqual(code, 0, err)
        result = json.loads(release.read_text())
        record = json.loads((self.records / "stub-host.json").read_text())
        for key in ("protocol", "runner", "driver"):
            self.assertEqual(result[key], record[key], key)
        self.assertNotIn("verdict", json.dumps(record))
        self.assertNotIn("status", record)

    def test_later_platform_record_does_not_need_the_tag_at_head(self):
        self.release()
        self.candidate("after-release")
        self.commit("main moved on")
        self.push()
        code, _, err = self.record(
            "--platform", "second-host", "--minor", "v0.1.0", "--latest", "v0.1.1"
        )
        self.assertEqual(code, 0, err)
        record = json.loads((self.records / "second-host.json").read_text())
        self.assertNotEqual(record["runner"], record["slots"]["latest"]["commit"])

    def test_interrupted_between_the_two_writes_is_seen_and_repaired(self):
        self.assertEqual(self.record(*self.ARGS)[0], 0)
        notes = self.notes.read_text()
        self.notes.write_text(NOTES)  # the record landed, its table did not
        code, _, err = self.run_driver("lint")
        self.assertEqual(code, 1)
        self.assertIn("record file without a block", err)
        self.assertEqual(self.run_driver("render")[0], 0)
        self.assertEqual(self.notes.read_text(), notes)
        self.assertEqual(self.run_driver("lint")[0], 0)
        self.assertEqual(self.log().count(["list"]), 1)  # the record's own


class BenchSources(unittest.TestCase):
    """`make check-bench-sources`: a registered bench source (one that
    includes bench.h) compiles against every release, so it never includes
    internal.h."""

    def check(self, *sources):
        root = DRIVER.parent.parent
        argv = ["make", "-C", str(root), "check-bench-sources"]
        if sources:
            argv.append("BENCH_SRC=" + " ".join(str(s) for s in sources))
        return subprocess.run(
            argv, capture_output=True, text=True, stdin=subprocess.DEVNULL
        )

    def test_registered_source_with_internal_header_fails(self):
        if shutil.which("make") is None:
            self.skipTest("no make")
        tmp = Path(tempfile.mkdtemp(prefix="bench-src-")).resolve()
        self.addCleanup(shutil.rmtree, tmp, True)
        good = tmp / "bench_good.c"
        good.write_text('#include "mizu.h"\n#include "bench.h"\n')
        report = tmp / "bench_report.c"
        report.write_text('#include "internal.h"\n')
        bad = tmp / "bench_bad.c"
        bad.write_text('#include "internal.h"\n#include "bench.h"\n')
        self.assertEqual(self.check(good, report).returncode, 0)
        failed = self.check(good, report, bad)
        self.assertNotEqual(failed.returncode, 0)
        self.assertIn("bench_bad.c", failed.stderr)
        self.assertNotIn("bench_report.c", failed.stderr)
        self.assertEqual(self.check().returncode, 0)  # the tree's own sources


if __name__ == "__main__":
    unittest.main()
