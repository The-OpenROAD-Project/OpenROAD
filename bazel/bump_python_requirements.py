#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
"""Bump Bazel Python requirement pins past a cooldown and recompile lockfiles.

Dependabot treats bazel/requirements_lock_3_13.txt as a flat requirements file
because its filename and Bazel compile header differ from requirements.in, so
it upgrades constrained transitive pins directly and breaks Bazel tests.

This script replaces Dependabot for /bazel:
1. Scans pinned packages in bazel/requirements.in and bazel/requirements_black.in
   against PyPI JSON metadata, keeping only stable releases uploaded at least
   --cooldown-days ago and skipping pins annotated with `# deps-bump: hold`.
2. By default, applies routine caret-compatible upgrades (same major for >=1.0,
   same minor for 0.x) and reports newer major releases for manual review.
3. Recompiles //bazel:requirements.update and //bazel:requirements_black.update
   with pip's `--uploaded-prior-to` cutoff so transitive pins obey the same
   cooldown, then runs `bazelisk mod deps --lockfile_mode=update`.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import datetime as dt
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import urllib.request

DEFAULT_COOLDOWN_DAYS = 7
PYPI_JSON_URL = "https://pypi.org/pypi/{name}/json"

PIN_RE = re.compile(
    r"^(?P<prefix>\s*)(?P<name>[A-Za-z0-9][A-Za-z0-9._-]*)==(?P<version>[^\s#\\]+)(?P<suffix>.*)$"
)
HOLD_RE = re.compile(
    r"#\s*deps-bump:\s*hold(?:\s*\((?P<reason>[^)]*)\)|\s*:\s*(?P<reason2>.+))?\s*$"
)
STABLE_VERSION_RE = re.compile(r"^\d+(?:\.\d+)*$")

REQUIREMENT_PAIRS = (
    (
        "bazel/requirements.in",
        "bazel/requirements_lock_3_13.txt",
        "//bazel:requirements.update",
    ),
    (
        "bazel/requirements_black.in",
        "bazel/requirements_black_lock_3_13.txt",
        "//bazel:requirements_black.update",
    ),
)


@dataclass(frozen=True)
class Pin:
    line_index: int
    name: str
    version: str
    held: bool = False
    hold_reason: str = ""


@dataclass(frozen=True)
class BumpPlan:
    bumped: list[tuple[str, str, str]]
    held: list[tuple[str, str, str]]
    skipped_majors: list[tuple[str, str, str]]
    skipped_conflicts: list[tuple[str, str, str]] = ()


@dataclass(frozen=True)
class LockDiff:
    added: list[tuple[str, str]]
    updated: list[tuple[str, str, str]]
    removed: list[tuple[str, str]]

    @property
    def is_empty(self) -> bool:
        return not (self.added or self.updated or self.removed)


def parse_version(text: str) -> tuple[int, ...] | None:
    """Return a comparable integer tuple for stable PEP 440 final versions."""
    if not STABLE_VERSION_RE.fullmatch(text):
        return None
    return tuple(int(part) for part in text.split("."))


def _pad_version(ver: tuple[int, ...], width: int) -> tuple[int, ...]:
    return ver + (0,) * (width - len(ver))


def _compare_versions(a: tuple[int, ...], b: tuple[int, ...]) -> int:
    width = max(len(a), len(b))
    pa = _pad_version(a, width)
    pb = _pad_version(b, width)
    return (pa > pb) - (pa < pb)


def is_routine_upgrade(current: tuple[int, ...], candidate: tuple[int, ...]) -> bool:
    """Caret semantics: same major for >=1.0, same minor for 0.x."""
    if _compare_versions(candidate, current) <= 0:
        return False
    cur = _pad_version(current, 2)
    cand = _pad_version(candidate, 2)
    if cur[0] == 0:
        return cand[0] == 0 and cand[1] == cur[1]
    return cand[0] == cur[0]


def _parse_iso_utc(raw: str) -> dt.datetime | None:
    if not raw:
        return None
    text = raw[:-1] + "+00:00" if raw.endswith("Z") else raw
    try:
        parsed = dt.datetime.fromisoformat(text)
    except ValueError:
        return None
    if parsed.tzinfo is None:
        return parsed.replace(tzinfo=dt.timezone.utc)
    return parsed.astimezone(dt.timezone.utc)


def release_upload_time(files: list[dict]) -> dt.datetime | None:
    """Return earliest non-yanked upload timestamp for a PyPI release."""
    timestamps: list[dt.datetime] = []
    for entry in files:
        if entry.get("yanked"):
            continue
        raw = entry.get("upload_time_iso_8601") or ""
        ts = _parse_iso_utc(raw)
        if ts is not None:
            timestamps.append(ts)
    return min(timestamps) if timestamps else None


def select_upgrade(
    current_version: str,
    releases: dict[str, list[dict]],
    cutoff: dt.datetime,
    *,
    allow_major: bool = False,
) -> tuple[str | None, str | None]:
    """Select the newest eligible version past cutoff.

    Returns (selected_version, skipped_major_version).
    """
    current_tuple = parse_version(current_version)
    if current_tuple is None:
        return None, None

    eligible: list[tuple[tuple[int, ...], str]] = []
    for ver_str, files in releases.items():
        ver_tuple = parse_version(ver_str)
        if ver_tuple is None or _compare_versions(ver_tuple, current_tuple) <= 0:
            continue
        uploaded = release_upload_time(files)
        if uploaded is None or uploaded > cutoff:
            continue
        eligible.append((ver_tuple, ver_str))

    if not eligible:
        return None, None

    eligible.sort(key=lambda item: _pad_version(item[0], 4))
    if allow_major:
        return eligible[-1][1], None

    routine = [item for item in eligible if is_routine_upgrade(current_tuple, item[0])]
    major = [
        item for item in eligible if not is_routine_upgrade(current_tuple, item[0])
    ]
    selected = routine[-1][1] if routine else None
    skipped_major = major[-1][1] if major else None
    return selected, skipped_major


def parse_requirements_in(text: str) -> list[Pin]:
    """Parse direct `name==version` pins and `# deps-bump: hold` annotations."""
    pins: list[Pin] = []
    pending_hold: str | None = None
    for idx, line in enumerate(text.splitlines()):
        stripped = line.strip()
        if not stripped:
            pending_hold = None
            continue
        if stripped.startswith("#"):
            hold_match = HOLD_RE.search(stripped)
            if hold_match:
                reason = (
                    hold_match.group("reason") or hold_match.group("reason2") or ""
                ).strip()
                pending_hold = reason or "held"
            continue
        pin_match = PIN_RE.match(line)
        if not pin_match:
            pending_hold = None
            continue
        inline_hold = HOLD_RE.search(pin_match.group("suffix"))
        held = pending_hold is not None or inline_hold is not None
        reason = pending_hold or ""
        if inline_hold and not reason:
            reason = (
                inline_hold.group("reason") or inline_hold.group("reason2") or "held"
            ).strip()
        pins.append(
            Pin(
                line_index=idx,
                name=pin_match.group("name"),
                version=pin_match.group("version"),
                held=held,
                hold_reason=reason,
            )
        )
        pending_hold = None
    return pins


def fetch_pypi_releases(name: str) -> dict[str, list[dict]]:
    url = PYPI_JSON_URL.format(name=name)
    req = urllib.request.Request(
        url, headers={"User-Agent": "openroad-bazel-python-deps-bump"}
    )
    with urllib.request.urlopen(req, timeout=30) as resp:
        payload = json.loads(resp.read().decode("utf-8"))
    return payload.get("releases", {})


def bump_requirements_text(
    text: str,
    cutoff: dt.datetime,
    *,
    fetcher=fetch_pypi_releases,
    allow_major: bool = False,
) -> tuple[str, BumpPlan]:
    """Compute and apply eligible bumps to a requirements.in file's text."""
    trailing_newline = text.endswith("\n")
    lines = text.splitlines()
    pins = parse_requirements_in(text)

    bumped: list[tuple[str, str, str]] = []
    held: list[tuple[str, str, str]] = []
    skipped_majors: list[tuple[str, str, str]] = []

    for pin in pins:
        if pin.held:
            held.append((pin.name, pin.version, pin.hold_reason))
            continue
        releases = fetcher(pin.name)
        selected, skipped = select_upgrade(
            pin.version, releases, cutoff, allow_major=allow_major
        )
        if skipped is not None:
            skipped_majors.append((pin.name, pin.version, skipped))
        if selected is not None:
            match = PIN_RE.match(lines[pin.line_index])
            assert match is not None
            lines[pin.line_index] = (
                f"{match.group('prefix')}{pin.name}=={selected}{match.group('suffix')}"
            )
            bumped.append((pin.name, pin.version, selected))

    updated = "\n".join(lines) + ("\n" if trailing_newline else "")
    return updated, BumpPlan(bumped=bumped, held=held, skipped_majors=skipped_majors)


