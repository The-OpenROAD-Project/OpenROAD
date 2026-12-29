# CI Workflow

## Pull Requests

### PR Autofix

In public OpenROAD, add the `autofix` label to a PR from a branch in the
same repository to request Bazel formatting and lockfile fixes.
The push workflow removes the label after handling the request, including
when the patch is empty.
If the run fails, is canceled, or the PR head changes, remove and re-add any
remaining `autofix` label to retry.
Dependabot PRs run autofix automatically.
After autofix adds a commit, request a fresh Dependabot PR with
`@dependabot recreate` if Dependabot stops rebasing it.
The push workflow loads from `master`.
It uses the write deploy key stored as `DEPLOY_KEY` in the `pr-autofix`
Actions environment, which allows deployments only from `master`.
On fork PRs, the workflow publishes a patch and a command to apply it.
Review the staged changes before committing and pushing them.

### Never Close/Reopen a PR to Retrigger CI
Never close a PR to retrigger CI; it's visible to everyone. Push an empty commit instead:
```bash
git commit --allow-empty -s -m "retrigger CI"
```

### `gh pr checks` Exit Code 8
Exit code 8 means some checks are still pending -- not an error.

### Clang-Tidy CI
On PRs, reviewdog posts findings on changed lines and fails the check. Fix them and push; reproduce locally as below.
PRs lint only the targets that `tools/lint/clang_tidy_targets.py` selects for the changed files, or everything when the lint setup changes.
PRs and the Jenkins cache warmer use `--config=lint`, which limits analyzer work in two slow web tests.
Nightly runs on public `master` use `--config=lint-full --remote_executor=` to run cache misses locally with the default analyzer budget.
They upload `clang-tidy.txt` in the `clang-tidy` artifact and skip reviewdog.
The nightly job fails on analyzer findings in either test's report, including findings in headers.

## What CI Runs

**Jenkins** first runs `bazel-build-tests`; only if it succeeds do
`bazel-ci` and the flow steps run, in parallel. `bazel-docs`, `bazel-nogui`,
and the Docker builds run alongside. Each step leaves a log named after it
(see CI Artifacts). The build and test steps pass `--config=ci` (adds
`--config=opt`, `--remote_download_minimal`, `--disk_cache=`, and
`--remote_upload_local_results=true`; uploads need a credential or Jenkins'
internal Buildbarn endpoints) and `--//:platform=gui` (the local default is
`cli`); `--force_pic` is set by default in `.bazelrc`. `.bazelrc` already reads
the public Buildbarn cache anonymously. Drop `--config=ci` when reproducing
locally, or keep `--config=opt` to hit CI's cached Linux results; keep
`--//:platform=gui`.

| Step | Reproduce locally |
|------|-------------------|
| `bazel-build-tests` | `bazelisk build --build_tests_only --keep_going --//:platform=gui ... //test:<design>_<platform>-tcl_test...` (all 14 flow tests) |
| `bazel-ci` (all tests) | `bazelisk test --test_output=errors --//:platform=gui ...` |
| `bazel-flow-<design>_<platform>` | `bazelisk test --test_output=errors --//:platform=gui //test:<design>_<platform>-tcl_test` |
| `bazel-docs` | `bazelisk build //docs:man_pages` |
| `bazel-nogui` | `bazelisk build --//:platform=cli //:openroad` |

- `bazel-build-tests` first runs `Check Bazel Lockfile` to confirm that `MODULE.bazel.lock` matches `bazelisk mod deps --lockfile_mode=update` (log `bazel-build-tests-lockfile-attempt<k>.log`) before building the test targets.
- `bazel-ci` checks C++, Python, Tcl, Bazel, and YAML formatting, lints
  Tcl, Bazel, and web files, checks `.ok` files for `Differences found `
  (`//:ok_files_test`), checks generated ODB files
  (`//openroad/odb/src/codeGenerator:odb_generated_test`), checks the web npm
  lock against `package.json` (`//openroad/web/test:npm_lock_test`), and tests
  the generated web bundles (`//openroad/web/test:bundle_test`). Run
  `bazelisk test //:lint_test` for the lint and `.ok` checks,
  `bazelisk test //openroad/odb/src/codeGenerator:odb_generated_test` for ODB
  generation, or
  `bazelisk test //openroad/web/test:npm_lock_test //openroad/web/test:bundle_test`
  for the web checks.
