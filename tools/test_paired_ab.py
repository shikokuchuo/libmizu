#!/usr/bin/env python3
"""Local validation of the paired A/B evidence driver (stdlib only)."""

import json
import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


DRIVER = Path(__file__).with_name("paired_ab.py")


class PairedAbTests(unittest.TestCase):
    def run_driver(self, baseline_code, candidate_code, executable=sys.executable):
        temporary = tempfile.TemporaryDirectory(dir=os.environ.get("PA_SCRATCH_DIR"))
        self.addCleanup(temporary.cleanup)
        output = Path(temporary.name) / "samples.json"
        commands = [
            f"{shlex.quote(executable)} -c {json.dumps(code)}"
            for code in (baseline_code, candidate_code)
        ]
        subprocess.run(
            [
                sys.executable,
                str(DRIVER),
                "--baseline",
                commands[0],
                "--candidate",
                commands[1],
                "--pairs",
                "2",
                "--warmup",
                "0",
                "--output",
                str(output),
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        return json.loads(output.read_text())

    def test_known_neutral_experiment_alternates_and_retains_raw_samples(self):
        code = (
            "import time; t=time.perf_counter(); time.sleep(0.001); "
            "print(time.perf_counter()-t)"
        )
        record = self.run_driver(code, code)
        self.assertEqual(len(record["samples"]), 4)
        self.assertEqual(
            [sample["order"] for sample in record["samples"]],
            ["AB", "AB", "BA", "BA"],
        )
        self.assertEqual(
            [sample["arm"] for sample in record["samples"]],
            ["baseline", "candidate", "candidate", "baseline"],
        )
        self.assertEqual(record["summary"][0]["pairs"], 2)

    def test_known_costly_experiment_is_visible_in_paired_differences(self):
        baseline = (
            "import time; t=time.perf_counter(); time.sleep(0.001); "
            "print(time.perf_counter()-t)"
        )
        candidate = baseline.replace("0.001", "0.03")
        record = self.run_driver(baseline, candidate)
        self.assertGreater(record["summary"][0]["paired_difference"]["median"], 0.01)

    def test_json_measurement_preserves_row_unit_and_metadata(self):
        code = "import json; print(json.dumps({'value': 2, 'row': 'tiny', 'unit': 'us', 'metadata': {'threads': 1}}))"
        record = self.run_driver(code, code)
        self.assertEqual(record["samples"][0]["row"], "tiny")
        self.assertEqual(record["samples"][0]["unit"], "us")
        self.assertEqual(record["samples"][0]["metadata"], {"threads": 1})

    def test_measurement_cannot_override_pairing_metadata(self):
        code = (
            "import json; print(json.dumps({'value': 1, 'pair': 99, "
            "'order': 'BB', 'arm': 'baseline'}))"
        )
        record = self.run_driver(code, code)
        self.assertEqual([s["pair"] for s in record["samples"]], [0, 0, 1, 1])
        self.assertEqual(
            [s["order"] for s in record["samples"]], ["AB", "AB", "BA", "BA"]
        )
        self.assertEqual(
            [s["arm"] for s in record["samples"]],
            ["baseline", "candidate", "candidate", "baseline"],
        )
        self.assertEqual(record["summary"][0]["pairs"], 2)

    def test_record_redacts_quoted_executable_path_with_spaces(self):
        temporary = tempfile.TemporaryDirectory(dir=os.environ.get("PA_SCRATCH_DIR"))
        self.addCleanup(temporary.cleanup)
        executable = Path(temporary.name) / "runtime with spaces" / "python"
        executable.parent.mkdir()
        executable.symlink_to(sys.executable)
        record = self.run_driver("print(1)", "print(1)", str(executable))
        for command in record["commands"].values():
            self.assertNotIn("runtime with spaces", command)
            self.assertNotRegex(command, r'(?:^|[=\s"\'])/')

    def test_record_redacts_absolute_command_paths_and_cwd(self):
        record = self.run_driver("print(1)", "print(1)")
        for command in record["commands"].values():
            self.assertNotIn(sys.executable, command)
            self.assertNotRegex(command, r'(?:^|[=\s"\'])/')
            self.assertNotRegex(command, r"[A-Za-z]:[\\/]")
            self.assertIn("print(1)", command)
        self.assertEqual(record["environment"]["cwd"], ".")


if __name__ == "__main__":
    unittest.main()