def parse_lockfile(text: str) -> dict[str, str]:
    """Extract normalized package -> version pairs from a pip-compile lockfile."""
    pkgs: dict[str, str] = {}
    for line in text.splitlines():
        if not line or line[0].isspace() or line.startswith("#"):
            continue
        match = PIN_RE.match(line)
        if match:
            pkgs[match.group("name").lower()] = match.group("version")
    return pkgs


def diff_lockfiles(before: str, after: str) -> LockDiff:
    old = parse_lockfile(before)
    new = parse_lockfile(after)
    added = [(k, new[k]) for k in sorted(new.keys() - old.keys())]
    removed = [(k, old[k]) for k in sorted(old.keys() - new.keys())]
    updated = [
        (k, old[k], new[k]) for k in sorted(old.keys() & new.keys()) if old[k] != new[k]
    ]
    return LockDiff(added=added, updated=updated, removed=removed)


def apply_pin_updates(text: str, updates: dict[str, str]) -> str:
    """Apply explicit {package_name: new_version} pin updates preserving formatting."""
    trailing_newline = text.endswith("\n")
    lines = text.splitlines()
    for pin in parse_requirements_in(text):
        new_ver = updates.get(pin.name)
        if new_ver is None:
            continue
        match = PIN_RE.match(lines[pin.line_index])
        assert match is not None
        lines[pin.line_index] = (
            f"{match.group('prefix')}{pin.name}=={new_ver}{match.group('suffix')}"
        )
    return "\n".join(lines) + ("\n" if trailing_newline else "")