- Flow tests are tagged `manual`, so `...` skips them; name them
  explicitly. Each checks sign-off invariants against fixed bounds and QoR
  against `test/<design>_<platform>.metrics_limits`.
- Jenkins also builds the Docker image on seven Linux distros and
  smoke-tests the binary, which exercises `etc/DependencyInstaller.sh`.
  The `builder` stage accepts an optional `--secret id=bazelrc` holding a
  temporary `user.bazelrc`, plus optional `--secret id=bazel-cache-auth` and
  `--secret id=bazel-cache-ca` mounts for authenticated private caches or custom
  TLS CAs. Keep `user.bazelrc` free of credentials; the comment above those
  mounts in the `Dockerfile` lists what a caller has to get right.
- `[skip ci]` or `[ci skip]` in the latest commit message skips the
  Bazel build-tests, test, and flow steps and the Docker smoke tests;
  docs, nogui, and the Docker image builds still run.

**GitHub Actions:**
- Clang-Tidy on PRs and nightly on `master` (see above).
- macOS Bazel build.

## Running clang-tidy Locally via Bazel
Run clang-tidy hermetically using the toolchain Bazel already uses to compile:
```bash
# Single module:
bazelisk build --config=lint //openroad/utl/...

# The targets CI lints for this branch:
python3 tools/lint/clang_tidy_targets.py origin/master HEAD > lint-targets.txt
bazelisk build --config=lint --skip_incompatible_explicit_targets --target_pattern_file=lint-targets.txt

# Full lint scope (excludes the upstream OpenSTA submodule):
bazelisk build --config=lint -- //openroad/... //third-party/... -//openroad/sta/...
```
- Uses `clang-tidy` from `@llvm//tools` (the same binary `etc/run-clang-tidy.sh` uses).
- Reports land at `$(bazelisk info bazel-bin)/<pkg>/<target>_rules_lint/<src>.AspectRulesLintClangTidy.out`.
- Generated files (SWIG, bison, flex) are auto-skipped. Targets tagged `no-lint` are skipped.
- Aspect + config defined in `tools/lint/` and `.bazelrc` (`--config=lint`).

## CI Artifacts

Every Jenkins build of a PR publishes its logs at
`https://jenkins.openroad.tools/job/OpenROAD-Public/view/change-requests/job/PR-<N>-merge/<build>/artifact/`
(`PR-<N>-head` for the unmerged head).

- Each CI step leaves `bazel-<step>-attempt<k>.log.gz` (e.g., `bazel-ci-`,
  `bazel-build-tests-`, `bazel-nogui-`, `bazel-docs-`); each flow design
  leaves `bazel-flow-<design>_<platform>-attempt<k>.log.gz`. A higher
  `<k>` is a retry.
- Fetch only the log you need:
  `curl -sL <artifact-url>/<file>.log.gz | gunzip | less`.
  `*zip*/archive.zip` holds everything but is rarely needed.
- `build.profile` is a Bazel JSON trace profile (open it in
  `chrome://tracing` or Perfetto) for slow builds.

## Private-to-Staging Sync

To sync a private repo PR to the staging (public) repo:
1. Push commits to the **private repo** (`The-OpenROAD-Project-private/OpenROAD`)
2. Add the label **"Ready To Sync Public"** on the **private repo PR**

Don't push to the staging repo directly; the sync bot owns it.

**Important**: The label is **consumed** after each sync (removed by the sync bot). After pushing new commits, you must **re-add** the label. If the label already exists, remove it first, then re-add to trigger the workflow.
