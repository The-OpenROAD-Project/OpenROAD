#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors
"""Update Bazel Python requirement pins past a cooldown and recompile lockfiles.

Workflow for each requirements pair (`bazel/requirements.in` and
`bazel/requirements_black.in`):
1. Temporarily loosen unheld `name==version` pins to caret ranges (or `>=` with
   `--allow-major`), leaving pins annotated with `# deps-bump: hold` pinned.
2. Run `//bazel:requirements*.update -- --upgrade --pip-args=--uploaded-prior-to=<cutoff>`
   so pip's backtracking resolver selects the newest compatible direct and
   transitive versions past the cooldown.
3. Write the resolved direct versions back as exact `==` pins.
4. Run `//bazel:requirements*.update` once more without `--upgrade` or
   `--uploaded-prior-to` so every locked version gets its complete hash set for
   `//bazel:requirements*.test`.
5. Run `bazel mod deps --lockfile_mode=update`.
"""

from __future__ import annotations

import argparse
from collections.abc import Sequence
from dataclasses import dataclass
import datetime as dt
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

DEFAULT_COOLDOWN_DAYS = 7

PIN_RE = re.compile(
    r"^(?P<prefix>\s*)(?P<name>[A-Za-z0-9][A-Za-z0-9._-]*)==(?P<version>[^\s#\\]+)(?P<suffix>.*)$"
)
HOLD_RE = re.compile(
    r"#\s*deps-bump:\s*hold\b(?:\s*(?:\((?P<paren>[^)]*)\)|:?\s*(?P<rest>.*)))?$"
)
SIMPLE_VERSION_RE = re.compile(r"^\d+(?:\.\d+)*$")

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

MANAGED_FILES = (
    "bazel/requirements.in",
    "bazel/requirements_lock_3_13.txt",
    "bazel/requirements_black.in",
    "bazel/requirements_black_lock_3_13.txt",
    "MODULE.bazel.lock",
)


@dataclass(frozen=True)
class Pin:
    line_index: int
    name: str
    version: str
    held: bool = False
    hold_reason: str = ""


@dataclass(frozen=True)
class LockDiff:
    added: list[tuple[str, str]]
    updated: list[tuple[str, str, str]]
    removed: list[tuple[str, str]]

    @property
    def is_empty(self) -> bool:
        return not (self.added or self.updated or self.removed)


@dataclass(frozen=True)
class CommandResult:
    returncode: int
    output: str = ""


def normalize_name(name: str) -> str:
    """PEP 503 package name normalization."""
    return re.sub(r"[-_.]+", "-", name).lower()


def _extract_hold_reason(match: re.Match[str]) -> str:
    reason = (match.group("paren") or match.group("rest") or "").strip()
    return reason or "held"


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
                pending_hold = _extract_hold_reason(hold_match)
            continue
        pin_match = PIN_RE.match(line)
        if not pin_match:
            pending_hold = None
            continue
        inline_hold = HOLD_RE.search(pin_match.group("suffix"))
        held = pending_hold is not None or inline_hold is not None
        reason = pending_hold or (
            _extract_hold_reason(inline_hold) if inline_hold else ""
        )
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


def caret_specifier(version: str, *, allow_major: bool = False) -> str | None:
    """Return pip range specifier for a simple numeric version, or None."""
    if not SIMPLE_VERSION_RE.fullmatch(version):
        return None
    if allow_major:
        return f">={version}"
    parts = [int(p) for p in version.split(".")]
    if len(parts) == 1:
        parts.append(0)
    if parts[0] == 0:
        return f">={version},<0.{parts[1] + 1}"
    return f">={version},<{parts[0] + 1}"


def loosen_requirements_text(
    text: str, *, allow_major: bool = False
) -> tuple[str, list[Pin], list[tuple[str, str, str]], list[str]]:
    """Loosen unheld direct pins to caret ranges for pip-compile resolution.

    Returns (loosened_text, pins, held_list, warnings).
    """
    trailing_newline = text.endswith("\n")
    lines = text.splitlines()
    pins = parse_requirements_in(text)
    held: list[tuple[str, str, str]] = []
    warnings: list[str] = []

    for pin in pins:
        if pin.held:
            held.append((pin.name, pin.version, pin.hold_reason))
            continue
        spec = caret_specifier(pin.version, allow_major=allow_major)
        if spec is None:
            warnings.append(
                f"Keeping non-simple version pin {pin.name}=={pin.version} unchanged."
            )
            continue
        match = PIN_RE.match(lines[pin.line_index])
        assert match is not None
        lines[pin.line_index] = (
            f"{match.group('prefix')}{pin.name}{spec}{match.group('suffix')}"
        )

    loosened = "\n".join(lines) + ("\n" if trailing_newline else "")
    return loosened, pins, held, warnings