def resolve_compatible_bumps(
    orig_text: str,
    candidate_bumps: list[tuple[str, str, str]],
    can_compile,
) -> tuple[str, list[tuple[str, str, str]], list[tuple[str, str, str]]]:
    """Filter candidate direct bumps against a lock compiler check.

    Fast path tests all bumps together. When combined resolution fails, falls
    back to testing each bump incrementally against the accepted set so
    constraint-incompatible upgrades (for example extensions requiring a newer
    pinned major) do not block compatible updates.
    """
    if not candidate_bumps:
        return orig_text, [], []

    all_updates = {name: new_v for name, _old_v, new_v in candidate_bumps}
    combined_text = apply_pin_updates(orig_text, all_updates)
    if can_compile(combined_text):
        return combined_text, list(candidate_bumps), []

    accepted_updates: dict[str, str] = {}
    accepted: list[tuple[str, str, str]] = []
    conflicts: list[tuple[str, str, str]] = []
    for name, old_v, new_v in candidate_bumps:
        trial_updates = dict(accepted_updates)
        trial_updates[name] = new_v
        trial_text = apply_pin_updates(orig_text, trial_updates)
        if can_compile(trial_text):
            accepted_updates[name] = new_v
            accepted.append((name, old_v, new_v))
        else:
            conflicts.append((name, old_v, new_v))

    final_text = apply_pin_updates(orig_text, accepted_updates)
    return final_text, accepted, conflicts


