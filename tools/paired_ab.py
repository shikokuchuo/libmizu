#!/usr/bin/env python3
"""Alternate two benchmark commands and retain every paired measurement.

Each command must print one measurement on its last non-empty stdout line:
either a number (seconds) or a JSON object with a numeric ``value`` and
optional ``row``, ``unit`` and ``metadata`` fields. Disable best-of and
summary-only modes in the benchmark command: this driver needs one raw
measurement per invocation, not another aggregate.

Example (from any repository, using the sibling libmizu checkout):

  python3 ../libmizu/tools/paired_ab.py \
    --baseline 'python3 bench_row.py --variant=baseline' \
    --candidate 'python3 bench_row.py --variant=candidate' \
    --pairs 30 --warmup 3 --label channel-inline \
    --output bench/raw/channel-inline.json

Commands run through the shell so environment assignments and quoted R
expressions work. Use only trusted commands. No timing threshold is applied;
the JSON record is the evidence for a separately reviewed decision. Absolute
paths in recorded commands become placeholders and the recorded working
directory is "."; the commands themselves run as supplied.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import math
import platform
import re
import statistics
import subprocess
import sys
from pathlib import Path
from typing import Any


def _quantile(values: list[float], probability: float) -> float:
    ordered = sorted(values)
    if len(ordered) == 1:
        return ordered[0]
    position = (len(ordered) - 1) * probability
    lower = math.floor(position)
    upper = math.ceil(position)
    weight = position - lower
    return ordered[lower] * (1 - weight) + ordered[upper] * weight


def _spread(values: list[float]) -> dict[str, float]:
    center = statistics.median(values)
    return {
        "median": center,
        "iqr": _quantile(values, 0.75) - _quantile(values, 0.25),
        "mad": statistics.median(abs(value - center) for value in values),
    }


def summarize(samples: list[dict[str, Any]]) -> list[dict[str, Any]]:
    groups: dict[tuple[str, str], list[dict[str, Any]]] = {}
    for sample in samples:
        groups.setdefault((sample["row"], sample["unit"]), []).append(sample)

    reports = []
    for (row, unit), rows in groups.items():
        pairs: list[tuple[float, float]] = []
        for pair in sorted({sample["pair"] for sample in rows}):
            arms = {
                sample["arm"]: sample["value"]
                for sample in rows
                if sample["pair"] == pair
            }
            if set(arms) == {"baseline", "candidate"}:
                pairs.append((arms["baseline"], arms["candidate"]))
        if not pairs:
            raise ValueError(f"row {row!r} has no complete baseline/candidate pair")
        baseline = [pair[0] for pair in pairs]
        candidate = [pair[1] for pair in pairs]
        differences = [new - old for old, new in pairs]
        ratios = [new / old for old, new in pairs if old > 0]
        reports.append(
            {
                "row": row,
                "unit": unit,
                "pairs": len(pairs),
                "baseline": _spread(baseline),
                "candidate": _spread(candidate),
                "paired_difference": _spread(differences),
                "paired_ratio": _spread(ratios) if ratios else None,
            }
        )
    return reports


def _measure(command: str, timeout: float | None) -> dict[str, Any]:
    proc = subprocess.run(
        command,
        shell=True,
        text=True,
        capture_output=True,
        timeout=timeout,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"command exited {proc.returncode}: {command}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    lines = [line for line in proc.stdout.splitlines() if line.strip()]
    if not lines:
        raise RuntimeError(f"command printed no measurement: {command}")
    last = lines[-1]
    try:
        parsed = json.loads(last)
    except json.JSONDecodeError:
        parsed = last
    if isinstance(parsed, dict):
        result = dict(parsed)
    else:
        try:
            result = {"value": float(parsed)}
        except (TypeError, ValueError) as exc:
            raise RuntimeError(
                f"last stdout line is not a number or JSON object: {last!r}"
            ) from exc
    if isinstance(result.get("value"), bool) or not isinstance(
        result.get("value"), (int, float)
    ):
        raise RuntimeError("measurement 'value' must be a finite number")
    result["value"] = float(result["value"])
    if not math.isfinite(result["value"]):
        raise RuntimeError("measurement 'value' must be a finite number")
    result.setdefault("row", "value")
    result.setdefault("unit", "s")
    return result


_QUOTED_COMMAND_PATH = re.compile(
    r"(?P<quote>[\"'])(?P<path>(?:[A-Za-z]:[\\/]|\\\\|/(?!/)).*?)(?P=quote)"
)
_COMMAND_PATH = re.compile(
    r"(?P<prefix>^|[\s=\"'(:])"
    r"(?P<path>(?:[A-Za-z]:[\\/]|\\\\|/(?!/))(?:\\.|[^\s\"';|&<>])+)"
)


def _redact_command_paths(commands: dict[str, str]) -> dict[str, str]:
    paths: dict[str, str] = {}

    def placeholder(path: str) -> str:
        return paths.setdefault(path, f"<path-{len(paths) + 1}>")

    def replace(match: re.Match[str]) -> str:
        return match.group("prefix") + placeholder(match.group("path"))

    def replace_quoted(match: re.Match[str]) -> str:
        quote = match.group("quote")
        return quote + placeholder(match.group("path")) + quote

    def redact(command: str) -> str:
        command = _QUOTED_COMMAND_PATH.sub(replace_quoted, command)
        return _COMMAND_PATH.sub(replace, command)

    return {arm: redact(command) for arm, command in commands.items()}


def run(args: argparse.Namespace) -> dict[str, Any]:
    commands = {"baseline": args.baseline, "candidate": args.candidate}
    for _ in range(args.warmup):
        for arm in ("baseline", "candidate"):
            _measure(commands[arm], args.timeout)

    samples = []
    for pair in range(args.pairs):
        order = ("baseline", "candidate") if pair % 2 == 0 else (
            "candidate",
            "baseline",
        )
        for arm in order:
            measured = _measure(commands[arm], args.timeout)
            samples.append(
                {
                    **measured,
                    "pair": pair,
                    "order": "".join("A" if item == "baseline" else "B" for item in order),
                    "arm": arm,
                }
            )
    return {
        "schema": 1,
        "label": args.label,
        "created_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
        "commands": _redact_command_paths(commands),
        "warmups_per_arm": args.warmup,
        "environment": {
            "platform": platform.platform(),
            "python": platform.python_version(),
            "cwd": ".",
        },
        "samples": samples,
        "summary": summarize(samples),
    }


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", required=True, help="baseline shell command")
    parser.add_argument("--candidate", required=True, help="candidate shell command")
    parser.add_argument("--pairs", type=int, default=20, help="complete pairs (default: 20)")
    parser.add_argument("--warmup", type=int, default=2, help="warmups per arm (default: 2)")
    parser.add_argument("--timeout", type=float, default=None, help="seconds per invocation")
    parser.add_argument("--label", default="paired-ab", help="label stored in the record")
    parser.add_argument("--output", required=True, type=Path, help="raw JSON output path")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = _parser().parse_args(argv)
    if args.pairs < 1 or args.warmup < 0:
        raise SystemExit("--pairs must be positive and --warmup non-negative")
    record = run(args)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    temporary = args.output.with_suffix(args.output.suffix + ".tmp")
    temporary.write_text(json.dumps(record, indent=2, sort_keys=True) + "\n")
    temporary.replace(args.output)
    for report in record["summary"]:
        ratio = report["paired_ratio"]
        ratio_text = "n/a" if ratio is None else f"{ratio['median']:.6g}"
        print(
            f"{report['row']}: n={report['pairs']} "
            f"baseline={report['baseline']['median']:.6g} "
            f"candidate={report['candidate']['median']:.6g} {report['unit']} "
            f"diff={report['paired_difference']['median']:.6g} "
            f"ratio={ratio_text} "
            f"IQR=({report['baseline']['iqr']:.6g}, "
            f"{report['candidate']['iqr']:.6g})"
        )
    print(f"raw samples: {args.output}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (RuntimeError, ValueError, subprocess.TimeoutExpired) as exc:
        print(f"paired_ab: {exc}", file=sys.stderr)
        sys.exit(2)
