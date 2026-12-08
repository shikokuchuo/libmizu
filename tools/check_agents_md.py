#!/usr/bin/env python3
"""Check the agent notes against the tree.

Every backticked path and identifier in AGENTS.md and the design notes must
still exist in a tracked file, AGENTS.md must stay within its size budget,
and no line may grow past the line limit. Names that live outside this
repository go in tools/agents_md_allow.txt, one per line.

libmizu, mizu and pymizu carry this file byte-identical; its test is
libmizu's tools/test_check_agents_md.py, so change it there first.
"""

import re
import subprocess
import sys
from pathlib import Path

NOTES = ("AGENTS.md", "dev/design")
ALLOW = "tools/agents_md_allow.txt"
# never evidence that a name exists: the allowlist and this checker's own test
NOT_CORPUS = (ALLOW, "tools/test_check_agents_md.py")
BUDGET = 16 * 1024
LINE_MAX = 500

FENCE = re.compile(r"^```.*?^```", re.M | re.S)
SPAN = re.compile(r"`([^`\n]+)`")
IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
PATHLIKE = re.compile(r"[\w.\-/]+")
EXT = re.compile(
    r"\.(c|h|R|Rmd|py|pyi|sh|bat|md|qmd|txt|yml|yaml|json|toml|cff|in|manifest)$"
)


def tracked(root):
    """Tracked files, or every non-hidden file when there is no git checkout."""
    try:
        out = subprocess.run(
            ["git", "-C", str(root), "ls-files", "-z"],
            capture_output=True,
            check=True,
        ).stdout.decode()
    except (OSError, subprocess.CalledProcessError):
        paths = (p.relative_to(root) for p in Path(root).rglob("*") if p.is_file())
        return [p.as_posix() for p in paths if not any(s.startswith(".") for s in p.parts)]
    return [f for f in out.split("\0") if f]


def note_files(files, notes=NOTES):
    out = []
    for n in notes:
        out += [f for f in files if f == n or (f.startswith(n + "/") and f.endswith(".md"))]
    return out


def is_path(span):
    if not PATHLIKE.fullmatch(span) or span.startswith(("../", "/", "~")):
        return False
    return "/" in span or bool(EXT.search(span))


def path_ok(span, files):
    p = span.rstrip("/")
    return any(f == p or f.endswith("/" + p) or f.startswith(p + "/") for f in files)


def ident_ok(name, tokens):
    if name in tokens:
        return True
    if name.endswith("_"):
        return any(t.startswith(name) for t in tokens)
    if name.startswith("_"):
        return any(t.endswith(name) for t in tokens)
    return False


def problems(root, notes=NOTES, budget=BUDGET, line_max=LINE_MAX):
    root = Path(root)
    files = tracked(root)
    docs = note_files(files, notes)
    allow_file = root / ALLOW
    allow = set()
    if allow_file.exists():
        allow = {
            line.split("#")[0].strip() for line in allow_file.read_text().splitlines()
        } - {""}
    tokens = set()
    for f in files:
        if f.endswith(".md") or f in NOT_CORPUS or not (root / f).is_file():
            continue
        try:
            tokens.update(IDENT.findall((root / f).read_text(errors="ignore")))
        except OSError:
            pass
    out = []
    if not docs:
        out.append("no notes found")
    for doc in docs:
        text = (root / doc).read_text()
        if doc == "AGENTS.md" and len(text.encode()) > budget:
            out.append(f"{doc}: {len(text.encode())} bytes, budget {budget}")
        for n, line in enumerate(text.splitlines(), 1):
            if len(line) > line_max:
                out.append(f"{doc}:{n}: line of {len(line)} chars, limit {line_max}")
        spans, names = set(), set()
        for span in SPAN.findall(FENCE.sub("", text)):
            span = span.strip()
            if span in spans or span in allow:
                continue
            spans.add(span)
            if is_path(span):
                if not path_ok(span, files):
                    out.append(f"{doc}: path not found: {span}")
                continue
            for name in IDENT.findall(span):
                if "_" not in name or len(name) < 6 or name in allow or name in names:
                    continue
                names.add(name)
                if not ident_ok(name, tokens):
                    out.append(f"{doc}: identifier not found: {name}")
    return out


def main():
    root = Path(__file__).resolve().parent.parent
    found = problems(root)
    for p in found:
        print(p)
    if found:
        print(f"{len(found)} problem(s). Fix the note, or add an outside name to {ALLOW}.")
        return 1
    print("agent notes: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
