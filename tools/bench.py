#!/usr/bin/env python3
"""Managed benchmark comparison and durable records.

One driver for mizu, pymizu and libmizu. Run it from the repository being
measured:

  python3 ../libmizu/tools/bench.py <command>     # mizu, pymizu
  python3 tools/bench.py <command>                # libmizu

Commands:

  list      print the working tree's row registry as JSONL
  ab        compare the working tree with a Git ref on paired measurements
            from two fresh builds; exit 0 passed, 1 regressed, 3 inconclusive
            at 40 pairs, 2 on any build, harness, protocol or driver error
  record    re-measure the `minor` and `latest` release slots of one platform
            record file and regenerate its table in notes.md
  render    regenerate every generated table in notes.md from the records
  lint      validate the record files and the generated tables

`ab` is the only source of a regression verdict. Its interval has at least
99% coverage for each row on its own; nothing here is a family-wise claim
across the rows of a run. Stored record cells are measurements, not verdicts.

Every runner call goes through the repository's `tools/bench-arm.sh`
(`list`, `build <source-dir> <arm-dir>`, `run <arm-dir> <runner-arguments>`).
Progress and diagnostics go to stderr; each command's result goes to stdout.
`list`, `ab` and `record` run on macOS and Linux only.
"""

from __future__ import annotations

import argparse
import contextlib
import datetime as dt
import hashlib
import json
import math
import os
import platform
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from pathlib import Path
from typing import Any

# The sampling and reduction rules. PROTOCOL names them: change any value in
# protocol_constants() and PROTOCOL must change with it (tools/test_bench.py
# pins the pairing).
PROTOCOL = 1
SAMPLES = 5  # measured samples per row and invocation
WARMUP_SAMPLES = 1  # discarded by the runner ahead of them
DISCARDED = 1  # invocations of each arm discarded per group
INVOCATIONS = 20  # ab pairs per stage; invocations per record slot
MAX_STAGES = 2  # ab looks: 20 pairs, then 40
RANKS = {20: (4, 17), 40: (12, 29)}  # order statistics bounding the median
COVERAGE = 0.99  # per row, two-sided
FLOOR_MS = 5.0  # shortest acceptable measured sample
SCHEDULE = "interleaved"  # record arms alternate, as ab pairs do
REDUCTION = "median-of-medians, mad, min"

DEFAULT_TAU = 0.05
DEFAULT_TIMEOUT = 900.0
HEARTBEAT = 30.0
RESULT_SCHEMA = 1
RECORD_SCHEMA = 1
RETAINED_RESULTS = 20
CAPTURE_LIMIT = 20000

ADAPTER = "tools/bench-arm.sh"
BENCH_DIRS = ("dev/bench", "benchmarks", "bench")
ANCHOR = "<!-- bench:records -->"
EXIT = {"passed": 0, "regressed": 1, "error": 2, "inconclusive": 3}

QOS_BACKGROUND = 0x09
QOS_MAINTENANCE = 0x05
PRIO_DARWIN_PROCESS = 4


def protocol_constants() -> dict[str, Any]:
    return {
        "samples": SAMPLES,
        "warmup_samples": WARMUP_SAMPLES,
        "discarded": DISCARDED,
        "invocations": INVOCATIONS,
        "max_stages": MAX_STAGES,
        "ranks": {str(n): list(r) for n, r in sorted(RANKS.items())},
        "coverage": COVERAGE,
        "floor_ms": FLOOR_MS,
        "schedule": SCHEDULE,
        "reduction": REDUCTION,
    }


class HarnessError(Exception):
    """A build, harness or protocol failure: exit 2, never a verdict."""

    def __init__(
        self,
        stage: str,
        message: str,
        *,
        arm: str | None = None,
        row: str | None = None,
        stdout: str | None = None,
        stderr: str | None = None,
    ) -> None:
        super().__init__(message)
        self.stage = stage
        self.message = message
        self.arm = arm
        self.row = row
        self.stdout = stdout
        self.stderr = stderr

    def as_dict(self) -> dict[str, Any]:
        out: dict[str, Any] = {"stage": self.stage, "message": self.message}
        for key in ("arm", "row", "stdout", "stderr"):
            value = getattr(self, key)
            if value is not None:
                out[key] = value
        return out


class Interrupted(BaseException):
    def __init__(self, signum: int) -> None:
        super().__init__(signum)
        self.signum = signum


_last_progress = time.monotonic()


def progress(message: str) -> None:
    global _last_progress
    _last_progress = time.monotonic()
    print(f"bench: {message}", file=sys.stderr, flush=True)


def _tail(text: str) -> str:
    if len(text) <= CAPTURE_LIMIT:
        return text
    return "[truncated]\n" + text[-CAPTURE_LIMIT:]


# --- repository ------------------------------------------------------------


class Repo:
    def __init__(self, root: Path) -> None:
        self.root = root
        self.name = root.name
        for rel in BENCH_DIRS:
            if (root / rel / "notes.md").is_file():
                self.bench_dir = root / rel
                break
        else:
            raise HarnessError(
                "repository",
                f"{root} has no notes.md under any of: " + ", ".join(BENCH_DIRS),
            )
        self.records_dir = self.bench_dir / "records"
        self.notes = self.bench_dir / "notes.md"
        self.adapter = root / ADAPTER

    def git(self, *args: str, check: bool = True) -> str:
        proc = subprocess.run(
            ["git", "-C", str(self.root), *args],
            capture_output=True,
            text=True,
            check=False,
        )
        if check and proc.returncode != 0:
            raise HarnessError(
                "git",
                f"git {' '.join(args)} exited {proc.returncode}",
                stderr=proc.stderr,
            )
        return proc.stdout.strip() if proc.returncode == 0 else ""

    def commit(self, ref: str) -> str:
        """The commit `ref` names, or "" when it names none."""
        return self.git(
            "rev-parse", "--verify", "--quiet", f"{ref}^{{commit}}", check=False
        )

    def clean(self) -> bool:
        return self.git("status", "--porcelain") == ""


def find_root(start: Path) -> Path:
    """The nearest directory at or above `start` holding a bench notes file.
    No Git: render and lint must answer the same in any checkout."""
    for directory in (start, *start.parents):
        if any((directory / rel / "notes.md").is_file() for rel in BENCH_DIRS):
            return directory
    raise HarnessError(
        "repository", f"no bench notes.md at or above {start}"
    )


