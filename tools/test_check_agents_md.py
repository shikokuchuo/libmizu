#!/usr/bin/env python3

import subprocess
import tempfile
import unittest
from pathlib import Path

from check_agents_md import NOTES, problems

DESIGN = NOTES[1]


class CheckAgentsMdTests(unittest.TestCase):
    def repo(self, notes, allow=""):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        (root / "src").mkdir()
        (root / "tools").mkdir()
        (root / DESIGN).mkdir(parents=True)
        (root / "src" / "codec.c").write_text("int mizu_codec_write(void);\nint mizu_arrow_open(void);\n")
        (root / "AGENTS.md").write_text(notes)
        (root / DESIGN / "codec.md").write_text("See `mizu_codec_write()`.\n")
        (root / "tools" / "agents_md_allow.txt").write_text(allow)
        subprocess.run(["git", "init", "-q", str(root)], check=True)
        subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
        return root

    def test_resolving_notes_pass(self):
        root = self.repo(f"`src/codec.c` has `mizu_codec_write()`; `codec.c` and `{DESIGN}/` too.\n")
        self.assertEqual(problems(root), [])

    def test_dead_path_fails(self):
        root = self.repo("See `src/gone.c`.\n")
        self.assertEqual(problems(root), ["AGENTS.md: path not found: src/gone.c"])

    def test_dead_identifier_fails(self):
        root = self.repo("Call `mizu_pool_status()` or bare `mizu_pool_gone`.\n")
        self.assertEqual(
            problems(root),
            ["AGENTS.md: identifier not found: mizu_pool_status", "AGENTS.md: identifier not found: mizu_pool_gone"],
        )

    def test_dead_identifier_in_design_note_fails(self):
        root = self.repo("ok\n")
        (root / DESIGN / "codec.md").write_text("See `mizu_codec_gone()`.\n")
        self.assertEqual(problems(root), [f"{DESIGN}/codec.md: identifier not found: mizu_codec_gone"])

    def test_allowlist_covers_outside_names(self):
        root = self.repo("pymizu's `recv_batch_async` and `ghcr.io/r-hub/x`.\n", "recv_batch_async  # pymizu\nghcr.io/r-hub/x\n")
        self.assertEqual(problems(root), [])

    def test_prefix_and_suffix_shorthand_resolve(self):
        root = self.repo("The `mizu_codec_` family; `mizu_arrow_open` / `_arrow_open`.\n")
        self.assertEqual(problems(root), [])

    def test_fenced_blocks_and_sibling_paths_are_skipped(self):
        root = self.repo("```sh\nrun `no_such_thing_here`\n```\nSee `../libmizu/DESIGN.md`.\n")
        self.assertEqual(problems(root), [])

    def test_own_test_and_allowlist_are_not_evidence(self):
        root = self.repo("Call `mizu_only_in_test()`.\n")
        (root / "tools" / "test_check_agents_md.py").write_text("mizu_only_in_test\n")
        subprocess.run(["git", "-C", str(root), "add", "-A"], check=True)
        self.assertEqual(problems(root), ["AGENTS.md: identifier not found: mizu_only_in_test"])

    def test_tree_walk_without_git(self):
        root = self.repo("See `src/codec.c` and `src/gone.c`.\n")
        subprocess.run(["rm", "-rf", str(root / ".git")], check=True)
        self.assertEqual(problems(root), ["AGENTS.md: path not found: src/gone.c"])

    def test_budget_and_line_limit(self):
        root = self.repo("x" * 50 + "\n")
        found = problems(root, budget=10, line_max=40)
        self.assertEqual(found, ["AGENTS.md: 51 bytes, budget 10", "AGENTS.md:1: line of 50 chars, limit 40"])


if __name__ == "__main__":
    unittest.main()