def parse_lockfile(text: str) -> dict[str, str]:
    """Extract PEP 503 normalized package -> version pairs from a lockfile."""
    pkgs: dict[str, str] = {}
    for line in text.splitlines():
        if not line or line[0].isspace() or line.startswith("#"):
            continue
        match = PIN_RE.match(line)
        if match:
            pkgs[normalize_name(match.group("name"))] = match.group("version")
    return pkgs


def repin_requirements_text(
    orig_text: str, locked_versions: dict[str, str]
) -> tuple[str, list[tuple[str, str, str]]]:
    """Write resolved lockfile versions back as exact `==` pins."""
    trailing_newline = orig_text.endswith("\n")
    lines = orig_text.splitlines()
    bumped: list[tuple[str, str, str]] = []

    for pin in parse_requirements_in(orig_text):
        if pin.held:
            continue
        resolved = locked_versions.get(normalize_name(pin.name))
        if resolved is None or resolved == pin.version:
            continue
        match = PIN_RE.match(lines[pin.line_index])
        assert match is not None
        lines[pin.line_index] = (
            f"{match.group('prefix')}{pin.name}=={resolved}{match.group('suffix')}"
        )
        bumped.append((pin.name, pin.version, resolved))

    updated = "\n".join(lines) + ("\n" if trailing_newline else "")
    return updated, bumped


def diff_lockfiles(before: str, after: str) -> LockDiff:
    old = parse_lockfile(before)
    new = parse_lockfile(after)
    added = [(k, new[k]) for k in sorted(new.keys() - old.keys())]
    removed = [(k, old[k]) for k in sorted(old.keys() - new.keys())]
    updated = [
        (k, old[k], new[k]) for k in sorted(old.keys() & new.keys()) if old[k] != new[k]
    ]
    return LockDiff(added=added, updated=updated, removed=removed)


NETWORK_ERROR_MARKERS = (
    "could not fetch url",
    "connection broken",
    "connectionerror",
    "max retries exceeded",
    "name or service not known",
    "temporary failure in name resolution",
    "sslerror",
    "retrying (",
)


def is_cutoff_miss_for_existing_pin(output: str, pins: list[Pin]) -> bool:
    """True when pip-compile failed on a current pin without index/network errors."""
    lower = output.lower()
    if any(marker in lower for marker in NETWORK_ERROR_MARKERS):
        return False
    matching_lines = [
        line
        for line in output.splitlines()
        if "no matching distribution found" in line.lower()
    ]
    if not matching_lines:
        return False
    haystack = "\n".join(matching_lines)
    for pin in pins:
        names = "|".join(
            sorted({re.escape(pin.name), re.escape(normalize_name(pin.name))})
        )
        pattern = re.compile(
            rf"(?<![A-Za-z0-9._-])(?:{names})(?=[=<>!~])[^\s]*(?:==|>=){re.escape(pin.version)}(?![A-Za-z0-9._-])",
            re.IGNORECASE,
        )
        if pattern.search(haystack):
            return True
    return False


