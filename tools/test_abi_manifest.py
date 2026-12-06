#!/usr/bin/env python3
"""Synthetic policy tests for tools/abi_manifest.py (stdlib only)."""

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOL = ROOT / "tools/abi_manifest.py"
BASELINE = """# synthetic fixture
release v0.1.0
abi 1
struct mizu_preamble 64
field mizu_preamble.magic 0
constant MIZU_TEST 42
string MIZU_IX_ATTR_NAMES "names"
"""


class AbiManifestTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(dir=os.environ.get("PA_SCRATCH_DIR"))
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.baseline = self.work / "baseline.manifest"
        self.current = self.work / "current.manifest"
        self.baseline.write_text(BASELINE, encoding="utf-8")
        self.current.write_text(BASELINE.replace("v0.1.0", "v0.2.0"), encoding="utf-8")

    def run_check(self, *extra):
        return subprocess.run(
            [
                sys.executable,
                str(TOOL),
                "check",
                "--baseline",
                str(self.baseline),
                "--current",
                str(self.current),
                *map(str, extra),
            ],
            check=False,
            capture_output=True,
            text=True,
        )

    def write_records(self, records, baseline_abi=1):
        path = self.work / "records.json"
        path.write_text(
            json.dumps({"baseline_abi": baseline_abi, "records": records}),
            encoding="utf-8",
        )
        return path

    def record(self, keys):
        return {
            "owner": "libmizu ABI maintainer",
            "rationale": "Synthetic reserved constant assignments for policy coverage.",
            "classification": "additive/backward-compatible",
            "keys": keys,
        }

    def test_clean_compare(self):
        result = self.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("ABI manifest: ok (ABI 1)", result.stdout)
        self.assertNotIn("@@", result.stdout)

    def test_abi_bump_accepts_semantic_differences_with_diff(self):
        self.current.write_text(
            "release v0.2.0\nabi 2\nstruct mizu_preamble 65\n"
            "constant MIZU_NEW 7\n",
            encoding="utf-8",
        )
        result = self.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("accepted ABI 1 -> 2", result.stdout)
        self.assertIn("-struct:mizu_preamble 64", result.stdout)
        self.assertIn("+struct:mizu_preamble 65", result.stdout)
        self.assertIn("-field:mizu_preamble.magic 0", result.stdout)
        self.assertIn("+constant:MIZU_NEW 7", result.stdout)

    def test_abi_downgrade_fails(self):
        self.baseline.write_text(
            BASELINE.replace("v0.1.0", "v0.2.0").replace("abi 1", "abi 2"),
            encoding="utf-8",
        )
        self.current.write_text(BASELINE.replace(" 42", " 43"), encoding="utf-8")
        result = self.run_check()
        self.assertEqual(result.returncode, 1)
        self.assertIn("ABI version downgrade 2 -> 1", result.stderr)
        self.assertIn("-constant:MIZU_TEST 42", result.stderr)
        self.assertIn("+constant:MIZU_TEST 43", result.stderr)

    def test_tooling_only_output_needs_no_record(self):
        self.current.write_text(
            "# reordered and respelled\nrelease v9.0.0\nabi 0x1\n"
            "string MIZU_IX_ATTR_NAMES    \"names\"\n"
            "constant MIZU_TEST 0x2A\n"
            "field mizu_preamble.magic 0x0\n"
            "struct mizu_preamble 0X40\n",
            encoding="utf-8",
        )
        result = self.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("@@", result.stdout)

    def test_exact_record_accepts_additive_key_list(self):
        with self.current.open("a", encoding="utf-8") as stream:
            stream.write("constant MIZU_NEW_A 7\nconstant MIZU_NEW_B 8\n")
        records = self.write_records(
            [self.record(["constant:MIZU_NEW_A", "constant:MIZU_NEW_B"])]
        )
        result = self.run_check("--records", records)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("accepted 2 recorded additive entries", result.stdout)
        self.assertIn("+constant:MIZU_NEW_A 7", result.stdout)

    def test_changed_existing_entry_always_fails(self):
        self.current.write_text(BASELINE.replace(" 42", " 43"), encoding="utf-8")
        records = self.write_records([self.record(["constant:MIZU_TEST"])])
        result = self.run_check("--records", records)
        self.assertEqual(result.returncode, 1)
        self.assertIn("changed existing entry constant:MIZU_TEST", result.stderr)
        self.assertIn("-constant:MIZU_TEST 42", result.stderr)
        self.assertIn("+constant:MIZU_TEST 43", result.stderr)

    def test_removed_existing_entry_always_fails(self):
        self.current.write_text(
            BASELINE.replace("field mizu_preamble.magic 0\n", ""), encoding="utf-8"
        )
        records = self.write_records([self.record(["field:mizu_preamble.magic"])])
        result = self.run_check("--records", records)
        self.assertEqual(result.returncode, 1)
        self.assertIn("removed existing entry field:mizu_preamble.magic", result.stderr)
        self.assertIn("-field:mizu_preamble.magic 0", result.stderr)

    def test_unrecorded_addition_fails_with_diff(self):
        with self.current.open("a", encoding="utf-8") as stream:
            stream.write("constant MIZU_NEW 7\n")
        result = self.run_check()
        self.assertEqual(result.returncode, 1)
        self.assertIn("unrecorded same-ABI addition constant:MIZU_NEW", result.stderr)
        self.assertIn("+constant:MIZU_NEW 7", result.stderr)

    def test_wildcard_record_is_rejected(self):
        with self.current.open("a", encoding="utf-8") as stream:
            stream.write("constant MIZU_NEW 7\n")
        records = self.write_records([self.record(["constant:MIZU_*"])])
        result = self.run_check("--records", records)
        self.assertEqual(result.returncode, 2)
        self.assertIn("invalid or wildcard key", result.stderr)

    def test_release_metadata_does_not_exempt_semantic_changes(self):
        self.current.write_text(BASELINE.replace("v0.1.0", "v9.0.0").replace(" 42", " 43"))
        result = self.run_check()
        self.assertEqual(result.returncode, 1)
        self.assertIn("changed existing entry", result.stderr)

    def test_release_gate_requires_advanced_baseline_and_empty_records(self):
        self.baseline.write_text(BASELINE.replace("v0.1.0", "v0.2.0"), encoding="utf-8")
        result = self.run_check("--require-release", "v0.2.0", "--require-no-records")
        self.assertEqual(result.returncode, 0, result.stderr)

        with self.current.open("a", encoding="utf-8") as stream:
            stream.write("constant MIZU_NEW 7\n")
        records = self.write_records([self.record(["constant:MIZU_NEW"])])
        result = self.run_check(
            "--records",
            records,
            "--require-release",
            "v0.2.0",
            "--require-no-records",
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("must be cleared for release", result.stderr)

        self.baseline.write_text(BASELINE, encoding="utf-8")
        result = self.run_check("--require-release", "v0.2.0")
        self.assertEqual(result.returncode, 1)
        self.assertIn("baseline release 'v0.1.0' does not match", result.stderr)


if __name__ == "__main__":
    unittest.main()
