#!/usr/bin/env python3
"""
Performance regression testing for AMDGPU static simulator warm cycle counts.

Usage:
    ./perf_test.py                              # Run tests against baseline.json (all corpora)
    ./perf_test.py --corpus basic               # Run only the Basic corpus
    ./perf_test.py --corpus mlkernelcorpus      # Run only the MLKernelCorpus
    ./perf_test.py --report                     # Write PERF_REPORT.md: Off vs On+tuned per kernel
    ./perf_test.py --sched-only                 # Run with --amdgpu-static-sim-measure-sched=1 against sched_baseline.json
    ./perf_test.py --migration-target           # Use note.txt warm cycles as baseline (basic only)
    ./perf_test.py --sched-only --migration-target  # Use Sched Perf entries from note.txt
    ./perf_test.py --update                     # Update both baseline.json and sched_baseline.json
    ./perf_test.py --update-on-pass             # Update both baselines only if all tests pass
    ./perf_test.py --verbose                    # Show detailed output
    ./perf_test.py --llc-flag=--foo=1 --llc-flag=--bar  # Pass extra llc flags to every kernel run
    ./perf_test.py --scoring                    # Run with weighted cost model + best known weights
    ./perf_test.py --scoring --update           # Update scoring baselines
    ./perf_test.py --scoring --report           # Scoring perf report
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import List, Optional, Tuple, Dict


@dataclass
class TestResult:
    name: str
    warm_cycles: Optional[int]
    baseline_cycles: Optional[int]
    passed: bool
    error: Optional[str] = None
    vgpr_spill_count: int = 0

    @property
    def delta(self) -> Optional[int]:
        if self.warm_cycles is not None and self.baseline_cycles is not None:
            return self.warm_cycles - self.baseline_cycles
        return None

    @property
    def delta_percent(self) -> Optional[float]:
        if self.delta is not None and self.baseline_cycles and self.baseline_cycles > 0:
            return (self.delta / self.baseline_cycles) * 100
        return None


SCRIPT_DIR = Path(__file__).parent.resolve()
BASELINE_FILE = SCRIPT_DIR / "baseline.json"
SCHED_BASELINE_FILE = SCRIPT_DIR / "sched_baseline.json"
REPORT_FILE = SCRIPT_DIR / "PERF_REPORT.md"
SPILLS_FILE = SCRIPT_DIR / "spills.json"

CORPUS_BASIC = "basic"
CORPUS_MLKERNELCORPUS = "mlkernelcorpus"
ALL_CORPORA = [CORPUS_BASIC, CORPUS_MLKERNELCORPUS]

CORPUS_DIRS = {
    CORPUS_BASIC: SCRIPT_DIR / "Basic" / "MI450",
    CORPUS_MLKERNELCORPUS: SCRIPT_DIR / "MLKernelCorpus" / "MI450",
}

CORPUS_EXTENSIONS = {
    CORPUS_BASIC: "*.ll",
    CORPUS_MLKERNELCORPUS: "*.llir",
}

BEST_CONFIG_FILE = SCRIPT_DIR / "cmaes_results_full_retry" / "best_config.json"
SCORING_BASELINE_FILE = SCRIPT_DIR / "scoring_baseline.json"
SCORING_SCHED_BASELINE_FILE = SCRIPT_DIR / "scoring_sched_baseline.json"
SCORING_REPORT_FILE = SCRIPT_DIR / "PERF_REPORT_SCORING.md"
SCORING_SPILLS_FILE = SCRIPT_DIR / "scoring_spills.json"

# Flags shared by every configuration. These are the environment the corpus is
# measured in, not scheduler tuning: the static simulator that produces the warm
# cycle counts, expert scheduling mode, and disabled post-RA scheduling. FP
# contraction follows the IR's contract flags; llc no longer has --fp-contract.
BASE_FLAGS = [
    "-mtriple=amdgcn-amd-amdhsa",
    "-mcpu=gfx1250",
    "--amdgpu-enable-static-simulator=1",
    "--amdgpu-expert-scheduling-mode",
    "--enable-post-misched=0",
]

# Flags that turn the CoExec scheduler on.
COEXEC_FLAGS = [
    "--amdgpu-sched-strategy=coexec",
    "--amdgpu-anti-hints-for-va-vdst",
]

# Flags for the weighted cost model scoring mode.
SCORING_FLAGS = [
    "--amdgpu-coexec-use-scoring=1",
    f"--amdgpu-sched-config={BEST_CONFIG_FILE}",
]


@dataclass
class Config:
    """A named llc flag configuration measured by the report."""
    key: str
    label: str
    flags: List[str]
    use_note_flags: bool  # append the per-test Flags section from note.txt
    strip_sched_strategy: bool = False  # strip IR-level amdgpu-sched-strategy attr


# Off  : base only, default scheduler, no anti-hints.
# On   : base + CoExec scheduler + anti-hints.
# Tuned: On + the per-test tuning flags recorded in each note.txt Flags section.
# Scoring: On + weighted cost model with best known weights (no note.txt flags).
CONFIG_OFF = Config("off", "Off", list(BASE_FLAGS), use_note_flags=False, strip_sched_strategy=True)
CONFIG_ON = Config("on", "On", BASE_FLAGS + COEXEC_FLAGS, use_note_flags=False)
CONFIG_TUNED = Config("tuned", "On+tuned", BASE_FLAGS + COEXEC_FLAGS, use_note_flags=True)
CONFIG_SCORING = Config("scoring", "Scoring", BASE_FLAGS + COEXEC_FLAGS + SCORING_FLAGS, use_note_flags=False)

# Columns of the perf report, left to right.
REPORT_CONFIGS = [CONFIG_OFF, CONFIG_TUNED]

# The regression gate and baseline files measure the fully-enabled configuration,
# which is what the baked-in flags historically produced.
REGRESSION_CONFIG = CONFIG_TUNED

# Pattern to match innermost loop warm cycles
# Format: ;=== Block (loop): Cold=XXXXcyc Warm=XXXXcyc Trip=XX Scaled=XXXXcyc [header] ===
WARM_PATTERN = re.compile(r"Block \(loop\):.*Warm=(\d+)cyc")

# Pattern to extract warm cycles from note.txt migration target
# Format: "XX% xdl util, YYY warm cycles"
NOTE_WARM_PATTERN = re.compile(r"(\d+)\s*warm cycles")

# Pattern to extract warm cycles from note.txt Sched Perf section
# Format: "Sched Perf\nXXX warm cycles"
SCHED_PERF_PATTERN = re.compile(r"Sched Perf\s*\n\s*(\d+)\s*warm cycles")

# Pattern to match the Flags section header in note.txt
# Supports both "Flags" and "Flags:" formats
FLAGS_SECTION_PATTERN = re.compile(r"^Flags:?\s*$", re.MULTILINE)

# Pattern to strip the amdgpu-sched-strategy function attribute from IR text,
# so the Off config truly falls back to the default (MaxOccupancy) scheduler.
SCHED_STRATEGY_ATTR_PATTERN = re.compile(r'\s*"amdgpu-sched-strategy"="[^"]*"')

VGPR_SPILL_PATTERN = re.compile(r"\.vgpr_spill_count:\s*(\d+)")


def get_llc_path() -> Path:
    """Find llc binary, preferring LLC_PATH if set, else build directory."""
    # Environment variable takes precedence so cross-tree comparisons work.
    if "LLC_PATH" in os.environ:
        return Path(os.environ["LLC_PATH"])

    # Try relative path from repo root
    repo_root = SCRIPT_DIR.parents[4]  # llvm/lib/Target/AMDGPU/PerfCorpus -> repo root
    build_llc = repo_root / "build" / "bin" / "llc"
    if build_llc.exists():
        return build_llc

    # Try PATH
    try:
        result = subprocess.run(["which", "llc"], capture_output=True, text=True)
        if result.returncode == 0:
            return Path(result.stdout.strip())
    except Exception:
        pass

    raise RuntimeError(
        "Cannot find llc. Set LLC_PATH environment variable or ensure build/bin/llc exists."
    )


def resolve_corpora(corpus: Optional[str]) -> List[str]:
    """Return the list of corpus names to run."""
    if corpus is not None:
        return [corpus]
    return list(ALL_CORPORA)


def find_test_files_for_corpus(corpus_name: str) -> List[Path]:
    """Find all test files in a single corpus."""
    corpus_dir = CORPUS_DIRS[corpus_name]
    ext = CORPUS_EXTENSIONS[corpus_name]
    if not corpus_dir.exists():
        raise RuntimeError(f"Corpus directory not found: {corpus_dir}")
    return sorted(corpus_dir.rglob(ext))


def find_test_files(corpus: Optional[str] = None) -> List[Tuple[str, Path]]:
    """Find all test files across selected corpora. Returns (corpus_name, path) pairs."""
    corpora = resolve_corpora(corpus)
    results = []
    for c in corpora:
        corpus_dir = CORPUS_DIRS[c]
        if not corpus_dir.exists():
            if corpus is not None:
                raise RuntimeError(f"Corpus directory not found: {corpus_dir}")
            continue
        ext = CORPUS_EXTENSIONS[c]
        for f in sorted(corpus_dir.rglob(ext)):
            results.append((c, f))
    return results


def get_test_name(corpus_name: str, ll_file: Path) -> str:
    """Generate a unique test name from corpus name and file path."""
    base_dir = CORPUS_DIRS[corpus_name]
    rel_path = ll_file.relative_to(base_dir)
    return f"{corpus_name}/{rel_path.with_suffix('')}"


def parse_flags_from_note(note_file: Path) -> List[str]:
    """Parse flags from a note.txt file's Flags section.

    Flags section format:
        Flags:
            --some-flag=value
            --another-flag

    Returns a list of flag strings.
    """
    if not note_file.exists():
        return []

    try:
        content = note_file.read_text()

        # Find the Flags section
        match = FLAGS_SECTION_PATTERN.search(content)
        if not match:
            return []

        # Get content after "Flags:" header
        flags_start = match.end()
        remaining = content[flags_start:]

        flags = []
        for line in remaining.split('\n'):
            # Stop if we hit a non-indented line (next section or empty content)
            stripped = line.strip()
            if not stripped:
                continue
            # If line doesn't start with whitespace, it's a new section
            if line and not line[0].isspace():
                break
            # Parse the flag (should start with --)
            if stripped.startswith('--'):
                flags.append(stripped)

        return flags
    except Exception:
        return []


def run_llc(llc_path: Path, ll_file: Path, config: Config = REGRESSION_CONFIG, sched_only: bool = False, user_flags: Optional[List[str]] = None) -> Tuple[Optional[int], int, Optional[str]]:
    """Run llc under a configuration and extract the innermost loop warm cycles."""
    ir_input = None
    if config.strip_sched_strategy:
        ir_text = ll_file.read_text()
        if '"amdgpu-sched-strategy"' in ir_text:
            ir_input = SCHED_STRATEGY_ATTR_PATTERN.sub('', ir_text)

    if ir_input is not None:
        cmd = [str(llc_path), "-", "-o", "-"]
    else:
        cmd = [str(llc_path), str(ll_file), "-o", "-"]
    cmd.extend(config.flags)

    # Add sched-only flag if requested
    if sched_only:
        cmd.append("--amdgpu-static-sim-measure-sched=1")

    # Append the per-test Flags section from note.txt when the config uses it.
    if config.use_note_flags:
        cmd.extend(parse_flags_from_note(ll_file.parent / "note.txt"))

    # Extra flags from --llc-flag, applied to every run.
    if user_flags:
        cmd.extend(user_flags)

    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=120,
                                input=ir_input)
        if result.returncode != 0:
            return None, 0, f"llc failed: {result.stderr[:200]}"

        # Find all warm cycle counts and return the one for the innermost loop
        # The innermost loop is typically the last one encountered before "Inner Loop Header"
        output = result.stdout
        warm_cycles = None

        # Find all matches
        matches = list(WARM_PATTERN.finditer(output))
        if not matches:
            return None, 0, "No warm cycle annotation found in output"

        # Use the first loop block (typically the main hot loop)
        warm_cycles = int(matches[0].group(1))

        spill_counts = [int(m.group(1)) for m in VGPR_SPILL_PATTERN.finditer(output)]
        max_spills = max(spill_counts) if spill_counts else 0

        return warm_cycles, max_spills, None

    except subprocess.TimeoutExpired:
        return None, 0, "llc timed out after 120 seconds"
    except Exception as e:
        return None, 0, str(e)


def _baseline_path(sched_only: bool = False, scoring: bool = False) -> Path:
    """Return the baseline file path for the given mode combination."""
    if scoring:
        return SCORING_SCHED_BASELINE_FILE if sched_only else SCORING_BASELINE_FILE
    return SCHED_BASELINE_FILE if sched_only else BASELINE_FILE


def load_baseline(sched_only: bool = False, scoring: bool = False) -> Dict[str, int]:
    """Load baseline warm cycle counts."""
    baseline_file = _baseline_path(sched_only=sched_only, scoring=scoring)
    if not baseline_file.exists():
        return {}
    with open(baseline_file) as f:
        return json.load(f)


def load_migration_targets() -> Dict[str, int]:
    """Load migration targets from note.txt files in Basic corpus directories."""
    targets = {}
    basic_dir = CORPUS_DIRS[CORPUS_BASIC]
    if not basic_dir.exists():
        return targets

    for ll_file in basic_dir.rglob("*.ll"):
        test_name = get_test_name(CORPUS_BASIC, ll_file)
        note_file = ll_file.parent / "note.txt"
        if note_file.exists():
            try:
                content = note_file.read_text()
                match = NOTE_WARM_PATTERN.search(content)
                if match:
                    targets[test_name] = int(match.group(1))
            except Exception:
                pass
    return targets


def load_sched_perf_targets() -> Dict[str, int]:
    """Load Sched Perf targets from note.txt files in Basic corpus directories."""
    targets = {}
    basic_dir = CORPUS_DIRS[CORPUS_BASIC]
    if not basic_dir.exists():
        return targets

    for ll_file in basic_dir.rglob("*.ll"):
        test_name = get_test_name(CORPUS_BASIC, ll_file)
        note_file = ll_file.parent / "note.txt"
        if note_file.exists():
            try:
                content = note_file.read_text()
                match = SCHED_PERF_PATTERN.search(content)
                if match:
                    targets[test_name] = int(match.group(1))
            except Exception:
                pass
    return targets


def save_baseline(baseline: Dict[str, int], sched_only: bool = False, scoring: bool = False) -> None:
    """Save baseline warm cycle counts."""
    baseline_file = _baseline_path(sched_only=sched_only, scoring=scoring)
    with open(baseline_file, "w") as f:
        json.dump(baseline, f, indent=2, sort_keys=True)
        f.write("\n")


def run_tests(verbose: bool = False, migration_target: bool = False, sched_only: bool = False, user_flags: Optional[List[str]] = None, corpus: Optional[str] = None, scoring: bool = False) -> List[TestResult]:
    """Run all tests and return results."""
    llc_path = get_llc_path()
    if migration_target:
        if sched_only:
            baseline = load_sched_perf_targets()
        else:
            baseline = load_migration_targets()
    else:
        baseline = load_baseline(sched_only=sched_only, scoring=scoring)
    test_files = find_test_files(corpus=corpus)

    if not test_files:
        print("No test files found!")
        return []

    config = CONFIG_SCORING if scoring else REGRESSION_CONFIG
    results = []

    for corpus_name, ll_file in test_files:
        test_name = get_test_name(corpus_name, ll_file)
        if verbose:
            print(f"Running: {test_name}...", end=" ", flush=True)

        start = time.monotonic()
        warm_cycles, spill_count, error = run_llc(llc_path, ll_file, config, sched_only=sched_only, user_flags=user_flags)
        elapsed = time.monotonic() - start
        baseline_cycles = baseline.get(test_name)

        if error:
            passed = False
        elif baseline_cycles is None:
            # No baseline/target - pass (target of 0 or more means any result is acceptable)
            passed = True
        else:
            # Pass if cycles improved or stayed the same
            passed = warm_cycles <= baseline_cycles

        result = TestResult(
            name=test_name,
            warm_cycles=warm_cycles,
            baseline_cycles=baseline_cycles,
            passed=passed,
            error=error,
            vgpr_spill_count=spill_count,
        )
        results.append(result)

        if verbose:
            timing = f" [{elapsed:.2f}s]"
            if error:
                print(f"ERROR: {error}{timing}")
            elif baseline_cycles is None:
                if migration_target or sched_only:
                    print(f"NO TARGET ({warm_cycles} cycles){timing}")
                else:
                    print(f"NEW ({warm_cycles} cycles){timing}")
            elif passed:
                delta = result.delta
                if delta == 0:
                    print(f"PASS ({warm_cycles} cycles, unchanged){timing}")
                else:
                    print(f"PASS ({warm_cycles} cycles, {delta:+d} = {result.delta_percent:+.2f}%){timing}")
            else:
                print(f"FAIL ({warm_cycles} cycles, baseline {baseline_cycles}, +{result.delta} = +{result.delta_percent:.2f}%){timing}")

    return results


def print_summary(results: List[TestResult], migration_target: bool = False, sched_only: bool = False) -> None:
    """Print test summary."""
    passed = sum(1 for r in results if r.passed)
    failed = sum(1 for r in results if not r.passed)
    no_baseline = sum(1 for r in results if r.baseline_cycles is None and r.error is None)
    errors = sum(1 for r in results if r.error)

    print("\n" + "=" * 60)
    print(f"Results: {passed} passed, {failed} failed", end="")
    if no_baseline:
        label = "no target" if (migration_target or sched_only) else "new"
        print(f", {no_baseline} {label}", end="")
    if errors:
        print(f", {errors} errors", end="")
    print()

    if failed > 0:
        label = "target" if (migration_target or sched_only) else "baseline"
        print(f"\nFailed tests (exceeded {label}):")
        for r in results:
            if not r.passed and not r.error:
                print(f"  {r.name}: {r.warm_cycles} > {r.baseline_cycles} (+{r.delta} cycles, +{r.delta_percent:.2f}%)")

    if errors > 0:
        print("\nErrors:")
        for r in results:
            if r.error:
                print(f"  {r.name}: {r.error}")


def update_baseline(results: List[TestResult], existing_baseline: Dict[str, int], sched_only: bool = False, scoring: bool = False) -> None:
    """Update baseline with current results, preserving entries for corpora not being tested."""
    baseline = dict(existing_baseline)
    for r in results:
        if r.warm_cycles is not None:
            baseline[r.name] = r.warm_cycles
    save_baseline(baseline, sched_only=sched_only, scoring=scoring)
    baseline_name = _baseline_path(sched_only=sched_only, scoring=scoring).name
    updated = sum(1 for r in results if r.warm_cycles is not None)
    print(f"Updated {baseline_name} with {updated} entries ({len(baseline)} total).")


def save_spills(results: List[TestResult], existing_spills: List[str], corpus: Optional[str] = None, scoring: bool = False) -> None:
    """Write kernels with vgpr spills to spills.json, preserving entries for corpora not being tested."""
    tested_corpora = set(resolve_corpora(corpus))
    preserved = [s for s in existing_spills if s.split("/", 1)[0] not in tested_corpora]
    new_spills = sorted(r.name for r in results if r.vgpr_spill_count > 0)
    merged = sorted(preserved + new_spills)
    spills_file = SCORING_SPILLS_FILE if scoring else SPILLS_FILE
    with open(spills_file, "w") as f:
        json.dump(merged, f, indent=2)
        f.write("\n")
    print(f"Updated {spills_file.name} with {len(new_spills)} spilling kernels ({len(merged)} total).")


def llc_version(llc_path: Path) -> str:
    """Return a one-line description of the llc build for report provenance."""
    try:
        out = subprocess.run([str(llc_path), "--version"], capture_output=True, text=True, timeout=30).stdout
        ver = rev = ""
        for line in out.splitlines():
            s = line.strip()
            if s.startswith("LLVM version"):
                ver = s
            if "revision" in s.lower() or s.lower().startswith("git"):
                rev = s
        return " ".join(p for p in (ver, rev) if p) or "unknown"
    except Exception:
        return "unknown"


def measure_config(llc_path: Path, ll_file: Path, config: Config, user_flags: Optional[List[str]] = None) -> Tuple[Optional[int], Optional[str]]:
    """Measure warm cycles for one file under one config (full warm cycles, not sched-only)."""
    warm_cycles, _, error = run_llc(llc_path, ll_file, config, sched_only=False, user_flags=user_flags)
    return warm_cycles, error


def _pct(new: Optional[int], base: Optional[int]) -> Optional[float]:
    if new is None or base is None or base <= 0:
        return None
    return (new - base) / base * 100.0


def _cell(v: Optional[int]) -> str:
    return str(v) if v is not None else "ERR"


def _pct_cell(p: Optional[float]) -> str:
    if p is None:
        return "-"
    return f"{p:+.1f}%"


def _report_file_for_corpus(corpus_name: Optional[str]) -> Path:
    """Return the report file path for a given corpus or the combined report."""
    if corpus_name is None:
        return REPORT_FILE
    return SCRIPT_DIR / f"PERF_REPORT_{corpus_name}.md"


def _geomean_pct(ratios: List[float]) -> Optional[float]:
    if not ratios:
        return None
    g = math.exp(sum(math.log(r) for r in ratios) / len(ratios))
    return (g - 1.0) * 100.0


def _median_pct(ratios: List[float]) -> Optional[float]:
    if not ratios:
        return None
    s = sorted(ratios)
    n = len(s)
    m = s[n // 2] if n % 2 else (s[n // 2 - 1] + s[n // 2]) / 2
    return (m - 1.0) * 100.0


def _write_report(report_file: Path, corpus_name: str, on_config: Config,
                  rows_by_source: "OrderedDict[str, list]", on_ratios: List[float],
                  llc_ver: str, cmd_suffix: str) -> None:
    """Write a single corpus perf report."""
    on_key = on_config.key
    on_label = on_config.label

    lines = []
    lines.append("# AMDGPU CoExec Scheduler Perf Report")
    lines.append("")
    lines.append(f"Corpus: {corpus_name}.")
    lines.append("")
    lines.append("Warm cycle counts of the innermost hot loop for each corpus kernel, "
                 "measured by the AMDGPU static simulator, comparing the CoExec scheduler "
                 f"off versus {on_label.lower()}.")
    lines.append("")
    lines.append(f"- llc: `{llc_ver}`")
    lines.append(f"- Generated by: `perf_test.py --report{cmd_suffix}`")
    lines.append("")
    lines.append(f"Lower is better. The `Δ` column is relative to **Off** (negative = faster).")
    lines.append("")
    lines.append("## Configurations")
    lines.append("")
    lines.append(f"- **Base** (shared by all): `{' '.join(BASE_FLAGS)}`")
    lines.append(f"- **Off**: base only, default scheduler.")
    if on_config.use_note_flags:
        lines.append(f"- **{on_label}**: base + `{' '.join(COEXEC_FLAGS)}` + the per-test flags "
                     f"from each kernel's `note.txt` Flags section.")
    else:
        lines.append(f"- **{on_label}**: base + `{' '.join(COEXEC_FLAGS)}`.")
    lines.append("")

    for source, rows in rows_by_source.items():
        lines.append(f"## {source}")
        lines.append("")
        lines.append(f"| Kernel | Off | {on_label} | Δ |")
        lines.append("|---|---:|---:|---:|")
        for kernel, cyc in rows:
            lines.append(
                f"| {kernel} | {_cell(cyc.get('off'))} | {_cell(cyc.get(on_key))} | "
                f"{_pct_cell(_pct(cyc.get(on_key), cyc.get('off')))} |"
            )
        lines.append("")

    lines.append("## Summary")
    lines.append("")
    total = sum(len(r) for r in rows_by_source.values())
    improved = sum(1 for r in on_ratios if r < 1.0)
    regressed = sum(1 for r in on_ratios if r > 1.0)
    unchanged = sum(1 for r in on_ratios if r == 1.0)
    g = _geomean_pct(on_ratios)
    m = _median_pct(on_ratios)
    lines.append(f"- Kernels measured: {total}")
    lines.append(f"- {on_label} vs Off: {improved} faster, {regressed} slower, {unchanged} unchanged")
    if g is not None:
        lines.append(f"- Geomean Δ {on_label} vs Off: {g:+.1f}%")
    if m is not None:
        lines.append(f"- Median Δ {on_label} vs Off: {m:+.1f}%")
    lines.append("")
    lines.append("Geometric mean is used to average per-kernel ratios; it is not skewed "
                 "by a single large outlier the way an arithmetic mean of percentages is.")
    lines.append("")

    report_file.write_text("\n".join(lines) + "\n")
    print(f"  Wrote {report_file} ({total} kernels" +
          (f", geomean {on_label} vs Off {g:+.1f}%)" if g is not None else ")"))


CORPUS_ON_CONFIG = {
    CORPUS_BASIC: CONFIG_TUNED,
    CORPUS_MLKERNELCORPUS: CONFIG_ON,
}


def generate_report(verbose: bool = False, user_flags: Optional[List[str]] = None, corpus: Optional[str] = None, scoring: bool = False) -> int:
    """Run every corpus file under Off / On(+tuned) and write perf report(s).

    --report              -> runs all corpora, writes PERF_REPORT.md
    --report --corpus X   -> runs corpus X, writes PERF_REPORT_X.md
    --report --scoring    -> runs all corpora with scoring config, writes PERF_REPORT_SCORING.md
    """
    llc_path = get_llc_path()
    corpora = resolve_corpora(corpus)
    llc_ver = llc_version(llc_path)

    corpus_label = ", ".join(corpora)
    mode_label = " (scoring)" if scoring else ""
    print(f"Generating perf report{mode_label} (corpora: {corpus_label})...")
    print(f"LLC: {llc_path}")
    print()

    from collections import OrderedDict

    # Collect measurements grouped by corpus, then by source.
    # corpus_data[corpus_name] = (rows_by_source, on_ratios)
    corpus_data: Dict[str, Tuple["OrderedDict[str, list]", List[float]]] = {}

    for c in corpora:
        test_files = find_test_files(corpus=c)
        if not test_files:
            print(f"  No test files found for corpus {c}, skipping.")
            continue

        if scoring:
            on_config = CONFIG_SCORING
        else:
            on_config = CORPUS_ON_CONFIG[c]
        on_key = on_config.key
        report_configs = [CONFIG_OFF, on_config]

        rows_by_source: "OrderedDict[str, list]" = OrderedDict()
        on_ratios: List[float] = []

        for corpus_name, ll_file in test_files:
            test_name = get_test_name(corpus_name, ll_file)
            # Source is the subdirectory within the corpus (e.g. "AAI", "gluon")
            rel = ll_file.relative_to(CORPUS_DIRS[corpus_name])
            source = rel.parts[0]
            kernel = str(rel.with_suffix(""))
            # Strip leading source dir from kernel for display
            kernel = "/".join(rel.parts[1:])
            kernel = str(Path(kernel).with_suffix(""))

            cycles = {}
            for cfg in report_configs:
                if verbose:
                    print(f"  {test_name} [{cfg.label}]...", end=" ", flush=True)
                cyc, err = measure_config(llc_path, ll_file, cfg, user_flags=user_flags)
                cycles[cfg.key] = cyc
                if verbose:
                    print(f"{cyc if cyc is not None else 'ERR: ' + (err or '')}")
            rows_by_source.setdefault(source, []).append((kernel, cycles))
            off = cycles.get("off")
            if off and off > 0 and cycles.get(on_key):
                on_ratios.append(cycles[on_key] / off)

        corpus_data[c] = (rows_by_source, on_ratios)

    if not corpus_data:
        print("No test files found!")
        return 1

    if corpus is not None:
        # Single corpus: write PERF_REPORT_<corpus>.md
        c = corpus
        rows_by_source, on_ratios = corpus_data[c]
        if scoring:
            report_file = SCORING_REPORT_FILE
            on_config = CONFIG_SCORING
        else:
            report_file = _report_file_for_corpus(c)
            on_config = CORPUS_ON_CONFIG[c]
        _write_report(report_file, c, on_config, rows_by_source, on_ratios,
                      llc_ver, f" --corpus {c}" + (" --scoring" if scoring else ""))
    else:
        # All corpora: write combined report
        report_file = SCORING_REPORT_FILE if scoring else REPORT_FILE
        lines = []
        lines.append("# AMDGPU CoExec Scheduler Perf Report")
        lines.append("")
        lines.append(f"Corpora: {', '.join(corpora)}.")
        lines.append("")
        lines.append("Warm cycle counts of the innermost hot loop for each corpus kernel, "
                     "measured by the AMDGPU static simulator, comparing the CoExec scheduler "
                     "off versus on.")
        lines.append("")
        lines.append(f"- llc: `{llc_ver}`")
        lines.append(f"- Generated by: `perf_test.py --report`")
        lines.append("")
        lines.append(f"Lower is better. The `Δ` column is relative to **Off** (negative = faster).")
        lines.append("")
        lines.append("## Configurations")
        lines.append("")
        lines.append(f"- **Base** (shared by all): `{' '.join(BASE_FLAGS)}`")
        lines.append(f"- **Off**: base only, default scheduler.")
        lines.append(f"- **On+tuned** (basic): base + `{' '.join(COEXEC_FLAGS)}` + the per-test flags "
                     f"from each kernel's `note.txt` Flags section.")
        lines.append(f"- **On** (mlkernelcorpus): base + `{' '.join(COEXEC_FLAGS)}`.")
        lines.append("")

        all_on_ratios: List[float] = []
        total_kernels = 0

        for c in corpora:
            if c not in corpus_data:
                continue
            rows_by_source, on_ratios = corpus_data[c]
            on_config = CONFIG_SCORING if scoring else CORPUS_ON_CONFIG[c]
            on_key = on_config.key
            on_label = on_config.label
            all_on_ratios.extend(on_ratios)

            lines.append(f"# {c}")
            lines.append("")

            for source, rows in rows_by_source.items():
                lines.append(f"## {source}")
                lines.append("")
                lines.append(f"| Kernel | Off | {on_label} | Δ |")
                lines.append("|---|---:|---:|---:|")
                for kernel, cyc in rows:
                    lines.append(
                        f"| {kernel} | {_cell(cyc.get('off'))} | {_cell(cyc.get(on_key))} | "
                        f"{_pct_cell(_pct(cyc.get(on_key), cyc.get('off')))} |"
                    )
                lines.append("")
                total_kernels += len(rows)

            # Per-corpus summary
            corpus_total = sum(len(r) for r in rows_by_source.values())
            improved = sum(1 for r in on_ratios if r < 1.0)
            regressed = sum(1 for r in on_ratios if r > 1.0)
            unchanged = sum(1 for r in on_ratios if r == 1.0)
            g = _geomean_pct(on_ratios)
            m = _median_pct(on_ratios)
            lines.append(f"### {c} Summary")
            lines.append("")
            lines.append(f"- Kernels measured: {corpus_total}")
            lines.append(f"- {on_label} vs Off: {improved} faster, {regressed} slower, {unchanged} unchanged")
            if g is not None:
                lines.append(f"- Geomean Δ {on_label} vs Off: {g:+.1f}%")
            if m is not None:
                lines.append(f"- Median Δ {on_label} vs Off: {m:+.1f}%")
            lines.append("")

        # Overall summary
        g = _geomean_pct(all_on_ratios)
        m = _median_pct(all_on_ratios)
        lines.append("## Overall Summary")
        lines.append("")
        lines.append(f"- Total kernels measured: {total_kernels}")
        if g is not None:
            lines.append(f"- Geomean Δ On vs Off: {g:+.1f}%")
        if m is not None:
            lines.append(f"- Median Δ On vs Off: {m:+.1f}%")
        lines.append("")
        lines.append("Geometric mean is used to average per-kernel ratios; it is not skewed "
                     "by a single large outlier the way an arithmetic mean of percentages is.")
        lines.append("")

        report_file.write_text("\n".join(lines) + "\n")
        print(f"\nWrote {report_file} ({total_kernels} kernels" +
              (f", geomean On vs Off {g:+.1f}%)" if g is not None else ")"))

        for c in corpora:
            if c not in corpus_data:
                continue
            rows_by_source, on_ratios = corpus_data[c]
            on_config = CONFIG_SCORING if scoring else CORPUS_ON_CONFIG[c]
            per_corpus_file = SCORING_REPORT_FILE if scoring else _report_file_for_corpus(c)
            _write_report(per_corpus_file, c, on_config, rows_by_source,
                          on_ratios, llc_ver, f" --corpus {c}" + (" --scoring" if scoring else ""))

    return 0


def main():
    parser = argparse.ArgumentParser(description="Run performance regression tests")
    parser.add_argument("--corpus", choices=[CORPUS_BASIC, CORPUS_MLKERNELCORPUS],
                        default=None,
                        help="Run only the specified corpus (default: all corpora)")
    parser.add_argument("--update", action="store_true",
                        help="Update baseline with current results")
    parser.add_argument("--update-on-pass", action="store_true",
                        help="Update baseline only if all tests pass")
    parser.add_argument("--verbose", "-v", action="store_true",
                        help="Show detailed output for each test")
    parser.add_argument("--list", action="store_true",
                        help="List all test files without running")
    parser.add_argument("--migration-target", action="store_true",
                        help="Use warm cycles from note.txt files as baseline instead of baseline.json")
    parser.add_argument("--sched-only", action="store_true",
                        help="Use Sched Perf entries from note.txt and add --amdgpu-static-sim-measure-sched=1 to llc")
    parser.add_argument("--llc-flag", action="append", default=[], metavar="FLAG",
                        dest="llc_flags",
                        help="Extra llc flag applied to every kernel run (repeatable).")
    parser.add_argument("--report", action="store_true",
                        help="Run Off/On(+tuned) for every kernel and write PERF_REPORT.md")
    parser.add_argument("--scoring", action="store_true",
                        help="Use weighted cost model with best known weights")
    args = parser.parse_args()

    if args.migration_target and args.corpus == CORPUS_MLKERNELCORPUS:
        print("Error: --migration-target is not supported with --corpus mlkernelcorpus (no note.txt files)")
        return 1

    if args.migration_target and args.corpus is None:
        # migration-target only has data for basic corpus
        args.corpus = CORPUS_BASIC

    if args.list:
        for corpus_name, f in find_test_files(corpus=args.corpus):
            print(get_test_name(corpus_name, f))
        return 0

    if args.report:
        return generate_report(verbose=args.verbose, user_flags=args.llc_flags, corpus=args.corpus, scoring=args.scoring)

    corpora = resolve_corpora(args.corpus)
    corpus_label = ", ".join(corpora)
    print(f"Running performance tests (corpora: {corpus_label})...")
    print(f"LLC: {get_llc_path()}")
    if args.llc_flags:
        print(f"Extra llc flags: {' '.join(args.llc_flags)}")

    # --update updates both baselines, ignoring --sched-only
    if args.update or args.update_on_pass:
        existing_baseline = load_baseline(sched_only=False, scoring=args.scoring)
        existing_sched_baseline = load_baseline(sched_only=True, scoring=args.scoring)
        spills_file = SCORING_SPILLS_FILE if args.scoring else SPILLS_FILE
        existing_spills = []
        if spills_file.exists():
            with open(spills_file) as f:
                existing_spills = json.load(f)

        baseline_file = _baseline_path(sched_only=False, scoring=args.scoring)
        print(f"Baseline: {baseline_file}")
        print()
        results = run_tests(verbose=args.verbose, migration_target=args.migration_target, sched_only=False, user_flags=args.llc_flags, corpus=args.corpus, scoring=args.scoring)
        print_summary(results, migration_target=args.migration_target, sched_only=False)
        all_passed = all(r.passed for r in results)

        print(f"\nRunning sched-only tests...")
        sched_baseline_file = _baseline_path(sched_only=True, scoring=args.scoring)
        print(f"Baseline: {sched_baseline_file}")
        print(f"Mode: sched-only (--amdgpu-static-sim-measure-sched=1)")
        print()
        sched_results = run_tests(verbose=args.verbose, migration_target=args.migration_target, sched_only=True, user_flags=args.llc_flags, corpus=args.corpus, scoring=args.scoring)
        print_summary(sched_results, migration_target=args.migration_target, sched_only=True)
        sched_all_passed = all(r.passed for r in sched_results)

        if args.update:
            update_baseline(results, existing_baseline, sched_only=False, scoring=args.scoring)
            update_baseline(sched_results, existing_sched_baseline, sched_only=True, scoring=args.scoring)
            save_spills(results, existing_spills, corpus=args.corpus, scoring=args.scoring)
        elif args.update_on_pass and all_passed and sched_all_passed:
            update_baseline(results, existing_baseline, sched_only=False, scoring=args.scoring)
            update_baseline(sched_results, existing_sched_baseline, sched_only=True, scoring=args.scoring)
            save_spills(results, existing_spills, corpus=args.corpus, scoring=args.scoring)

        return 0 if (all_passed and sched_all_passed) else 1

    # Normal run (not updating)
    if args.sched_only:
        if args.migration_target:
            print(f"Baseline: Sched Perf targets from note.txt files")
        else:
            print(f"Baseline: {_baseline_path(sched_only=True, scoring=args.scoring)}")
        print(f"Mode: sched-only (--amdgpu-static-sim-measure-sched=1)")
    elif args.migration_target:
        print(f"Baseline: migration targets from note.txt files")
    else:
        print(f"Baseline: {_baseline_path(sched_only=False, scoring=args.scoring)}")
    if args.scoring:
        print(f"Mode: scoring (weighted cost model)")
    print()

    results = run_tests(verbose=args.verbose, migration_target=args.migration_target, sched_only=args.sched_only, user_flags=args.llc_flags, corpus=args.corpus, scoring=args.scoring)
    print_summary(results, migration_target=args.migration_target, sched_only=args.sched_only)

    all_passed = all(r.passed for r in results)

    return 0 if all_passed else 1


if __name__ == "__main__":
    sys.exit(main())
