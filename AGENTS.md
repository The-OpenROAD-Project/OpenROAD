# OpenROAD - AI agent context

## Quick Reference

Detailed guides are in `docs/agents/` subdirectory:

- **Coding Patterns** (loaded): @docs/agents/coding.md
- **Testing Guide**: See `docs/agents/testing.md`
- **Test Strategy** (where tests live, DB/STA dependencies): See `docs/agents/testing-strategy.md`
- **Git & CI**: See `docs/agents/ci.md`

## Critical Rules

1. **Ask before changing OpenSTA** -- OpenSTA (`Sdc.cc`, `Power.cc`, `Sdc.tcl`, etc.) is the `opensta` Bazel module, pinned in `MODULE.bazel`. A change to it is carried as a patch in `bazel/opensta-patches/` and tested in OpenROAD CI first, then offered to the OpenSTA repo; a bump that absorbs it deletes the patch. Prefer fixes in OpenROAD code (e.g., `openroad/dbSta/`, `openroad/rsz/`) unless there is a good reason to change OpenSTA.
2. Format C++ before commit with `bazelisk run //:tidy_cc`, which uses CI's pinned clang-format and skips `*.i`, generated ODB code, and `third-party/`. Don't use a system `clang-format`; its version can format differently from CI's.
3. **Always use `git commit -s`** for DCO compliance. Do not review DCO compliance; CI handles it.
4. To edit OpenSTA, check it out next to OpenROAD and point Bazel at it with `local_path_override`, as the comment at the `opensta` override in `MODULE.bazel` describes. Turn the change into a patch in `bazel/opensta-patches/` before committing; never commit the `local_path_override`.

## Build and Test

Bazel is the only build system, on Linux and macOS.
Register new source files, tools, and tests in Bazel `BUILD` files.

- Build: `bazelisk build //:openroad` (the binary is `bazel-bin/openroad/openroad`). `etc/Build.sh` is the release build-and-install script (ORFS, Docker, and packaging), not for everyday builds.
- Test one module: `bazelisk test //openroad/<module>/test/...`
- Test one Tcl test: `bazelisk test --test_output=errors //openroad/<module>/test:<name>-tcl_test`
- Lint/format check for all languages (C++, Tcl, Bazel, Python, and YAML): `bazelisk test //:lint_test`; auto-fix with `bazelisk run //:fix_lint`

## AI Agent Skills

Skills are located in `.agents/skills/` (with `.claude/skills` symlink for Claude Code).

| Skill | Purpose | Invocation |
|-------|---------|------------|
| `triage-issue` | Reproduce bug and minimize test case with whittle.py | `/triage-issue <issue#>` |
| `fix-bug` | Trace root cause, implement fix, create tests, prepare commit | `/fix-bug <issue#-or-error-code>` |
| `add-test` | Add integration/unit tests registered in Bazel | `/add-test <module> [description]` |
| `review-pr` | Draft local PR review notes (correctness > QoR > testing); human posts | `/review-pr <pr#-or-url>` |
| `test-change` | Build corner-case inputs for a PR or local branch, run them on it and its base, report what reproduces | `/test-change <pr#-or-url-or-branch>` |
| `run-web-viewer` | Launch the web viewer on a design and drive it in headless Chrome; screenshots | `/run-web-viewer` |
| `design-smells` | Find design smells (Feature Envy, God/Data Class, Message Chains, Shotgun Surgery, Data Clumps, ...) via libclang metrics, then triage | `/design-smells <module>` |
| `mutation-test-audit` | Run Mull mutation testing across a module's C++ unit tests, aggregate suite-wide survivors, and propose high-ROI property-based tests | `/mutation-test-audit <module>` |