def format_pr_body(
    *,
    cutoff: dt.datetime,
    direct_bumps: list[tuple[str, str, str, str]],
    lock_diffs: dict[str, LockDiff],
    skipped_majors: list[tuple[str, str, str]],
    held: list[tuple[str, str, str]],
    skipped_conflicts: list[tuple[str, str, str]] = (),
) -> str:
    cutoff_str = cutoff.astimezone(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    lines = [
        "Automated weekly update of Bazel Python requirements lockfiles.",
        "",
        f"Minimum release age cutoff (UTC): `{cutoff_str}`.",
        "",
    ]

    if direct_bumps:
        lines.extend(
            [
                "### Direct pin updates",
                "",
                "| File | Package | From | To |",
                "| --- | --- | --- | --- |",
            ]
        )
        for path, name, old_v, new_v in direct_bumps:
            lines.append(f"| `{path}` | `{name}` | `{old_v}` | `{new_v}` |")
        lines.append("")

    for lock_path, diff in lock_diffs.items():
        if diff.is_empty:
            continue
        lines.extend(
            [
                f"### Lockfile changes (`{lock_path}`)",
                "",
                "| Package | Change |",
                "| --- | --- |",
            ]
        )
        for name, old_v, new_v in diff.updated:
            lines.append(f"| `{name}` | `{old_v}` -> `{new_v}` |")
        for name, new_v in diff.added:
            lines.append(f"| `{name}` | added `{new_v}` |")
        for name, old_v in diff.removed:
            lines.append(f"| `{name}` | removed `{old_v}` |")
        lines.append("")

    if skipped_majors:
        lines.extend(
            [
                "### Major updates skipped (manual review)",
                "",
                "| Package | Current | Latest past cooldown |",
                "| --- | --- | --- |",
            ]
        )
        for name, old_v, new_v in skipped_majors:
            lines.append(f"| `{name}` | `{old_v}` | `{new_v}` |")
        lines.append("")

    if skipped_conflicts:
        lines.extend(
            [
                "### Updates skipped due to dependency constraints",
                "",
                "| Package | Current | Candidate |",
                "| --- | --- | --- |",
            ]
        )
        for name, old_v, new_v in skipped_conflicts:
            lines.append(f"| `{name}` | `{old_v}` | `{new_v}` |")
        lines.append("")

    if held:
        lines.extend(
            [
                "### Held pins",
                "",
                "| Package | Version | Reason |",
                "| --- | --- | --- |",
            ]
        )
        for name, ver, reason in held:
            lines.append(f"| `{name}` | `{ver}` | {reason} |")
        lines.append("")

    return "\n".join(lines).rstrip() + "\n"


def _write_github_output(values: dict[str, str]) -> None:
    out_path = os.environ.get("GITHUB_OUTPUT")
    if not out_path:
        return
    with open(out_path, "a", encoding="utf-8") as fh:
        for key, val in values.items():
            fh.write(f"{key}={val}\n")


def _run_compile(bazel: str, target: str, pip_args: str, *, dry_run: bool) -> bool:
    cmd = [bazel, "run", target, "--", "--upgrade", f"--pip-args={pip_args}"]
    if dry_run:
        cmd.append("--dry-run")
    res = subprocess.run(cmd, check=False)
    return res.returncode == 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--cooldown-days",
        type=int,
        default=DEFAULT_COOLDOWN_DAYS,
        help="Minimum release age in days (default: 7).",
    )
    parser.add_argument(
        "--allow-major",
        action="store_true",
        help="Also apply major version bumps past the cooldown.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Print planned direct bumps without editing files or running Bazel.",
    )
    parser.add_argument(
        "--skip-compile",
        action="store_true",
        help="Update .in files only without running Bazel lockfile updates.",
    )
    parser.add_argument(
        "--bazel",
        default="bazelisk",
        help="Bazel executable to run (default: bazelisk).",
    )
    parser.add_argument(
        "--body-out",
        type=Path,
        help="Write the Markdown PR body to this path.",
    )
    args = parser.parse_args(argv)

    repo_root = Path.cwd()
    cutoff = dt.datetime.now(dt.timezone.utc) - dt.timedelta(days=args.cooldown_days)
    cutoff_iso = cutoff.strftime("%Y-%m-%dT%H:%M:%SZ")
    pip_args = f"--uploaded-prior-to={cutoff_iso}"

    direct_bumps: list[tuple[str, str, str, str]] = []
    skipped_majors: list[tuple[str, str, str]] = []
    skipped_conflicts: list[tuple[str, str, str]] = []
    held: list[tuple[str, str, str]] = []
    lock_diffs: dict[str, LockDiff] = {}

    for in_rel, lock_rel, target in REQUIREMENT_PAIRS:
        in_path = repo_root / in_rel
        lock_path = repo_root / lock_rel
        before_lock = lock_path.read_text(encoding="utf-8")
        orig_text = in_path.read_text(encoding="utf-8")
        new_text, plan = bump_requirements_text(
            orig_text, cutoff, allow_major=args.allow_major
        )
        skipped_majors.extend(plan.skipped_majors)
        held.extend(plan.held)

        if args.dry_run:
            for name, old_v, new_v in plan.bumped:
                direct_bumps.append((in_rel, name, old_v, new_v))
            continue

        if args.skip_compile:
            if new_text != orig_text:
                in_path.write_text(new_text, encoding="utf-8")
            for name, old_v, new_v in plan.bumped:
                direct_bumps.append((in_rel, name, old_v, new_v))
            continue

        def try_compile(candidate_text: str) -> bool:
            in_path.write_text(candidate_text, encoding="utf-8")
            return _run_compile(args.bazel, target, pip_args, dry_run=True)

        final_text, accepted, conflicts = resolve_compatible_bumps(
            orig_text, plan.bumped, try_compile
        )
        in_path.write_text(final_text, encoding="utf-8")
        for name, old_v, new_v in accepted:
            direct_bumps.append((in_rel, name, old_v, new_v))
        skipped_conflicts.extend(conflicts)

        if not _run_compile(args.bazel, target, pip_args, dry_run=False):
            in_path.write_text(orig_text, encoding="utf-8")
            raise RuntimeError(f"Failed to compile {target}")

        after_lock = lock_path.read_text(encoding="utf-8")
        lock_diffs[lock_rel] = diff_lockfiles(before_lock, after_lock)

    if not args.dry_run and not args.skip_compile:
        subprocess.run(
            [args.bazel, "mod", "deps", "--lockfile_mode=update"],
            check=True,
        )

    body = format_pr_body(
        cutoff=cutoff,
        direct_bumps=direct_bumps,
        lock_diffs=lock_diffs,
        skipped_majors=skipped_majors,
        held=held,
        skipped_conflicts=skipped_conflicts,
    )
    if args.body_out:
        args.body_out.parent.mkdir(parents=True, exist_ok=True)
        args.body_out.write_text(body, encoding="utf-8")
    else:
        sys.stdout.write(body)

    changed = bool(direct_bumps) or any(not d.is_empty for d in lock_diffs.values())
    title = "build(deps): update Bazel Python requirements lockfiles"
    _write_github_output({"changed": "true" if changed else "false", "title": title})
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
