# C++ Mutation Testing with Mull

This directory wires [Mull](https://github.com/mull-project/mull) (`0.39.1`) into OpenROAD's Bazel build so you can run C++ mutation testing on any `cc_test` target without installing extra host tools or editing `BUILD.bazel` files.

> **Platform note:** Currently supported on **Linux `x86_64`**. Mull and its LLVM 23 toolchain are lazy `dev_dependency` targets—they are never fetched during normal OpenROAD builds. The first `--config=mull` run downloads LLVM and compiles Mull from source (cached by Bazel afterward).

---

## 1. How to Run

### Quick sanity check

Verify the setup end-to-end with the built-in smoke test:

```bash
bazelisk test --config=mull //bazel/mull:mull_smoke_test
```

### Run on any unit test

```bash
# Strict mode: fails if any covered mutant survives
bazelisk test --config=mull //openroad/syn/test/lir:op_test

# Advisory/report mode: prints all surviving mutants and score, exits 0
bazelisk test --config=mull-report //openroad/syn/test/lir/...
```

### Run only on lines changed in your branch (recommended for PRs)

`--config=mull-diff` restricts mutations to lines changed relative to `origin/master`:

```bash
bazelisk test --config=mull-diff //openroad/syn/test/lir/...
```

To diff against a different ref (for example, the previous commit):

```bash
bazelisk test --config=mull-diff --test_env=MULL_GIT_DIFF_REF=HEAD~1 //openroad/syn/test/lir:lib_cell_table_test
```

### Run a slow test binary in shards

Mull treats a test binary as one test: for every mutant it reruns all of the binary's GoogleTest cases, and the warmup run must finish within `MULL_TIMEOUT` (30 s by default) or the binary reports no mutants at all. Integration tests with many multi-second cases exceed that even though each case is short.

`--config=mull-shard` splits each binary into 64 Bazel shards. Bazel passes the shard to GoogleTest through `GTEST_SHARD_INDEX`/`GTEST_TOTAL_SHARDS`, and `mull-runner` passes them on to every run, so each shard warms up, measures coverage and runs mutants for its own case only:

```bash
bazelisk test --config=mull-report --config=mull-shard \
  //openroad/gpl/test:place_result_test
```

- A binary with up to 64 cases gets one case per shard; shards with no case report "No mutants found" and pass. Use `--test_sharding_strategy=forced=N` to choose another count.
- Each shard writes its own report to `bazel-testlogs/<package>/<test_name>/shard_K_of_N/test.outputs/`. Merge reports by mutant id: a mutant killed in any shard is killed. Bazel keeps the `shard_K_of_N` directories of earlier runs with a different shard count, so merge only the newest run's.
- The config runs a quarter of the host CPUs as test jobs (`--local_test_jobs=HOST_CPUS*.25`), which with the default 4 `MULL_WORKERS` keeps the load near the core count, and allows a shard 4 hours (`--test_timeout=14400`).
- A single case slower than `MULL_TIMEOUT` still reports no mutants; raise the timeout, or leave the case out with `--test_filter=-<pattern>`.

### Optional environment variables (`--test_env=...`)

| Variable | Effect | Example |
| :--- | :--- | :--- |
| `MULL_INCLUDE_PATH` | Comma-separated path regexes to narrow which source files are mutated. Defaults to the test's own module (`openroad/<module>/` for `//openroad/<module>/...`); set it empty to mutate all instrumented code | `--test_env=MULL_INCLUDE_PATH=openroad/syn/src/lir` |
| `MULL_GIT_DIFF_REF` | Mutate only lines changed since this git ref | `--test_env=MULL_GIT_DIFF_REF=origin/master` |
| `MULL_ALLOW_SURVIVING=1` | Report surviving mutants without failing the test (enabled by `--config=mull-report`) | `--test_env=MULL_ALLOW_SURVIVING=1` |
| `MULL_MIN_SCORE=N` | Fail only if mutation score is below `N` (`0`–`100`) | `--test_env=MULL_MIN_SCORE=80` |
| `MULL_TIMEOUT=MS` | Per-run test timeout in milliseconds (default: `30000`) | `--test_env=MULL_TIMEOUT=60000` |
| `MULL_WORKERS=N` | Mutants run in parallel per test target (default: `4`). Bazel runs several targets at once, so for a high `N` add `--local_test_jobs=1` to keep the total near the core count. | `--test_env=MULL_WORKERS=32 --local_test_jobs=1` |

### Viewing the HTML / JSON report

In addition to terminal output, every test run writes a Mutation Testing Elements report (`.json` and `.html`) into Bazel's undeclared test outputs directory:

```text
bazel-testlogs/<package>/<test_name>/test.outputs/
```

---

## 2. How to Interpret the Results

A typical Mull test run prints output like this:

```text
[info] Killed mutants (3/4):
.../openroad/syn/src/lir/Example.cc:42:15: warning: Killed: Replaced + with - [cxx_add_to_sub]
  int total = a + b;
                ^
[info] Survived mutants (1/4):
.../openroad/syn/src/lir/Example.cc:50:12: warning: Survived: Replaced < with <= [cxx_lt_to_le]
  if (idx < limit) {
          ^
[info] Mutation score: 75%
```

### What each outcome means

- **Killed (good):** Mull introduced a small bug (a *mutant*) and at least one test failed or crashed. Your tests noticed the behavior change.
- **Timeout (counts as killed):** The mutant caused an infinite loop or hung past Mull's timeout, so the test suite caught it.
- **Survived (investigate):** Mull changed the code and **every test still passed**.
- **Mutation score:** `killed / (killed + survived)` across **covered** mutants only. Lines that the test never executes are automatically filtered out using LLVM coverage so you aren't flooded with mutants for untested code paths.

### How to triage a surviving mutant

Not every surviving mutant requires a new test. When you see a `Survived` entry, check which bucket it falls into:

1. **Real test gap (fix the test):**
   - Example: `if (idx < limit)` mutated to `if (idx <= limit)` survived because no test exercises the exact boundary `idx == limit`.
   - **Action:** Add a focused assertion or boundary case to your unit test.
2. **Covered by a sibling test, not this one:**
   - Because Bazel runs each `cc_test` target independently, `design_test` may execute a helper in `ConstPool.cc` without testing every edge case of `ConstPool`—even though `const_pool_test` already kills that mutant.
   - Mutants in other modules (for example `utl/src/Logger.cpp` run by a `gpl` test) are filtered out by default, since `MULL_INCLUDE_PATH` defaults to the test's own module.
   - **Action:** Narrow with `--test_env=MULL_INCLUDE_PATH=...` to the file under test, or verify the mutant is killed by the owning unit test.
3. **Equivalent mutant (no action needed):**
   - Some mutations don't actually change program behavior (for example, changing `<` to `<=` when equality is impossible by construction, or mutating a `>= 0` check on an unsigned value, or an internal `assert(...)` precondition that valid tests never violate).
   - **Action:** Safe to ignore—this is why 100% mutation score across a large codebase is rarely a realistic target. Aim for killing all meaningful survivors on **newly changed lines** (`--config=mull-diff`).

---

## 3. A Brief Primer on Mutation Testing

### The core idea

Normally, we use tests to test our code. **Mutation testing tests your tests.**

It works by deliberately injecting tiny, realistic bugs—called **mutants**—into your code one at a time, and re-running your unit tests for each bug:

- Change `+` to `-` (`cxx_add_to_sub`)
- Change `<` to `<=` (`cxx_lt_to_le`)
- Change `==` to `!=` (`cxx_eq_to_ne`)
- Change `*` to `/` (`cxx_mul_to_div`)
- *(See `mull.yml` for the full list of active mutators.)*

If a test fails when a bug is injected, the mutant is **killed**. If all tests still pass despite the bug, the mutant **survived**—meaning a similar real bug could slip past your test suite undetected.

### How it differs from code coverage

Code coverage tells you **which lines ran** during a test. It does **not** tell you whether the test actually checked the result.

Imagine a function `int add(int a, int b) { return a + b; }` and a test that calls `add(2, 3);` without checking the return value (or only checks `add(2, 0) == 2`):

- **Line coverage:** **100%** — every line executed!
- **Mutation testing:** Mutates `a + b` to `a - b`. Both tests still pass (`add(2, 0)` is `2` either way!). The mutant **survives**, immediately revealing a weak assertion.

Think of them as complementary:
- **Coverage** finds code your tests never *reach*.
- **Mutation testing** finds code your tests reach but don't strongly *verify*.

### How Mull keeps it fast

Naively editing source code, recompiling, and re-linking once per mutant would be far too slow for C++. Instead, Mull compiles your code **once**:

1. **Compile-time instrumentation:** During the build (`cc_wrapper.sh`), a Clang compiler plugin inserts every candidate mutation directly into the compiled binary behind a fast runtime toggle (plus standard LLVM coverage counters).
2. **Warmup & coverage filtering:** At test time (`mull_runner_wrapper.sh`), `mull-runner` runs the unmutated test binary once to confirm a clean baseline and record which lines actually executed. Any mutant on an uncovered line is immediately skipped.
3. **Parallel mutant execution:** For each remaining mutant (or only those on git-changed lines with `--config=mull-diff`), `mull-runner` runs the existing test binary in parallel with that single mutant toggled on and `--gtest_fail_fast` enabled so killed mutants stop on the first failing test.