def format_pr_body(
    *,
    cutoff: dt.datetime,
    direct_bumps: list[tuple[str, str, str, str]],
    lock_diffs: dict[str, LockDiff],
    held: list[tuple[str, str, str]],
    skipped_files: Sequence[tuple[str, str]] = (),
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

    if skipped_files:
        lines.extend(
            [
                "### Skipped requirement files",
                "",
                "| File | Reason |",
                "| --- | --- |",
            ]
        )
        for path, reason in skipped_files:
            lines.append(f"| `{path}` | {reason} |")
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

    lines.append(
        "This PR is opened with `github.token`. Close and reopen it if you want to trigger `pull_request` GitHub Actions workflows."
    )
    return "\n".join(lines).rstrip() + "\n"


def default_bazel_binary() -> str:
    return shutil.which("bazel") or shutil.which("bazelisk") or "bazel"


def resolve_repo_root() -> Path:
    ws = os.environ.get("BUILD_WORKSPACE_DIRECTORY")
    return Path(ws) if ws else Path.cwd()


def _run_subprocess(cmd: list[str], cwd: Path) -> CommandResult:
    res = subprocess.run(
        cmd,
        cwd=cwd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
    )
    if res.stdout:
        sys.stderr.write(res.stdout)
    return CommandResult(returncode=res.returncode, output=res.stdout or "")


def update_all(
    repo_root: Path,
    *,
    cutoff: dt.datetime,
    bazel: str,
    allow_major: bool = False,
    dry_run: bool = False,
    runner=_run_subprocess,
) -> str:
    """Update all requirement pairs atomically and return the Markdown PR body."""
    cutoff_iso = cutoff.astimezone(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    pip_args = f"--uploaded-prior-to={cutoff_iso}"

    snapshots: dict[Path, str] = {}
    for rel in MANAGED_FILES:
        path = repo_root / rel
        if path.exists():
            snapshots[path] = path.read_text(encoding="utf-8")

    direct_bumps: list[tuple[str, str, str, str]] = []
    lock_diffs: dict[str, LockDiff] = {}
    held: list[tuple[str, str, str]] = []
    skipped_files: list[tuple[str, str]] = []

    completed = False
    try:
        for in_rel, lock_rel, target in REQUIREMENT_PAIRS:
            in_path = repo_root / in_rel
            lock_path = repo_root / lock_rel
            orig_in = in_path.read_text(encoding="utf-8")
            before_lock = lock_path.read_text(encoding="utf-8")

            loosened, pins, file_held, warnings = loosen_requirements_text(
                orig_in, allow_major=allow_major
            )
            held.extend(file_held)
            for msg in warnings:
                sys.stderr.write(f"WARNING: {msg}\n")

            if dry_run:
                continue

            in_path.write_text(loosened, encoding="utf-8")
            pass1 = runner(
                [bazel, "run", target, "--", "--upgrade", f"--pip-args={pip_args}"],
                repo_root,
            )
            if pass1.returncode != 0:
                in_path.write_text(orig_in, encoding="utf-8")
                lock_path.write_text(before_lock, encoding="utf-8")
                if is_cutoff_miss_for_existing_pin(pass1.output, pins):
                    # Verify against PyPI without --uploaded-prior-to so an index
                    # outage is never misclassified as a cooldown skip.
                    probe = runner(
                        [bazel, "run", target, "--", "--upgrade", "--dry-run"],
                        repo_root,
                    )
                    if probe.returncode == 0:
                        reason = (
                            f"an existing pin was uploaded after cutoff `{cutoff_iso}`"
                        )
                        sys.stderr.write(f"WARNING: skipping {in_rel}: {reason}\n")
                        skipped_files.append((in_rel, reason))
                        continue
                raise RuntimeError(
                    f"{target} cooldown compile failed (exit {pass1.returncode})"
                )

            resolved_lock = lock_path.read_text(encoding="utf-8")
            repinned, bumped = repin_requirements_text(
                orig_in, parse_lockfile(resolved_lock)
            )
            in_path.write_text(repinned, encoding="utf-8")

            # Refresh without --upgrade or --uploaded-prior-to and with
            # --no-reuse-hashes so every chosen version fetches its complete
            # hash set across all platforms instead of reusing Pass 1's filtered
            # hashes.
            pass2 = runner([bazel, "run", target, "--", "--no-reuse-hashes"], repo_root)
            if pass2.returncode != 0:
                raise RuntimeError(
                    f"{target} hash refresh failed (exit {pass2.returncode})"
                )

            after_lock = lock_path.read_text(encoding="utf-8")
            lock_diffs[lock_rel] = diff_lockfiles(before_lock, after_lock)
            for name, old_v, new_v in bumped:
                direct_bumps.append((in_rel, name, old_v, new_v))

        if not dry_run:
            mod_res = runner(
                [bazel, "mod", "deps", "--lockfile_mode=update"], repo_root
            )
            if mod_res.returncode != 0:
                raise RuntimeError(f"bazel mod deps failed (exit {mod_res.returncode})")
        completed = True
    finally:
        if not completed:
            for path, content in snapshots.items():
                path.write_text(content, encoding="utf-8")

    return format_pr_body(
        cutoff=cutoff,
        direct_bumps=direct_bumps,
        lock_diffs=lock_diffs,
        held=held,
        skipped_files=skipped_files,
    )


def main(argv: list[str] | None = None, *, runner=_run_subprocess) -> int:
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
        help="Also allow major version updates past the cooldown.",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Validate requirement files and print summary without modifying files.",
    )
    parser.add_argument(
        "--bazel",
        default=default_bazel_binary(),
        help="Bazel executable to invoke (default: bazel, falling back to bazelisk).",
    )
    parser.add_argument(
        "--body-out",
        type=Path,
        help="Write the Markdown PR body to this path.",
    )
    args = parser.parse_args(argv)

    repo_root = resolve_repo_root()
    cutoff = dt.datetime.now(dt.timezone.utc) - dt.timedelta(days=args.cooldown_days)
    body = update_all(
        repo_root,
        cutoff=cutoff,
        bazel=args.bazel,
        allow_major=args.allow_major,
        dry_run=args.dry_run,
        runner=runner,
    )
    if args.body_out:
        args.body_out.parent.mkdir(parents=True, exist_ok=True)
        args.body_out.write_text(body, encoding="utf-8")
    else:
        sys.stdout.write(body)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