def managed_repo(cwd: Path) -> Repo:
    proc = subprocess.run(
        ["git", "-C", str(cwd), "rev-parse", "--show-toplevel"],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise HarnessError("repository", f"{cwd} is not in a Git repository")
    repo = Repo(Path(proc.stdout.strip()).resolve())
    if not repo.adapter.is_file():
        raise HarnessError("repository", f"{repo.adapter} is missing")
    return repo


# --- driver provenance -----------------------------------------------------


def driver_digest() -> str:
    return hashlib.sha256(Path(__file__).resolve().read_bytes()).hexdigest()


def driver_identity() -> dict[str, str]:
    """The driver's HEAD and exact bytes. An external checkout may be on a
    branch or dirty: the digest records what ran."""
    here = Path(__file__).resolve().parent
    proc = subprocess.run(
        ["git", "-C", str(here), "rev-parse", "--verify", "HEAD^{commit}"],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise HarnessError(
            "driver", f"{here} is not in a Git checkout: no driver commit"
        )
    return {"commit": proc.stdout.strip(), "source_sha256": driver_digest()}


# --- exact interval and verdict --------------------------------------------


def coverage(n: int, lo_rank: int, hi_rank: int) -> float:
    """P(X_(lo) <= median <= X_(hi)) for n continuous iid values."""
    return sum(math.comb(n, k) for k in range(lo_rank, hi_rank)) / 2**n


def one_sided_error(n: int, lo_rank: int) -> float:
    return sum(math.comb(n, k) for k in range(lo_rank)) / 2**n


def check_ranks() -> dict[str, float]:
    """Test the ranks against the exact binomial. The one-sided errors of the
    two looks sum to under half of 1 - COVERAGE, which bounds a wrong verdict
    at either look however the looks depend on each other."""
    out = {}
    one_sided = 0.0
    for n, (lo, hi) in sorted(RANKS.items()):
        if lo + hi != n + 1:
            raise HarnessError("internal", f"asymmetric ranks for {n} pairs")
        cover = coverage(n, lo, hi)
        if cover < COVERAGE:
            raise HarnessError(
                "internal", f"{n}-pair ranks cover {cover:.5f} < {COVERAGE}"
            )
        out[str(n)] = cover
        one_sided += one_sided_error(n, lo)
    if one_sided >= (1 - COVERAGE) / 2:
        raise HarnessError(
            "internal", f"one-sided errors sum to {one_sided:.5f}"
        )
    return out


def threshold(tau: float, better: str) -> float:
    return math.log1p(tau) if better == "lower" else -math.log1p(-tau)


def worse_log_ratio(base: float, candidate: float, better: str) -> float:
    """Positive means the candidate is worse, in either direction."""
    if better == "lower":
        return math.log(candidate / base)
    return math.log(base / candidate)


def interval(values: list[float]) -> tuple[float, float]:
    lo_rank, hi_rank = RANKS[len(values)]
    ordered = sorted(values)
    return ordered[lo_rank - 1], ordered[hi_rank - 1]


def verdict(lo: float, hi: float, limit: float) -> str:
    """Strict on both sides: an interval touching the limit is inconclusive."""
    if lo > limit:
        return "regressed"
    if hi < limit:
        return "passed"
    return "inconclusive"


def judge(
    base: list[float], candidate: list[float], better: str, tau: float
) -> dict[str, Any]:
    logs = [worse_log_ratio(b, c, better) for b, c in zip(base, candidate)]
    lo, hi = interval(logs)
    limit = threshold(tau, better)
    return {
        "pairs": len(logs),
        "verdict": verdict(lo, hi, limit),
        "base_median": statistics.median(base),
        "candidate_median": statistics.median(candidate),
        "worse_ratio": math.exp(statistics.median(logs)),
        "interval": [math.exp(lo), math.exp(hi)],
        "threshold_ratio": math.exp(limit),
        "log": {
            "median": statistics.median(logs),
            "lo": lo,
            "hi": hi,
            "threshold": limit,
        },
        "slower_pairs": sum(1 for value in logs if value > 0),
        "paired_log_ratios": logs,
    }


def aggregate_status(verdicts: list[str]) -> str:
    """Exit precedence 1, then 3, then 0 (2 is raised, never aggregated)."""
    if "regressed" in verdicts:
        return "regressed"
    if "inconclusive" in verdicts:
        return "inconclusive"
    return "passed"


# --- row registry and runner output ----------------------------------------

_ID = re.compile(r"^[A-Za-z0-9_-]+(\.[A-Za-z0-9_-]+)*$")
_REGISTRY_KEYS = {"id", "group", "unit", "better", "tags", "doc"}


def _is_number(value: Any) -> bool:
    return (
        isinstance(value, (int, float))
        and not isinstance(value, bool)
        and math.isfinite(value)
    )


def _json_lines(text: str, stage: str, **where: Any) -> list[dict[str, Any]]:
    objects = []
    for number, line in enumerate(text.splitlines(), 1):
        if not line.strip():
            continue
        try:
            obj = json.loads(line)
        except json.JSONDecodeError as exc:
            raise HarnessError(
                stage, f"stdout line {number} is not JSON: {exc}", **where
            ) from None
        if not isinstance(obj, dict):
            raise HarnessError(
                stage, f"stdout line {number} is not a JSON object", **where
            )
        objects.append(obj)
    return objects


def _check_tags(tags: Any) -> bool:
    return (
        isinstance(tags, list)
        and all(isinstance(tag, str) and tag for tag in tags)
        and len(set(tags)) == len(tags)
    )


def parse_registry(text: str) -> list[dict[str, Any]]:
    rows = _json_lines(text, "list")
    if not rows:
        raise HarnessError("list", "the registry is empty")
    seen = set()
    for row in rows:
        if set(row) != _REGISTRY_KEYS:
            raise HarnessError(
                "list",
                f"registry row has keys {sorted(row)}, "
                f"expected {sorted(_REGISTRY_KEYS)}",
            )
        ident = row["id"]
        if not isinstance(ident, str) or not _ID.match(ident):
            raise HarnessError("list", f"invalid row id {ident!r}")
        if ident in seen:
            raise HarnessError("list", "duplicate row id", row=ident)
        seen.add(ident)
        for key in ("group", "unit", "doc"):
            if not isinstance(row[key], str) or not row[key]:
                raise HarnessError("list", f"invalid {key}", row=ident)
        if not _ID.match(row["group"]):
            raise HarnessError("list", "invalid group", row=ident)
        if row["better"] not in ("lower", "higher"):
            raise HarnessError("list", "invalid better", row=ident)
        if not _check_tags(row["tags"]):
            raise HarnessError("list", "invalid tags", row=ident)
    return rows


def parse_measurement(
    text: str, group: str, rows: list[dict[str, Any]], arm: str
) -> dict[str, Any]:
    """One `--group <name> --json` stdout. Returns {"rows": {id: value}} or
    {"unavailable": reason} when the adapter could not build the group."""
    where = {"arm": arm, "stdout": _tail(text)}
    objects = _json_lines(text, "measure", **where)
    if len(objects) == 1 and "unavailable" in objects[0]:
        obj = objects[0]
        if (
            set(obj) != {"group", "unavailable"}
            or obj["group"] != group
            or not isinstance(obj["unavailable"], str)
            or not obj["unavailable"]
        ):
            raise HarnessError("measure", "malformed unavailable", **where)
        return {"unavailable": obj["unavailable"]}
    expected = [row["id"] for row in rows]
    units = {row["id"]: row["unit"] for row in rows}
    parsed: dict[str, Any] = {}
    for obj in objects:
        ident = obj.get("row")
        if not isinstance(ident, str) or ident not in units:
            raise HarnessError(
                "measure", f"unknown row {ident!r} in group {group}", **where
            )
        if ident in parsed:
            raise HarnessError("measure", "duplicate row", row=ident, **where)
        if obj.get("unit") != units[ident]:
            raise HarnessError(
                "measure",
                f"unit {obj.get('unit')!r}, registry has {units[ident]!r}",
                row=ident,
                **where,
            )
        has_samples = "samples" in obj
        has_na = "na" in obj
        if has_samples == has_na:
            raise HarnessError(
                "measure",
                "a row carries exactly one of samples and na",
                row=ident,
                **where,
            )
        if has_na:
            if set(obj) != {"row", "unit", "na"}:
                raise HarnessError(
                    "measure", "extra field on an na row", row=ident, **where
                )
            if not isinstance(obj["na"], str) or not obj["na"].strip():
                raise HarnessError(
                    "measure", "empty na reason", row=ident, **where
                )
            parsed[ident] = {"na": " ".join(obj["na"].split())[:300]}
            continue
        if set(obj) != {"row", "unit", "samples", "min_ms"}:
            raise HarnessError(
                "measure",
                "a measured row carries row, unit, samples and min_ms",
                row=ident,
                **where,
            )
        samples = obj["samples"]
        if not isinstance(samples, list) or len(samples) != SAMPLES:
            raise HarnessError(
                "measure", f"expected {SAMPLES} samples", row=ident, **where
            )
        if not all(_is_number(v) and v > 0 for v in samples) or not (
            _is_number(obj["min_ms"]) and obj["min_ms"] > 0
        ):
            raise HarnessError(
                "measure",
                "non-finite or non-positive value",
                row=ident,
                **where,
            )
        parsed[ident] = {
            "samples": [float(v) for v in samples],
            "min_ms": float(obj["min_ms"]),
            "median": statistics.median(float(v) for v in samples),
        }
    missing = [ident for ident in expected if ident not in parsed]
    if missing:
        raise HarnessError("measure", "missing row", row=missing[0], **where)
    if list(parsed) != expected:
        raise HarnessError(
            "measure", f"group {group} rows are out of registry order", **where
        )
    return {"rows": parsed}


def under_floor(value: dict[str, Any]) -> bool:
    return "min_ms" in value and value["min_ms"] < FLOOR_MS


# --- cache, lock, processes ------------------------------------------------


def cache_root() -> Path:
    override = os.environ.get("MIZU_BENCH_CACHE")
    if override:
        return Path(override).resolve()
    if sys.platform == "darwin":
        return Path.home() / "Library" / "Caches" / "mizu-bench"
    base = os.environ.get("XDG_CACHE_HOME") or str(Path.home() / ".cache")
    return Path(base) / "mizu-bench"


def marked_pids(prefix: str) -> list[int]:
    """The user's processes whose environment names a run directory starting
    with `prefix`. The mark is an identity a recycled pid cannot carry."""
    needle = f"MIZU_BENCH_RUN={prefix}"
    pids = []
    if sys.platform == "darwin":
        proc = subprocess.run(
            ["ps", "-E", "-ww", "-x", "-o", "pid=,command="],
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
        )
        for line in proc.stdout.splitlines():
            fields = line.split(None, 1)
            if len(fields) == 2 and needle in fields[1] and fields[0].isdigit():
                pids.append(int(fields[0]))
    else:
        uid = os.getuid()
        for entry in Path("/proc").iterdir():
            if not entry.name.isdigit():
                continue
            try:
                if entry.stat().st_uid != uid:
                    continue
                environ = (entry / "environ").read_bytes()
            except OSError:
                continue
            if any(
                item.startswith(needle.encode())
                for item in environ.split(b"\0")
            ):
                pids.append(int(entry.name))
    return [pid for pid in pids if pid != os.getpid()]


def kill_marked(prefix: str) -> int:
    pids = marked_pids(prefix)
    for pid in pids:
        with contextlib.suppress(OSError):
            os.kill(pid, signal.SIGKILL)
    deadline = time.monotonic() + 5.0
    while pids and time.monotonic() < deadline:
        time.sleep(0.05)
        pids = [pid for pid in pids if _alive(pid)]
    return len(pids)


def _alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except OSError:
        return True
    return True


class Session:
    """One managed command: the host lock, the orphan sweep, a marked run
    directory, and every child process with its timeout and cleanup."""

    def __init__(self, repo: Repo, command: str, timeout: float) -> None:
        self.repo = repo
        self.command = command
        self.timeout = timeout
        self.cache = cache_root()
        self.runs = self.cache / "runs"
        self.results = self.cache / "results" / repo.name
        self.run_dir: Path | None = None
        self.lock_fd: int | None = None
        self.live: set[int] = set()
        self.counter = 0
        self.env: dict[str, str] = {}
        self._handlers: dict[int, Any] = {}

    def __enter__(self) -> Session:
        for signum in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            self._handlers[signum] = signal.signal(signum, self._on_signal)
        try:
            self.runs.mkdir(parents=True, exist_ok=True)
            self.results.mkdir(parents=True, exist_ok=True)
            self._lock()
            self._sweep()
            self._prune_results()
            self.run_dir = Path(tempfile.mkdtemp(prefix="run-", dir=self.runs))
            (self.run_dir / "io").mkdir()
            self.env = dict(os.environ)
            self.env["MIZU_BENCH_RUN"] = str(self.run_dir)
            self.env["MIZU_BENCH_CACHE"] = str(self.cache)
            self.env["MIZU_BENCH_PYTHON"] = os.path.abspath(sys.executable)
        except BaseException:
            self.__exit__(None, None, None)
            raise
        return self

    def __exit__(self, *exc: Any) -> None:
        for signum in self._handlers:
            signal.signal(signum, signal.SIG_IGN)
        for pgid in list(self.live):
            with contextlib.suppress(OSError):
                os.killpg(pgid, signal.SIGKILL)
        self.live.clear()
        if self.run_dir is not None:
            kill_marked(str(self.run_dir))
            shutil.rmtree(self.run_dir, ignore_errors=True)
            self.run_dir = None
        if self.lock_fd is not None:
            os.close(self.lock_fd)
            self.lock_fd = None
        for signum, handler in self._handlers.items():
            signal.signal(signum, handler)
        self._handlers = {}

    @staticmethod
    def _on_signal(signum: int, frame: Any) -> None:
        raise Interrupted(signum)

    def _lock(self) -> None:
        import fcntl

        path = self.cache / "host.lock"
        self.lock_fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
        try:
            fcntl.flock(self.lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            try:
                holder = json.loads(os.pread(self.lock_fd, 4096, 0) or b"{}")
            except ValueError:
                holder = {}
            progress(
                "waiting for the host lock held by pid "
                f"{holder.get('pid', '?')}: {holder.get('repository', '?')} "
                f"{holder.get('command', '?')}, "
                f"started {holder.get('started', '?')}"
            )
            fcntl.flock(self.lock_fd, fcntl.LOCK_EX)
        holder = {
            "pid": os.getpid(),
            "repository": self.repo.name,
            "command": self.command,
            "started": dt.datetime.now().astimezone().isoformat(
                timespec="seconds"
            ),
        }
        os.ftruncate(self.lock_fd, 0)
        os.pwrite(self.lock_fd, json.dumps(holder).encode() + b"\n", 0)

    def _sweep(self) -> None:
        """Under the lock no other driver has live children: every run
        directory is an orphan of an interrupted run, and so is every process
        marked with one."""
        orphans = [p for p in self.runs.iterdir() if p.is_dir()]
        left = kill_marked(str(self.runs) + os.sep)
        if left:
            raise HarnessError(
                "sweep", f"{left} marked process(es) survived SIGKILL"
            )
        for orphan in orphans:
            progress(f"removing interrupted run directory {orphan.name}")
            shutil.rmtree(orphan, ignore_errors=True)

    def _prune_results(self) -> None:
        files = sorted(
            (p for p in self.results.glob("*.json") if p.is_file()),
            key=lambda p: (p.stat().st_mtime, p.name),
        )
        for stale in files[: max(0, len(files) - (RETAINED_RESULTS - 1))]:
            with contextlib.suppress(OSError):
                stale.unlink()


    def child(
        self,
        argv: list[str],
        stage: str,
        arm: str | None = None,
        extra: dict[str, str] | None = None,
    ) -> tuple[str, str]:
        """Run one child in its own session, marked with the run directory.
        Its whole process group dies with it, on timeout or on exit."""
        assert self.run_dir is not None
        self.counter += 1
        out_path = self.run_dir / "io" / f"{self.counter}.out"
        err_path = self.run_dir / "io" / f"{self.counter}.err"
        where = stage if arm is None else f"{stage}, arm {arm}"
        with open(out_path, "wb") as out, open(err_path, "wb") as err:
            proc = subprocess.Popen(
                argv,
                cwd=self.repo.root,
                env={**self.env, **extra} if extra else self.env,
                stdin=subprocess.DEVNULL,
                stdout=out,
                stderr=err,
                start_new_session=True,
            )
        self.live.add(proc.pid)
        # A blocked waiter thread, not a polling loop: the driver stays off
        # the CPU while a measurement runs.
        reaper = threading.Thread(target=proc.wait, daemon=True)
        reaper.start()
        start = time.monotonic()
        timed_out = False
        try:
            while reaper.is_alive():
                now = time.monotonic()
                if now - start >= self.timeout:
                    timed_out = True
                    break
                reaper.join(
                    min(
                        self.timeout - (now - start),
                        max(0.05, HEARTBEAT - (now - _last_progress)),
                    )
                )
                if (
                    reaper.is_alive()
                    and time.monotonic() - _last_progress >= HEARTBEAT
                ):
                    progress(
                        f"still running {where} "
                        f"({time.monotonic() - start:.0f} s)"
                    )
        finally:
            with contextlib.suppress(OSError):
                os.killpg(proc.pid, signal.SIGKILL)
            reaper.join()
            self.live.discard(proc.pid)
        stdout = out_path.read_text(errors="replace")
        stderr = err_path.read_text(errors="replace")
        out_path.unlink()
        err_path.unlink()
        if timed_out:
            raise HarnessError(
                stage,
                f"timed out after {self.timeout:g} s: {' '.join(argv)}",
                arm=arm,
                stdout=_tail(stdout),
                stderr=_tail(stderr),
            )
        if proc.returncode != 0:
            raise HarnessError(
                stage,
                f"exited {proc.returncode}: {' '.join(argv)}",
                arm=arm,
                stdout=_tail(stdout),
                stderr=_tail(stderr),
            )
        return stdout, stderr

    def adapter(
        self,
        *args: str,
        stage: str,
        arm: str | None = None,
        extra: dict[str, str] | None = None,
    ) -> tuple[str, str]:
        return self.child([str(self.repo.adapter), *args], stage, arm, extra)

    # --- registry, sources, arms -------------------------------------------

    def registry(self) -> tuple[list[dict[str, Any]], str]:
        progress("reading the row registry")
        stdout, _ = self.adapter("list", stage="list")
        return parse_registry(stdout), stdout

    def source_from_ref(self, commit: str, arm: str) -> Path:
        assert self.run_dir is not None
        dest = self.run_dir / f"src-{arm}"
        dest.mkdir()
        tar = self.run_dir / f"src-{arm}.tar"
        self.child(
            [
                "git",
                "-C",
                str(self.repo.root),
                "archive",
                "--format=tar",
                "-o",
                str(tar),
                commit,
            ],
            "source",
            arm,
        )
        self.child(["tar", "-xf", str(tar), "-C", str(dest)], "source", arm)
        tar.unlink()
        return dest

    def source_from_tree(self, arm: str) -> tuple[Path, str]:
        """A clean copy of the tracked and untracked-but-not-ignored files at
        their working-tree contents, and a digest identifying exactly that."""
        assert self.run_dir is not None
        dest = self.run_dir / f"src-{arm}"
        dest.mkdir()
        listing = subprocess.run(
            [
                "git",
                "-C",
                str(self.repo.root),
                "ls-files",
                "-z",
                "--cached",
                "--others",
                "--exclude-standard",
            ],
            capture_output=True,
            check=False,
        )
        if listing.returncode != 0:
            raise HarnessError("source", "git ls-files failed", arm=arm)
        digest = hashlib.sha256()
        names = sorted(set(filter(None, listing.stdout.split(b"\0"))))
        for raw in names:
            rel = os.fsdecode(raw)
            src = self.repo.root / rel
            if not os.path.lexists(src) or src.is_dir() and not src.is_symlink():
                continue  # deleted in the working tree, or a submodule
            target = dest / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            digest.update(raw + b"\0")
            if src.is_symlink():
                link = os.readlink(src)
                os.symlink(link, target)
                digest.update(b"l" + os.fsencode(link) + b"\0")
            else:
                shutil.copy2(src, target)
                mode = b"x" if os.access(src, os.X_OK) else b"-"
                digest.update(mode + src.read_bytes() + b"\0")
        return dest, digest.hexdigest()

    def build(
        self, source: Path, arm: str, ref: str, ident: str
    ) -> tuple[Path, dict[str, Any]]:
        """Build one arm. A scratch source has no Git metadata, so the
        adapter is told what it is: the ref it was archived from ("" for
        the working tree) and the commit or tree digest that identifies it."""
        assert self.run_dir is not None
        arm_dir = self.run_dir / arm
        arm_dir.mkdir()
        progress(f"build arm {arm}: start")
        started = time.monotonic()
        self.adapter(
            "build",
            str(source),
            str(arm_dir),
            stage="build",
            arm=arm,
            extra={
                "MIZU_BENCH_SOURCE_REF": ref,
                "MIZU_BENCH_SOURCE_ID": ident,
            },
        )
        progress(f"build arm {arm}: done ({time.monotonic() - started:.0f} s)")
        try:
            toolchain = json.loads((arm_dir / "toolchain.json").read_text())
        except (OSError, ValueError) as exc:
            raise HarnessError(
                "build", f"no usable toolchain.json: {exc}", arm=arm
            ) from None
        problem = toolchain_problem(toolchain)
        if problem:
            raise HarnessError("build", f"toolchain.json: {problem}", arm=arm)
        return arm_dir, toolchain

    def selftest(self, arm_dir: Path, arm: str) -> list[dict[str, Any]]:
        """Every path a runner and its workers loaded must sit beneath the
        arm: one resolving an ambient installation is a harness error."""
        progress(f"selftest arm {arm}: start")
        stdout, _ = self.adapter(
            "run", str(arm_dir), "--selftest", stage="selftest", arm=arm
        )
        where = {"arm": arm, "stdout": _tail(stdout)}
        reports = _json_lines(stdout, "selftest", **where)
        if not reports:
            raise HarnessError("selftest", "no selftest report", **where)
        root = os.path.realpath(arm_dir) + os.sep
        for report in reports:
            paths = report.get("paths")
            if (
                not isinstance(paths, list)
                or not paths
                or not all(isinstance(p, str) and p for p in paths)
            ):
                raise HarnessError("selftest", "malformed paths", **where)
            for path in paths:
                if not (os.path.realpath(path) + os.sep).startswith(root):
                    raise HarnessError(
                        "selftest",
                        f"{path} is outside the arm {arm_dir}",
                        **where,
                    )
            if "arm" in report and report["arm"] != str(arm_dir):
                raise HarnessError(
                    "selftest",
                    f"arm identifier {report['arm']!r} is not {arm_dir}",
                    **where,
                )
        progress(f"selftest arm {arm}: done")
        return reports

    def invoke(
        self, arm_dir: Path, arm: str, group: str, rows: list[dict[str, Any]]
    ) -> dict[str, Any]:
        stdout, _ = self.adapter(
            "run",
            str(arm_dir),
            "--group",
            group,
            "--json",
            stage="measure",
            arm=arm,
        )
        return parse_measurement(stdout, group, rows, arm)


def toolchain_problem(toolchain: Any) -> str | None:
    if not isinstance(toolchain, dict):
        return "not an object"
    for key in ("language", "compiler", "flags"):
        if not isinstance(toolchain.get(key), str) or not toolchain[key]:
            return f"{key} is not a non-empty string"
    deps = toolchain.get("dependencies")
    if not isinstance(deps, dict) or not all(
        isinstance(k, str) and isinstance(v, str) for k, v in deps.items()
    ):
        return "dependencies is not an object of strings"
    return None


def record_toolchain(toolchain: dict[str, Any]) -> dict[str, Any]:
    return {
        key: toolchain[key]
        for key in ("language", "compiler", "flags", "dependencies")
    }


def same_toolchain(toolchains: dict[str, dict[str, Any]]) -> None:
    first_arm, *others = sorted(toolchains)
    for arm in others:
        if record_toolchain(toolchains[arm]) != record_toolchain(
            toolchains[first_arm]
        ):
            raise HarnessError(
                "build",
                f"arms {first_arm} and {arm} report different toolchains",
                arm=arm,
            )


# --- host ------------------------------------------------------------------


def read_host_state() -> dict[str, Any]:
    """macOS confinement reads. Neither sees the other state, so both are
    made. Linux has no equivalent."""
    if sys.platform != "darwin":
        return {}
    import ctypes

    lib = ctypes.CDLL("/usr/lib/libSystem.B.dylib")
    lib.qos_class_self.restype = ctypes.c_uint
    state: dict[str, Any] = {
        "darwin_background": os.getpriority(PRIO_DARWIN_PROCESS, 0) == 1,
        "qos_class": int(lib.qos_class_self()),
        "powermode": None,
    }
    with contextlib.suppress(OSError, subprocess.SubprocessError):
        pmset = subprocess.run(
            ["pmset", "-g"], capture_output=True, text=True, timeout=10
        )
        match = re.search(r"^\s*powermode\s+(\d+)", pmset.stdout, re.M)
        if match:
            state["powermode"] = int(match.group(1))
    return state


def confinement(state: dict[str, Any]) -> str | None:
    reasons = []
    if state.get("darwin_background"):
        reasons.append("darwin background priority")
    if state.get("qos_class") in (QOS_BACKGROUND, QOS_MAINTENANCE):
        reasons.append(f"QoS class {state['qos_class']:#04x}")
    return " and ".join(reasons) or None


def host_platform() -> dict[str, str]:
    if sys.platform == "darwin":
        cpu = subprocess.run(
            ["sysctl", "-n", "machdep.cpu.brand_string"],
            capture_output=True,
            text=True,
            check=False,
        ).stdout.strip()
        return {"cpu": cpu or platform.machine(), "os_family": "macos"}
    cpu = ""
    with contextlib.suppress(OSError):
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.lower().startswith(("model name", "hardware")):
                cpu = line.split(":", 1)[1].strip()
                break
    return {"cpu": cpu or platform.machine(), "os_family": "linux"}


def host_os() -> str:
    if sys.platform == "darwin":
        return f"macOS {platform.mac_ver()[0]}"
    name = "Linux"
    with contextlib.suppress(OSError):
        for line in Path("/etc/os-release").read_text().splitlines():
            if line.startswith("PRETTY_NAME="):
                name = line.split("=", 1)[1].strip().strip('"')
                break
    return f"{name}, kernel {platform.release()}"


# --- results ---------------------------------------------------------------


def write_new(path: Path, obj: dict[str, Any]) -> None:
    """Create `path` atomically; never replace an existing file."""
    fd, tmp = tempfile.mkstemp(prefix=path.name + ".", dir=path.parent)
    try:
        with os.fdopen(fd, "w") as handle:
            json.dump(obj, handle, indent=1)
            handle.write("\n")
        os.link(tmp, path)
    finally:
        os.unlink(tmp)


def replace_text(path: Path, text: str) -> None:
    fd, tmp = tempfile.mkstemp(prefix=path.name + ".", dir=path.parent)
    try:
        with os.fdopen(fd, "w") as handle:
            handle.write(text)
        os.chmod(tmp, 0o644)
        os.replace(tmp, path)
    except BaseException:
        with contextlib.suppress(OSError):
            os.unlink(tmp)
        raise


def default_output(repo: Repo, command: str) -> Path:
    """A fresh path in the result cache, which keeps the 20 most recent."""
    results = cache_root() / "results" / repo.name
    results.mkdir(parents=True, exist_ok=True)
    stamp = dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    stem = f"{stamp}-{command}-{os.getpid()}"
    path = results / f"{stem}.json"
    serial = 1
    while os.path.lexists(path):  # a second run of this process in one second
        serial += 1
        path = results / f"{stem}-{serial}.json"
    return path


def checked_output(arg: str, repo: Repo) -> Path:
    path = Path(arg).expanduser().resolve()
    if not path.parent.is_dir():
        raise HarnessError("output", f"{path.parent} does not exist")
    if path == repo.root or repo.root in path.parents:
        raise HarnessError(
            "output", f"{path} is inside the measured repository"
        )
    if os.path.lexists(path):
        raise HarnessError(
            "output", f"{path} exists: a replication needs a new path"
        )
    return path


def base_result(
    repo: Repo, command: str, driver: dict[str, str]
) -> dict[str, Any]:
    return {
        "schema": RESULT_SCHEMA,
        "command": command,
        "status": None,
        "protocol": PROTOCOL,
        "protocol_constants": protocol_constants(),
        "driver": driver,
        "runner": repo.commit("HEAD"),
        "repository": repo.name,
        "started": dt.datetime.now().astimezone().isoformat(timespec="seconds"),
        "platform": host_platform(),
        "os": host_os(),
    }


# --- list ------------------------------------------------------------------


def cmd_list(args: argparse.Namespace) -> int:
    repo = managed_repo(Path.cwd())
    with Session(repo, "list", DEFAULT_TIMEOUT) as session:
        _, raw = session.registry()
    sys.stdout.write(raw)
    sys.stdout.flush()
    return 0


# --- ab --------------------------------------------------------------------


def select_rows(
    registry: list[dict[str, Any]], args: argparse.Namespace
) -> tuple[dict[str, Any], list[str]]:
    ids = [row["id"] for row in registry]
    if args.row:
        unknown = [ident for ident in args.row if ident not in ids]
        if unknown:
            raise HarnessError(
                "selection", "not in the registry", row=unknown[0]
            )
        chosen = [ident for ident in ids if ident in set(args.row)]
        return {"mode": "row", "rows": chosen}, chosen
    tag = args.tag or "core"
    chosen = [row["id"] for row in registry if tag in row["tags"]]
    if not chosen:
        raise HarnessError(
            "selection",
            f"no row carries the tag {tag!r}; select rows with --row",
        )
    if args.tag:
        return {"mode": "tag", "tag": tag, "rows": chosen}, chosen
    return {"mode": "core", "rows": chosen}, chosen


def groups_of(
    registry: list[dict[str, Any]], selected: list[str]
) -> list[tuple[str, list[dict[str, Any]]]]:
    names = []
    for row in registry:
        if row["id"] in selected and row["group"] not in names:
            names.append(row["group"])
    return [
        (name, [row for row in registry if row["group"] == name])
        for name in names
    ]


class NaPattern:
    """A group's rows share state, so a row that is `na` in one arm or in
    some invocations only leaves the rows after it incomparable."""

    def __init__(self, group: str) -> None:
        self.group = group
        self.pattern: dict[str, bool] | None = None

    def check(self, parsed: dict[str, Any], arm: str) -> None:
        pattern = {ident: "na" in value for ident, value in parsed.items()}
        if self.pattern is None:
            self.pattern = pattern
            return
        for ident, is_na in pattern.items():
            if is_na != self.pattern[ident]:
                raise HarnessError(
                    "measure",
                    f"row {ident} of group {self.group} is na in one arm or "
                    "in some invocations only: the rows after it ran from "
                    "different state",
                    arm=arm,
                    row=ident,
                )


def ab_group(
    session: Session,
    group: str,
    rows: list[dict[str, Any]],
    selected: list[str],
    arms: dict[str, Path],
    tau: float,
    out: dict[str, Any],
) -> list[dict[str, Any]]:
    """One group: a discarded invocation of each arm, 20 pairs, and 20 more
    in the same arms when a selected row is still inconclusive."""
    invocations: list[dict[str, Any]] = []
    out[group] = {"invocations": invocations}
    pattern = NaPattern(group)
    wanted = [row for row in rows if row["id"] in selected]
    medians: dict[str, dict[str, list[float]]] = {
        row["id"]: {"a": [], "b": []} for row in wanted
    }

    def invoke(arm: str, stage: Any, pair: int | None, order: str | None):
        parsed = session.invoke(arms[arm], arm, group, rows)
        if "unavailable" in parsed:
            raise HarnessError(
                "build",
                f"group {group} did not build: {parsed['unavailable']}",
                arm=arm,
            )
        values = parsed["rows"]
        invocations.append(
            {
                "stage": stage,
                "pair": pair,
                "order": order,
                "arm": arm,
                "rows": values,
            }
        )
        for row in wanted:
            value = values[row["id"]]
            if "na" in value:
                raise HarnessError(
                    "measure",
                    f"selected row is na: {value['na']}",
                    arm=arm,
                    row=row["id"],
                )
            if under_floor(value):
                raise HarnessError(
                    "measure",
                    f"shortest sample {value['min_ms']:.3g} ms is under the "
                    f"{FLOOR_MS:g} ms floor: raise the row's operation count",
                    arm=arm,
                    row=row["id"],
                )
        pattern.check(values, arm)
        return values

    progress(f"group {group}: discarded invocation of each arm")
    for arm in ("a", "b"):
        invoke(arm, "discard", None, None)

    results: dict[str, dict[str, Any]] = {}
    pending = list(wanted)
    for stage in range(1, MAX_STAGES + 1):
        if stage > 1:
            progress(
                f"group {group}: second stage, "
                + ", ".join(row["id"] for row in pending)
                + f" inconclusive at {INVOCATIONS} pairs"
            )
        else:
            progress(f"group {group}: first stage, {INVOCATIONS} pairs")
        for pair in range((stage - 1) * INVOCATIONS, stage * INVOCATIONS):
            order = "ab" if pair % 2 == 0 else "ba"
            for arm in order:
                values = invoke(arm, stage, pair, order)
                for row in wanted:
                    medians[row["id"]][arm].append(values[row["id"]]["median"])
            if (pair + 1) % 5 == 0:
                progress(f"group {group}: pair {pair + 1}")
        for row in pending:
            judged = judge(
                medians[row["id"]]["a"],
                medians[row["id"]]["b"],
                row["better"],
                tau,
            )
            entry = {
                "id": row["id"],
                "group": group,
                "unit": row["unit"],
                "better": row["better"],
                **judged,
            }
            if row["id"] in results:
                entry["first_stage"] = {
                    key: results[row["id"]][key]
                    for key in ("pairs", "verdict", "worse_ratio", "interval")
                }
            results[row["id"]] = entry
        pending = [
            row
            for row in pending
            if results[row["id"]]["verdict"] == "inconclusive"
        ]
        if not pending:
            break
    return [results[row["id"]] for row in wanted]


def figure(value: float) -> str:
    """Three significant figures, never in exponent notation."""
    if value == 0:
        return "0"
    digits = 2 - math.floor(math.log10(abs(value)))
    rounded = round(value, digits)
    # rounding can carry into the next decade (0.9996 -> 1.00)
    digits = 2 - math.floor(math.log10(abs(rounded)))
    return f"{round(rounded, digits):,.{max(0, digits)}f}"


def ab_table(rows: list[dict[str, Any]]) -> str:
    lines = [
        "| row | unit | pairs | base | candidate | worse ratio "
        "| 99% interval | slower | verdict |",
        "|---|---|---:|---:|---:|---:|---|---:|---|",
    ]
    for row in rows:
        lo, hi = row["interval"]
        lines.append(
            f"| {row['id']} | {row['unit']} | {row['pairs']} "
            f"| {figure(row['base_median'])} "
            f"| {figure(row['candidate_median'])} "
            f"| {row['worse_ratio']:.3f} | {lo:.3f} to {hi:.3f} "
            f"| {row['slower_pairs']}/{row['pairs']} | {row['verdict']} |"
        )
    return "\n".join(lines)


def next_line(result: dict[str, Any], registry: list[dict[str, Any]]) -> str:
    status = result["status"]
    rows = result.get("rows", [])
    if status == "error":
        error = result["error"]
        where = error["stage"]
        if "row" in error:
            where += f" (row {error['row']})"
        elif "arm" in error:
            where += f" (arm {error['arm']})"
        return (
            f"next: fix the {where} failure, then rerun; a harness error "
            "is not a benchmark result"
        )
    if status == "regressed":
        names = ", ".join(r["id"] for r in rows if r["verdict"] == "regressed")
        return (
            f"next: investigate {names}; do not rerun to turn this into a "
            "pass. An independent replication needs a new --output, is "
            "reported with this result, and is not covered by this run's "
            "per-row error budget"
        )
    if status == "inconclusive":
        names = ", ".join(
            r["id"] for r in rows if r["verdict"] == "inconclusive"
        )
        return (
            f"next: report {names} as inconclusive at "
            f"{INVOCATIONS * MAX_STAGES} pairs; do not rerun automatically. "
            "An independent replication needs a new --output, is reported "
            "with this result, and is not covered by this run's per-row "
            "error budget"
        )
    judged = {row["id"] for row in rows}
    rest = [
        row["id"]
        for row in registry
        if "core" in row["tags"] and row["id"] not in judged
    ]
    if rest:
        return "next: core rows not in this run: " + ", ".join(rest)
    return "next: nothing; every core row passed"


def cmd_ab(args: argparse.Namespace) -> int:
    if not 0 < args.tau < 1:
        raise HarnessError("arguments", "--tau must satisfy 0 < tau < 1")
    if args.timeout is not None and not args.timeout > 0:
        raise HarnessError("arguments", "--timeout must be positive")
    repo = managed_repo(Path.cwd())
    driver = driver_identity()
    if args.output:
        output = checked_output(args.output, repo)
    else:
        output = default_output(repo, "ab")
    result = base_result(repo, "ab", driver)
    result["tau"] = args.tau
    result["coverage"] = {"per_row": check_ranks(), "family_wise": None}
    registry: list[dict[str, Any]] = []
    started = time.monotonic()
    try:
        with Session(
            repo, "ab", args.timeout or DEFAULT_TIMEOUT
        ) as session:
            ab_run(session, repo, args, result, registry)
        result["status"] = aggregate_status(
            [row["verdict"] for row in result["rows"]]
        )
    except HarnessError as exc:
        result["status"] = "error"
        result["error"] = exc.as_dict()
    except Interrupted as exc:
        result["status"] = "error"
        result["error"] = {
            "stage": "signal",
            "message": f"interrupted by {signal.Signals(exc.signum).name}",
        }
    except Exception as exc:  # noqa: BLE001 — never resemble a regression
        traceback.print_exc()
        result["status"] = "error"
        result["error"] = {"stage": "internal", "message": repr(exc)}
    result["elapsed_s"] = round(time.monotonic() - started, 1)
    return ab_report(result, registry, output)


def ab_run(
    session: Session,
    repo: Repo,
    args: argparse.Namespace,
    result: dict[str, Any],
    registry: list[dict[str, Any]],
) -> None:
    base_commit = repo.commit(args.base)
    if not base_commit:
        raise HarnessError("arguments", f"--base {args.base} is not a commit")
    result["base"] = {"ref": args.base, "commit": base_commit}
    result["candidate"] = {"clean": repo.clean(), "commit": result["runner"]}

    registry.extend(session.registry()[0])
    selection, selected = select_rows(registry, args)
    result["selection"] = selection

    host = read_host_state()
    result["host"] = host
    confined = confinement(host)
    if confined:
        progress(
            f"warning: this process is confined ({confined}); both arms "
            "share the state, but absolute values are not representative"
        )

    sources = {"a": session.source_from_ref(base_commit, "a")}
    sources["b"], tree = session.source_from_tree("b")
    result["candidate"]["tree_sha256"] = tree
    arms: dict[str, Path] = {}
    toolchains: dict[str, dict[str, Any]] = {}
    identity = {"a": (args.base, base_commit), "b": ("", tree)}
    for arm in ("a", "b"):
        arms[arm], toolchains[arm] = session.build(
            sources[arm], arm, *identity[arm]
        )
    result["arms"] = {"a": "base", "b": "candidate"}
    result["toolchain"] = toolchains
    same_toolchain(toolchains)
    result["selftest"] = {
        arm: session.selftest(arms[arm], arm) for arm in ("a", "b")
    }

    result["rows"] = []
    result["groups"] = {}
    for group, rows in groups_of(registry, selected):
        result["rows"].extend(
            ab_group(
                session, group, rows, selected, arms, args.tau, result["groups"]
            )
        )


def ab_report(
    result: dict[str, Any],
    registry: list[dict[str, Any]],
    output: Path,
) -> int:
    status = result["status"]
    where = str(output)
    try:
        write_new(output, result)
    except OSError as exc:
        print(f"bench: cannot write {output}: {exc}", file=sys.stderr)
        where = "not written"
        status = result["status"] = "error"
        result.setdefault("error", {"stage": "output", "message": str(exc)})
    if status == "error":
        error = result["error"]
        print(
            f"bench: error in {error['stage']}: {error['message']}",
            file=sys.stderr,
        )
        for key in ("stdout", "stderr"):
            if error.get(key):
                print(f"--- child {key} ---\n{error[key]}", file=sys.stderr)
        summary = f"error in {error['stage']}: {error['message']}"
    else:
        print(ab_table(result["rows"]))
        print()
        base = result["base"]
        summary = (
            f"{status}; tau {result['tau']:g}; base {base['ref']} "
            f"{base['commit'][:12]}; candidate "
            + ("clean " if result["candidate"]["clean"] else "dirty ")
            + f"{result['candidate']['commit'][:12]}; each interval covers "
            "its own row at 99%, not the run"
        )
    print(f"result: {summary}; json {where}")
    print(next_line(result, registry))
    return EXIT[status]


# --- records ---------------------------------------------------------------

_HEX40 = re.compile(r"^[0-9a-f]{40}$")
_HEX64 = re.compile(r"^[0-9a-f]{64}$")
_SLUG = re.compile(r"^[a-z0-9][a-z0-9-]*$")
_DATE = re.compile(r"^\d{4}-\d{2}-\d{2}$")
_SLOTS = ("minor", "latest")


def record_problems(record: Any, name: str) -> list[str]:
    """Shape and value checks on one record. Reads nothing but the object:
    no registry, no Git, no host."""
    problems: list[str] = []

    def bad(message: str) -> None:
        problems.append(f"{name}: {message}")

    if isinstance(record, str):
        return [f"{name}: {record}"]
    if not isinstance(record, dict):
        return [f"{name}: not a JSON object"]
    if record.get("schema") != RECORD_SCHEMA:
        bad(f"schema is not {RECORD_SCHEMA}")
        return problems
    protocol = record.get("protocol")
    if not isinstance(protocol, int) or isinstance(protocol, bool):
        bad("protocol is not an integer")
    driver = record.get("driver")
    if not (
        isinstance(driver, dict)
        and isinstance(driver.get("commit"), str)
        and _HEX40.match(driver["commit"])
        and isinstance(driver.get("source_sha256"), str)
        and _HEX64.match(driver["source_sha256"])
    ):
        bad("driver needs a 40-hex commit and a 64-hex source_sha256")
    plat = record.get("platform")
    if not (
        isinstance(plat, dict)
        and isinstance(plat.get("id"), str)
        and _SLUG.match(plat["id"])
        and isinstance(plat.get("cpu"), str)
        and plat["cpu"]
        and plat.get("os_family") in ("macos", "linux")
    ):
        bad("platform needs id, cpu and os_family")
    elif plat["id"] != name:
        bad(f"platform id {plat['id']!r} does not match the file name")
    problem = toolchain_problem(record.get("toolchain"))
    if problem:
        bad(f"toolchain: {problem}")
    if not (
        isinstance(record.get("runner"), str)
        and _HEX40.match(record["runner"])
    ):
        bad("runner is not a 40-hex commit")
    if not (
        isinstance(record.get("date"), str) and _DATE.match(record["date"])
    ):
        bad("date is not YYYY-MM-DD")
    if not isinstance(record.get("os"), str) or not record["os"]:
        bad("os is not a non-empty string")

    rows = record.get("rows")
    ids: list[str] = []
    if not isinstance(rows, list) or not rows:
        bad("rows is not a non-empty array")
        rows = []
    for row in rows:
        if not isinstance(row, dict) or set(row) != {
            "id",
            "unit",
            "better",
            "tags",
        }:
            bad("a row needs exactly id, unit, better and tags")
            continue
        ident = row["id"]
        if not isinstance(ident, str) or not _ID.match(ident):
            bad(f"invalid row id {ident!r}")
            continue
        if ident in ids:
            bad(f"duplicate row id {ident}")
        ids.append(ident)
        if not isinstance(row["unit"], str) or not row["unit"]:
            bad(f"{ident}: invalid unit")
        if row["better"] not in ("lower", "higher"):
            bad(f"{ident}: invalid better")
        if not _check_tags(row["tags"]):
            bad(f"{ident}: tags is not an array of unique strings")

    slots = record.get("slots")
    if not isinstance(slots, dict) or set(slots) != set(_SLOTS):
        bad("slots needs exactly minor and latest")
        return problems
    for slot_name in _SLOTS:
        slot = slots[slot_name]
        if not (
            isinstance(slot, dict)
            and isinstance(slot.get("ref"), str)
            and slot["ref"]
            and isinstance(slot.get("commit"), str)
            and _HEX40.match(slot["commit"])
            and isinstance(slot.get("values"), dict)
        ):
            bad(f"{slot_name}: needs ref, a 40-hex commit and values")
            continue
        values = slot["values"]
        if sorted(values) != sorted(set(ids)):
            bad(f"{slot_name}: values do not hold exactly the ids in rows")
        for ident, value in values.items():
            if not isinstance(value, dict):
                bad(f"{slot_name}.{ident}: not an object")
            elif "na" in value:
                if set(value) != {"na"}:
                    bad(f"{slot_name}.{ident}: numeric field on an na value")
                elif not isinstance(value["na"], str) or not value["na"]:
                    bad(f"{slot_name}.{ident}: empty na reason")
            elif set(value) != {"median", "mad", "min"}:
                bad(f"{slot_name}.{ident}: needs median, mad and min")
            elif not (
                _is_number(value["median"])
                and value["median"] > 0
                and _is_number(value["min"])
                and value["min"] > 0
                and _is_number(value["mad"])
                and value["mad"] >= 0
            ):
                bad(f"{slot_name}.{ident}: non-finite or non-positive value")
    if (
        isinstance(slots["minor"], dict)
        and isinstance(slots["latest"], dict)
        and slots["minor"].get("commit") == slots["latest"].get("commit")
        and slots["minor"].get("values") != slots["latest"].get("values")
    ):
        bad("one commit shows two different sets of values")
    return problems


def dump_record(record: dict[str, Any]) -> str:
    """Deterministic layout: one line per row and per value."""

    def one(obj: Any) -> str:
        return json.dumps(obj, ensure_ascii=False, separators=(", ", ": "))

    lines = ["{"]
    for key in (
        "schema",
        "protocol",
        "driver",
        "platform",
        "toolchain",
        "runner",
        "date",
        "os",
    ):
        lines.append(f"  {json.dumps(key)}: {one(record[key])},")
    lines.append('  "rows": [')
    rows = record["rows"]
    for index, row in enumerate(rows):
        lines.append(f"    {one(row)}" + ("," if index + 1 < len(rows) else ""))
    lines.append("  ],")
    lines.append('  "slots": {')
    for slot_index, slot_name in enumerate(_SLOTS):
        slot = record["slots"][slot_name]
        lines.append(f"    {json.dumps(slot_name)}: {{")
        lines.append(f'      "ref": {one(slot["ref"])},')
        lines.append(f'      "commit": {one(slot["commit"])},')
        lines.append('      "values": {')
        idents = [row["id"] for row in rows]
        for index, ident in enumerate(idents):
            lines.append(
                f"        {json.dumps(ident)}: {one(slot['values'][ident])}"
                + ("," if index + 1 < len(idents) else "")
            )
        lines.append("      }")
        lines.append("    }" + ("," if slot_index == 0 else ""))
    lines.append("  }")
    lines.append("}")
    return "\n".join(lines) + "\n"


def cell(value: dict[str, Any]) -> str:
    return "—" if "na" in value else figure(value["median"])


def render_block(record: dict[str, Any]) -> str:
    """A pure function of the record: a fixed number of lines plus one per
    row, so a block cannot grow through repeated runs."""
    ident = record["platform"]["id"]
    tool = record["toolchain"]
    slots = record["slots"]
    lines = [
        f"<!-- bench:begin {ident} -->",
        f"### {ident} — {tool['language']}, {tool['compiler']}, "
        f"{tool['flags']}",
        "",
        f"| row | unit | minor {slots['minor']['ref']} "
        f"| latest {slots['latest']['ref']} |",
        "|---|---|---:|---:|",
    ]
    for row in record["rows"]:
        lines.append(
            f"| {row['id']} | {row['unit']} "
            f"| {cell(slots['minor']['values'][row['id']])} "
            f"| {cell(slots['latest']['values'][row['id']])} |"
        )
    lines.append(f"<!-- bench:end {ident} -->")
    return "\n".join(lines) + "\n"


_BEGIN = re.compile(r"^<!-- bench:begin (\S+) -->$")
_END = re.compile(r"^<!-- bench:end (\S+) -->$")


def split_notes(text: str) -> tuple[list[Any], list[str]]:
    """Notes as a list of text chunks and (id, block-text) tuples."""
    parts: list[Any] = []
    problems: list[str] = []
    seen: set[str] = set()
    chunk: list[str] = []
    block: list[str] | None = None
    ident = ""
    for line in text.splitlines(keepends=True):
        bare = line.rstrip("\n")
        begin = _BEGIN.match(bare)
        end = _END.match(bare)
        if block is None:
            if begin:
                parts.append("".join(chunk))
                chunk = []
                block = [line]
                ident = begin.group(1)
                if ident in seen:
                    problems.append(f"notes: duplicate block {ident}")
                seen.add(ident)
            elif end:
                problems.append(f"notes: end marker without begin: {bare}")
            else:
                chunk.append(line)
        else:
            block.append(line)
            if begin:
                problems.append(f"notes: nested begin marker in {ident}")
            elif end:
                if end.group(1) != ident:
                    problems.append(
                        f"notes: block {ident} ends as {end.group(1)}"
                    )
                parts.append((ident, "".join(block)))
                block = None
    if block is not None:
        problems.append(f"notes: block {ident} has no end marker")
        chunk = block
    parts.append("".join(chunk))
    return parts, problems


def render_notes(text: str, records: dict[str, dict[str, Any]]) -> str:
    """Regenerate every block: replace in place, drop a block with no
    record, add a new record's block after the last one or at the anchor."""
    parts, problems = split_notes(text)
    if problems:
        raise HarnessError("notes", "; ".join(problems))
    present = {part[0] for part in parts if isinstance(part, tuple)}
    missing = [render_block(records[i]) for i in sorted(set(records) - present)]
    out: list[str] = []
    last_block = max(
        (i for i, part in enumerate(parts) if isinstance(part, tuple)),
        default=None,
    )
    dropped = False
    for index, part in enumerate(parts):
        if isinstance(part, tuple):
            if part[0] in records:
                out.append(render_block(records[part[0]]))
                dropped = False
            else:
                dropped = True
            if index == last_block and missing:
                if not dropped:
                    out.append("\n")
                out.append("\n".join(missing))
                missing = []
                dropped = False
        else:
            if dropped and part.startswith("\n"):
                part = part[1:]  # the blank line that followed the block
            dropped = False
            out.append(part)
    text = "".join(out)
    if missing:
        anchor = ANCHOR + "\n"
        at = text.find(anchor)
        if at < 0 or (at > 0 and text[at - 1] != "\n"):
            raise HarnessError(
                "notes", f"notes.md has no block and no {ANCHOR} line"
            )
        at += len(anchor)
        text = text[:at] + "\n" + "\n".join(missing) + text[at:]
    return text


def lint_problems(notes: str, records: dict[str, Any]) -> list[str]:
    problems: list[str] = []
    valid: dict[str, dict[str, Any]] = {}
    for name in sorted(records):
        found = record_problems(records[name], name)
        problems.extend(found)
        if not found:
            valid[name] = records[name]
    parts, found = split_notes(notes)
    problems.extend(found)
    blocks = dict(part for part in parts if isinstance(part, tuple))
    for name in sorted(set(records) - set(blocks)):
        problems.append(f"{name}: record file without a block in notes.md")
    for name in sorted(set(blocks) - set(records)):
        problems.append(f"{name}: block in notes.md without a record file")
    for name in sorted(set(blocks) & set(valid)):
        if blocks[name] != render_block(valid[name]):
            problems.append(
                f"{name}: the block in notes.md differs from its record; "
                "run render"
            )
    return problems


def load_records(repo: Repo) -> dict[str, Any]:
    records: dict[str, Any] = {}
    if repo.records_dir.is_dir():
        for path in sorted(repo.records_dir.glob("*.json")):
            try:
                records[path.stem] = json.loads(path.read_text())
            except ValueError as exc:
                records[path.stem] = f"unparseable: {exc}"
    return records


def cmd_render(args: argparse.Namespace) -> int:
    repo = Repo(find_root(Path.cwd()))
    records = load_records(repo)
    problems = []
    for name in sorted(records):
        problems.extend(record_problems(records[name], name))
    if problems:
        raise HarnessError("render", "; ".join(problems))
    before = repo.notes.read_text()
    after = render_notes(before, records)
    if after != before:
        replace_text(repo.notes, after)
    state = "regenerated" if after != before else "unchanged"
    print(f"{repo.notes.relative_to(repo.root)}: {state}, {len(records)} block(s)")
    return 0


def cmd_lint(args: argparse.Namespace) -> int:
    repo = Repo(find_root(Path.cwd()))
    records = load_records(repo)
    problems = lint_problems(repo.notes.read_text(), records)
    for problem in problems:
        print(f"bench lint: {problem}", file=sys.stderr)
    if problems:
        return 1
    print(f"bench lint: {len(records)} record(s) ok")
    return 0


# --- record ----------------------------------------------------------------


def check_release_ab(path: str, repo: Repo, head: str, latest: str) -> dict:
    """The executable pre-record check: the release `ab` candidate is the
    exact clean commit the new tag names. The verdict stays advisory."""
    try:
        result = json.loads(Path(path).read_text())
    except (OSError, ValueError) as exc:
        raise HarnessError("release-ab", f"cannot read {path}: {exc}") from None

    def fail(message: str) -> HarnessError:
        return HarnessError("release-ab", f"{path}: {message}")

    if not isinstance(result, dict) or result.get("schema") != RESULT_SCHEMA:
        raise fail(f"not a schema {RESULT_SCHEMA} ab result")
    if result.get("command") != "ab":
        raise fail("not an ab result")
    if result.get("status") not in ("passed", "regressed", "inconclusive"):
        raise fail(f"status is {result.get('status')!r}")
    candidate = result.get("candidate")
    selection = result.get("selection")
    if not isinstance(candidate, dict) or candidate.get("clean") is not True:
        raise fail("the candidate was not a clean working tree")
    if result.get("runner") != head:
        raise fail("its runner commit is not HEAD")
    if not isinstance(selection, dict) or selection.get("mode") != "core":
        raise fail("it did not select the default core set")
    if result.get("protocol") != PROTOCOL:
        raise fail(f"protocol {result.get('protocol')} is not {PROTOCOL}")
    if repo.commit(f"refs/tags/{latest}") != head:
        raise fail(f"the tag {latest} does not resolve to HEAD")
    return result


def select_platform(repo: Repo, platform_id: str | None) -> tuple[str, Any]:
    existing = load_records(repo)
    if platform_id is None:
        if len(existing) != 1:
            raise HarnessError(
                "platform",
                f"{len(existing)} record files: name one with --platform",
            )
        platform_id = next(iter(existing))
    elif not _SLUG.match(platform_id):
        raise HarnessError("platform", f"invalid platform id {platform_id!r}")
    current = existing.get(platform_id)
    if current is None:
        return platform_id, None
    if not isinstance(current, dict) or not isinstance(
        current.get("platform"), dict
    ):
        raise HarnessError(
            "platform", f"{platform_id}.json does not parse as a record"
        )
    host = host_platform()
    for key in ("cpu", "os_family"):
        if current["platform"].get(key) != host[key]:
            raise HarnessError(
                "platform",
                f"{platform_id}.json is for {key} "
                f"{current['platform'].get(key)!r}; this host is {host[key]!r}",
            )
    return platform_id, current


def reduce_slot(
    rows: list[dict[str, Any]], invocations: list[dict[str, Any]]
) -> dict[str, Any]:
    """Median, MAD and minimum of the invocation medians of one arm."""
    values: dict[str, Any] = {}
    for row in rows:
        cells = [inv["rows"][row["id"]] for inv in invocations]
        if all("na" in c for c in cells):
            values[row["id"]] = {"na": cells[0]["na"]}
            continue
        medians = [c["median"] for c in cells]
        center = statistics.median(medians)
        values[row["id"]] = {
            "median": float(f"{center:.6g}"),
            "mad": float(
                f"{statistics.median(abs(m - center) for m in medians):.6g}"
            ),
            "min": float(f"{min(medians):.6g}"),
        }
    return values


def record_group(
    session: Session,
    group: str,
    rows: list[dict[str, Any]],
    arms: dict[str, Path],
    raw: dict[str, Any],
) -> dict[str, list[dict[str, Any]]]:
    """Discard one invocation of each arm, then 20 rounds of one invocation
    per arm in alternating order. Scheduling only: each arm is reduced alone."""
    order = sorted(arms)
    invocations: list[dict[str, Any]] = []
    raw[group] = {"invocations": invocations}
    kept: dict[str, list[dict[str, Any]]] = {arm: [] for arm in order}
    patterns = {arm: NaPattern(group) for arm in order}

    def invoke(arm: str, round_: int | None) -> None:
        parsed = session.invoke(arms[arm], arm, group, rows)
        if "unavailable" in parsed:
            reason = parsed["unavailable"]
            values = {row["id"]: {"na": reason} for row in rows}
        else:
            values = parsed["rows"]
        for ident, value in values.items():
            if under_floor(value):
                raise HarnessError(
                    "measure",
                    f"shortest sample {value['min_ms']:.3g} ms is under the "
                    f"{FLOOR_MS:g} ms floor: raise the row's operation count",
                    arm=arm,
                    row=ident,
                )
        patterns[arm].check(values, arm)
        entry = {"round": round_, "arm": arm, "rows": values}
        invocations.append(entry)
        if round_ is not None:
            kept[arm].append(entry)

    progress(f"group {group}: discarded invocation of each arm")
    for arm in order:
        invoke(arm, None)
    progress(f"group {group}: {INVOCATIONS} rounds")
    for round_ in range(INVOCATIONS):
        for arm in order if round_ % 2 == 0 else reversed(order):
            invoke(arm, round_)
        if (round_ + 1) % 5 == 0:
            progress(f"group {group}: round {round_ + 1}")
    return kept


def cmd_record(args: argparse.Namespace) -> int:
    repo = managed_repo(Path.cwd())
    driver = driver_identity()
    head = repo.commit("HEAD")
    if not head or head != repo.commit("refs/heads/main"):
        raise HarnessError("record", "HEAD is not the local main commit")
    if (
        subprocess.run(
            [
                "git",
                "-C",
                str(repo.root),
                "merge-base",
                "--is-ancestor",
                head,
                "refs/remotes/origin/main",
            ],
            capture_output=True,
            check=False,
        ).returncode
        != 0
    ):
        raise HarnessError(
            "record", "HEAD is not reachable from origin/main: push main first"
        )
    if not repo.clean():
        raise HarnessError(
            "record",
            "the working tree has changes or untracked files: record needs "
            "a clean tree",
        )
    host = read_host_state()
    confined = confinement(host)
    if confined:
        raise HarnessError(
            "host",
            f"this process is confined ({confined}): a record run is "
            "unpaired and would store the slow values",
        )
    platform_id, _ = select_platform(repo, args.platform)
    commits = {}
    for slot, tag in (("minor", args.minor), ("latest", args.latest)):
        commits[slot] = repo.commit(f"refs/tags/{tag}")
        if not commits[slot]:
            raise HarnessError("record", f"--{slot} {tag} is not a tag")
    release = None
    if args.release_ab:
        release = check_release_ab(args.release_ab, repo, head, args.latest)

    raw = base_result(repo, "record", driver)
    raw["host"] = host
    arm_of = {"minor": "a", "latest": "a"}
    if commits["minor"] != commits["latest"]:
        arm_of["latest"] = "b"
    with Session(repo, "record", DEFAULT_TIMEOUT) as session:
        registry, _ = session.registry()
        arms: dict[str, Path] = {}
        toolchains: dict[str, dict[str, Any]] = {}
        for slot in _SLOTS:
            arm = arm_of[slot]
            if arm not in arms:
                source = session.source_from_ref(commits[slot], arm)
                arms[arm], toolchains[arm] = session.build(
                    source, arm, getattr(args, slot), commits[slot]
                )
        same_toolchain(toolchains)
        raw["toolchain"] = toolchains
        raw["selftest"] = {
            arm: session.selftest(arms[arm], arm) for arm in sorted(arms)
        }
        raw["groups"] = {}
        names = []
        for row in registry:
            if row["group"] not in names:
                names.append(row["group"])
        values: dict[str, dict[str, Any]] = {arm: {} for arm in arms}
        for group in names:
            rows = [row for row in registry if row["group"] == group]
            measured = record_group(session, group, rows, arms, raw["groups"])
            for arm in arms:
                values[arm].update(reduce_slot(rows, measured[arm]))
        raw_path = default_output(repo, "record")

    record = {
        "schema": RECORD_SCHEMA,
        "protocol": PROTOCOL,
        "driver": driver,
        "platform": {"id": platform_id, **host_platform()},
        "toolchain": record_toolchain(toolchains["a"]),
        "runner": head,
        "date": dt.date.today().isoformat(),
        "os": host_os(),
        "rows": [
            {key: row[key] for key in ("id", "unit", "better", "tags")}
            for row in registry
        ],
        "slots": {
            slot: {
                "ref": getattr(args, slot),
                "commit": commits[slot],
                "values": values[arm_of[slot]],
            }
            for slot in _SLOTS
        },
    }
    # Both files are complete and validated in memory before either changes.
    records = load_records(repo)
    records[platform_id] = record
    problems = record_problems(record, platform_id)
    notes = render_notes(
        repo.notes.read_text(),
        {k: v for k, v in records.items() if not record_problems(v, k)},
    )
    problems += lint_problems(notes, records)
    if problems:
        raise HarnessError("record", "; ".join(problems))
    if driver_digest() != driver["source_sha256"]:
        raise HarnessError(
            "driver", "tools/bench.py changed during the run: nothing written"
        )
    raw["status"] = "recorded"
    raw["record"] = record
    write_new(raw_path, raw)
    repo.records_dir.mkdir(exist_ok=True)
    path = repo.records_dir / f"{platform_id}.json"
    replace_text(path, dump_record(record))
    replace_text(repo.notes, notes)

    print(f"record: {path.relative_to(repo.root)}")
    print(f"notes: {repo.notes.relative_to(repo.root)}")
    print(f"raw result: {raw_path}")
    count = 0
    for slot in _SLOTS:
        for ident, value in record["slots"][slot]["values"].items():
            if "na" in value:
                count += 1
                print(
                    f"na: {slot} {record['slots'][slot]['ref']} {ident}: "
                    f"{value['na']}"
                )
    print(f"na values to review: {count}")
    if release is not None:
        print(
            f"release ab: {release['status']} against base "
            f"{release['base']['ref']} {release['base']['commit'][:12]} "
            "(advisory; quote its table in the pull request)"
        )
    return 0


# --- command line ----------------------------------------------------------


def parser() -> argparse.ArgumentParser:
    top = argparse.ArgumentParser(
        prog="bench.py",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    sub = top.add_subparsers(dest="command", required=True)
    sub.add_parser("list", help="print the row registry as JSONL")
    ab = sub.add_parser(
        "ab",
        help="paired comparison of the working tree with a Git ref",
        description="Exit 0 passed, 1 regressed, 3 inconclusive at 40 pairs, "
        "2 error. The 99% interval covers each row on its own; it is not a "
        "family-wise claim across the rows of a run.",
    )
    ab.add_argument("--base", required=True, metavar="REF")
    choice = ab.add_mutually_exclusive_group()
    choice.add_argument("--tag", metavar="TAG")
    choice.add_argument("--row", action="append", nargs="+", metavar="ID")
    ab.add_argument("--tau", type=float, default=DEFAULT_TAU, metavar="FRACTION")
    ab.add_argument("--timeout", type=float, metavar="SECONDS")
    ab.add_argument("--output", metavar="PATH")
    record = sub.add_parser(
        "record", help="re-measure both release slots of a platform record"
    )
    record.add_argument("--minor", required=True, metavar="TAG")
    record.add_argument("--latest", required=True, metavar="TAG")
    record.add_argument("--platform", metavar="ID")
    record.add_argument("--release-ab", metavar="PATH")
    sub.add_parser("render", help="regenerate the tables in notes.md")
    sub.add_parser("lint", help="validate the records and their tables")
    return top


COMMANDS = {
    "list": cmd_list,
    "ab": cmd_ab,
    "record": cmd_record,
    "render": cmd_render,
    "lint": cmd_lint,
}
MANAGED = ("list", "ab", "record")


def main(argv: list[str] | None = None) -> int:
    args = parser().parse_args(argv)
    if getattr(args, "row", None):
        args.row = [ident for group in args.row for ident in group]
    try:
        if args.command in MANAGED and not sys.platform.startswith(
            ("darwin", "linux")
        ):
            raise HarnessError(
                "platform",
                f"{args.command} is supported on macOS and Linux only",
            )
        return COMMANDS[args.command](args)
    except HarnessError as exc:
        print(f"bench: error in {exc.stage}: {exc.message}", file=sys.stderr)
        for key in ("stdout", "stderr"):
            if getattr(exc, key):
                print(
                    f"--- child {key} ---\n{getattr(exc, key)}",
                    file=sys.stderr,
                )
        return 2
    except Interrupted as exc:
        print(
            f"bench: interrupted by {signal.Signals(exc.signum).name}",
            file=sys.stderr,
        )
        return 2
    except Exception:  # noqa: BLE001 — never resemble a regression
        traceback.print_exc()
        return 2


if __name__ == "__main__":
    sys.exit(main())
