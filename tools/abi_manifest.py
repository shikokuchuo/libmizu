#!/usr/bin/env python3
"""Generate and check libmizu's human-readable wire ABI manifest."""

import argparse
import difflib
import json
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

ENTRY_KINDS = {"struct", "field", "constant", "enum", "geometry", "string"}
CLASSIFICATION = "additive/backward-compatible"


class ManifestError(ValueError):
    pass


@dataclass
class Manifest:
    release: str
    abi: int
    entries: dict[str, int | str]


@dataclass(frozen=True)
class CompatibilityRecord:
    owner: str
    rationale: str
    keys: tuple[str, ...]


def _number(text, where):
    try:
        return int(text, 0)
    except ValueError as exc:
        raise ManifestError(f"{where}: expected an integer, got {text!r}") from exc


def load_manifest(path):
    path = Path(path)
    release = None
    abi = None
    entries = {}
    for line_number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.strip()
        where = f"{path}:{line_number}"
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 2)
        if parts[0] == "release":
            if len(parts) != 2 or release is not None:
                raise ManifestError(f"{where}: invalid or duplicate release metadata")
            release = parts[1]
            continue
        if parts[0] == "abi":
            if len(parts) != 2 or abi is not None:
                raise ManifestError(f"{where}: invalid or duplicate ABI metadata")
            abi = _number(parts[1], where)
            continue
        if len(parts) != 3 or parts[0] not in ENTRY_KINDS:
            raise ManifestError(f"{where}: expected '<kind> <key> <value>'")
        kind, name, text = parts
        key = f"{kind}:{name}"
        if not name or key in entries:
            raise ManifestError(f"{where}: empty or duplicate entry {key!r}")
        if kind == "string":
            try:
                value = json.loads(text)
            except json.JSONDecodeError as exc:
                raise ManifestError(f"{where}: invalid JSON string") from exc
            if not isinstance(value, str):
                raise ManifestError(f"{where}: string entry needs a JSON string")
        else:
            value = _number(text, where)
        entries[key] = value
    if release is None or abi is None:
        raise ManifestError(f"{path}: release and abi metadata are required")
    return Manifest(release, abi, entries)


def load_records(path, baseline_abi):
    if path is None:
        return []
    path = Path(path)
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or set(data) != {"baseline_abi", "records"}:
        raise ManifestError(f"{path}: expected baseline_abi and records only")
    if data["baseline_abi"] != baseline_abi or not isinstance(data["records"], list):
        raise ManifestError(f"{path}: baseline_abi or records does not match the baseline")
    records = []
    covered = set()
    for index, item in enumerate(data["records"]):
        where = f"{path}: records[{index}]"
        if not isinstance(item, dict) or set(item) != {
            "owner",
            "rationale",
            "classification",
            "keys",
        }:
            raise ManifestError(f"{where}: invalid record fields")
        if item["classification"] != CLASSIFICATION:
            raise ManifestError(f"{where}: classification must be {CLASSIFICATION!r}")
        if not isinstance(item["owner"], str) or not item["owner"].strip():
            raise ManifestError(f"{where}: owner is required")
        if not isinstance(item["rationale"], str) or not item["rationale"].strip():
            raise ManifestError(f"{where}: rationale is required")
        if not isinstance(item["keys"], list) or not item["keys"]:
            raise ManifestError(f"{where}: an explicit nonempty key list is required")
        keys = []
        for key in item["keys"]:
            if (
                not isinstance(key, str)
                or key.split(":", 1)[0] not in ENTRY_KINDS
                or ":" not in key
                or not key.split(":", 1)[1]
                or any(char in key for char in "*?[]")
            ):
                raise ManifestError(f"{where}: invalid or wildcard key {key!r}")
            if key in covered:
                raise ManifestError(f"{where}: duplicate coverage for {key}")
            covered.add(key)
            keys.append(key)
        records.append(CompatibilityRecord(item["owner"], item["rationale"], tuple(keys)))
    return records


def _canonical(manifest):
    lines = [f"abi {manifest.abi}"]
    for key, value in sorted(manifest.entries.items()):
        rendered = json.dumps(value, ensure_ascii=False) if isinstance(value, str) else str(value)
        lines.append(f"{key} {rendered}")
    return lines


def semantic_diff(baseline, current):
    if baseline.abi == current.abi and baseline.entries == current.entries:
        return ""
    return "\n".join(
        difflib.unified_diff(
            _canonical(baseline),
            _canonical(current),
            fromfile=f"baseline {baseline.release} (ABI {baseline.abi})",
            tofile=f"current {current.release} (ABI {current.abi})",
            lineterm="",
        )
    )


def evaluate(baseline, current, records, require_release=None, require_no_records=False):
    errors = []
    if require_release is not None:
        if baseline.release != require_release:
            errors.append(
                f"baseline release {baseline.release!r} does not match required {require_release!r}"
            )
        if current.release != require_release:
            errors.append(
                f"current release {current.release!r} does not match required {require_release!r}"
            )
    if require_no_records and records:
        errors.append("historical same-ABI compatibility records must be cleared for release")

    diff = semantic_diff(baseline, current)
    if current.abi < baseline.abi:
        errors.append(f"ABI version downgrade {baseline.abi} -> {current.abi}")
    if baseline.abi != current.abi:
        return errors, diff, 0

    changed = sorted(
        key for key in baseline.entries.keys() & current.entries.keys()
        if baseline.entries[key] != current.entries[key]
    )
    removed = sorted(baseline.entries.keys() - current.entries.keys())
    added = sorted(current.entries.keys() - baseline.entries.keys())
    for key in changed:
        errors.append(
            f"changed existing entry {key}: {baseline.entries[key]!r} -> {current.entries[key]!r}"
        )
    for key in removed:
        errors.append(f"removed existing entry {key}: {baseline.entries[key]!r}")

    recorded = {key for record in records for key in record.keys}
    for key in added:
        if key not in recorded:
            errors.append(f"unrecorded same-ABI addition {key}: {current.entries[key]!r}")
    for key in sorted(recorded - set(added)):
        errors.append(f"compatibility record {key} is not an exact current addition")
    return errors, diff, len(added)


def check_command(args):
    baseline = load_manifest(args.baseline)
    current = load_manifest(args.current)
    try:
        records = load_records(args.records, baseline.abi)
    except (ManifestError, OSError, json.JSONDecodeError):
        diff = semantic_diff(baseline, current)
        if diff:
            print(diff, file=sys.stderr)
        raise
    errors, diff, additions = evaluate(
        baseline,
        current,
        records,
        require_release=args.require_release,
        require_no_records=args.require_no_records,
    )
    stream = sys.stderr if errors else sys.stdout
    if diff:
        print(diff, file=stream)
    if errors:
        for error in errors:
            print(f"error: {error}", file=sys.stderr)
        return 1
    if baseline.abi != current.abi:
        print(f"ABI manifest: accepted ABI {baseline.abi} -> {current.abi}")
    elif additions:
        print(f"ABI manifest: accepted {additions} recorded additive entr{'y' if additions == 1 else 'ies'}")
    else:
        print(f"ABI manifest: ok (ABI {current.abi})")
    return 0


def generate_command(args):
    result = subprocess.run([args.probe], check=False, capture_output=True)
    if result.returncode:
        sys.stderr.buffer.write(result.stderr)
        return result.returncode
    Path(args.output).write_bytes(result.stdout)
    print(f"wrote {args.output}")
    return 0


def parser():
    root = argparse.ArgumentParser(description=__doc__)
    commands = root.add_subparsers(dest="command", required=True)
    check = commands.add_parser("check", help="compare current semantics with a baseline")
    check.add_argument("--baseline", required=True)
    check.add_argument("--current", required=True)
    check.add_argument("--records")
    check.add_argument("--require-release")
    check.add_argument("--require-no-records", action="store_true")
    check.set_defaults(run=check_command)
    generate = commands.add_parser("generate", help="explicitly write a probe's manifest")
    generate.add_argument("--probe", required=True)
    generate.add_argument("--output", required=True)
    generate.set_defaults(run=generate_command)
    return root


def main(argv=None):
    args = parser().parse_args(argv)
    try:
        return args.run(args)
    except (ManifestError, OSError, json.JSONDecodeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
