---
name: mutation-test-audit
description: >
  Audit an OpenROAD C++ module with Mull mutation testing to find genuine,
  high-ROI test coverage gaps and design non-brittle, property-based unit
  tests. Use when asked to run mutation testing on an OpenROAD module (grt,
  gpl, rsz, dpl, drt, odb, syn, etc.), analyze surviving mutants, or identify
  the highest-value unit tests to add. Do not use for writing Tcl regression
  tests or golden files (use add-test).
argument-hint: "<module>"
---

# Mutation-Guided Test Audit for OpenROAD Modules

You are auditing C++ unit test quality for OpenROAD module: **$ARGUMENTS**

The goal is **not** to chase 100% mutation score. The goal is to find clusters
of surviving mutants that represent real, high-impact bugs a refactor or
unusual chip design could trigger — and design **property-based** C++ unit
tests that kill those clusters without becoming brittle.

## 1. Discover all C++ unit tests in the module

```bash
bazelisk query 'kind("cc_test", //openroad/MODULE/...)'
```

List the targets. Keep track of which ones are fast unit tests vs. heavy
full-chip integration tests (which may need special handling in Step 2).

## 2. Run Mull across the module's test suite

Mull mutates only the module's own code by default: the runner wrapper sets
`MULL_INCLUDE_PATH` to `openroad/MODULE/` for tests under `//openroad/MODULE/`.
Leave it unset here. Setting it empty also mutates transitive dependencies
(`odb`, `utl`, etc.), multiplying runtime by 5–10x and flooding the report with
out-of-scope survivors.

```bash
bazelisk test --config=mull-report \
  --test_output=errors --keep_going --nocache_test_results \
  <all cc_test targets from step 1>
```

Why these flags:
- `--config=mull-report` sets `MULL_ALLOW_SURVIVING=1`, so every test finishes
  and writes its Mutation Testing Elements JSON to
  `bazel-testlogs/openroad/MODULE/**/test.outputs/*.json`.
- `--keep_going --nocache_test_results` ensures every target runs fresh.

### Handling timeouts on heavy `cc_test` targets

If any test fails or times out, inspect the tail of its
`bazel-testlogs/.../test.log`:
- **`Original test failed (warmup run)` or `(baseline run)` with
  `status: Timedout`:** the `-O0` instrumented binary took longer than
  `MULL_TIMEOUT` (30 s) to run all its cases once, so Mull reports no mutants
  for it. Mull runs the whole binary per mutant, so rerun those targets with
  `--config=mull-shard`, which puts each GoogleTest case in its own Bazel shard
  with its own warmup, coverage, and mutants:
  ```bash
  bazelisk test --config=mull-report --config=mull-shard \
    --test_output=errors --keep_going --nocache_test_results \
    <the timed-out targets>
  ```
  A shard costs about (case time x mutants the case reaches / 4 workers), so a
  multi-second integration case reaching thousands of mutants takes hours.
  Before launching, run the binary once with
  `bazelisk run --config=mull //openroad/MODULE/test:<target>` to read its
  per-case times, and leave a case that alone exceeds 30 s out with
  `--test_filter=-<pattern>` (or raise `--test_env=MULL_TIMEOUT=...` for it).
- **Bazel test timeout:** rerun that target alone with a larger
  `--test_timeout` (builds are already cached, so it starts immediately).
- **Full-chip integration `cc_test` with thousands of mutants:** Do not burn
  hours running all mutants. Instead, read the test's `.cpp` source directly
  to note which high-level invariants it already checks so you avoid
  recommending duplicate tests.

## 3. Aggregate suite-wide survivors (merge across all tests)

**Never triage mutants per-test.** A mutant that survives in `TestA` because
`TestA` only touches that helper tangentially is *not* a gap if `TestB` kills
the same mutant. Merge all JSON reports by canonical `mutant["id"]` (`Killed`
or `Timeout` in *any* test kills the mutant suite-wide):

```bash
python3 - << 'EOF'
import glob, json, os, re
from collections import defaultdict

module = "MODULE"  # replace with target module name
base = f"bazel-testlogs/openroad/{module}"

# Reports live in <test>/test.outputs/ or, under --config=mull-shard, in
# <test>/shard_K_of_N/test.outputs/. Bazel keeps directories from earlier runs
# with another shard count, so use only each test's newest layout.
runs = defaultdict(lambda: defaultdict(list))  # test dir -> layout -> reports
for jpath in glob.glob(f"{base}/**/test.outputs/*.json", recursive=True):
    test_dir = os.path.dirname(os.path.dirname(jpath))
    layout = "unsharded"
    shard = re.fullmatch(r"shard_\d+_of_(\d+)", os.path.basename(test_dir))
    if shard:
        layout = shard.group(1)
        test_dir = os.path.dirname(test_dir)
    runs[test_dir][layout].append(jpath)
reports = []
for test_dir, layouts in runs.items():
    newest = max(layouts.values(), key=lambda js: max(map(os.path.getmtime, js)))
    reports += [(os.path.basename(test_dir), j) for j in newest]

mutants = {}
sources = defaultdict(set)  # file -> source versions seen across reports
for test_name, jpath in reports:
    with open(jpath) as f:
        data = json.load(f)
    for fpath, fdata in data.get("files", {}).items():
        rel = fpath.split("/openroad/", 1)[-1]
        rel = "openroad/" + rel if not rel.startswith("openroad/") else rel
        sources[rel].add(fdata.get("source", ""))
        src = fdata.get("source", "").splitlines()
        for m in fdata.get("mutants", []):
            st = m["status"]
            if st not in ("Killed", "Timeout", "Survived"):
                continue
            mid = m["id"]
            line = m["location"]["start"]["line"]
            col = m["location"]["start"]["column"]
            entry = mutants.setdefault(mid, {
                "file": rel, "line": line, "col": col,
                "mutator": m["mutatorName"],
                "code": src[line - 1].strip() if 0 < line <= len(src) else "",
                "killed_by": set(), "survived_in": set(),
            })
            (entry["killed_by"] if st in ("Killed", "Timeout") else entry["survived_in"]).add(test_name)

# Mutant ids include line numbers, so reports from different commits don't merge.
for rel, versions in sorted(sources.items()):
    if len(versions) > 1:
        print(f"WARNING: {rel} differs across reports; rerun every test on one commit")
by_file = defaultdict(lambda: [0, 0])
survivors = defaultdict(list)
for info in mutants.values():
    if info["killed_by"]:
        by_file[info["file"]][0] += 1
    else:
        by_file[info["file"]][1] += 1
        survivors[info["file"]].append(info)

for fname in sorted(by_file):
    k, s = by_file[fname]
    print(f"{fname:55s} {k:4d} killed  {s:4d} survived  ({100*k/(k+s):5.1f}%)")
for fname in sorted(survivors):
    print(f"\n=== {fname} ({len(survivors[fname])} survivors) ===")
    for m in sorted(survivors[fname], key=lambda x: (x["line"], x["col"])):
        print(f"  L{m['line']}:{m['col']} [{m['mutator']}] | {m['code']}")
EOF
```

## 4. Triage survivors: filter out noise before designing tests

Read the surrounding source code for every high-density cluster of survivors.
**Explicitly discard** survivors in these categories — writing tests for them
adds maintenance burden without catching real bugs:

1. **Equivalent / performance-only guards:**
   - Dirty-list / cache deduplication checks (e.g., `usage > 0 && !in_used_grid`
     mutated to `>= 0` just queues extra zero-work entries).
   - Vector pre-allocation/resize guards (`vec.size() < n` → `<= n`).
   - Parallelism pragmas (`#pragma omp parallel for ... if (threads > 1)`).
2. **Equal-cost tie-breakers:**
   - `<` vs `<=` or `>` vs `>=` when two candidates have identical cost in a
     heap, DP, or search.
3. **Heuristic weights & magic tuning constants:**
   - Ranking/scoring formulas (e.g., `w1 * resistance + w2 * slack + w3 * len`)
     or QoR thresholds (`usage > 800000 ? 30 : 20`). Pinning exact weights
     creates brittle tests that break on legitimate QoR tuning.
4. **Debug, logging, and defensive-only branches:**
   - `if (verbose_)`, `if (net == debug_->net)`, diagnostic counters, or
     `assert(...)` preconditions that valid inputs never violate.

## 5. Cluster genuine gaps into property-based test proposals

Group the remaining **real behavioral survivors** by the **invariant they
violate**, not one test per mutant. Prefer property-based tests that remain
valid across refactors and heuristic tweaks:

| Pattern | What it catches | Examples across OpenROAD modules |
| :--- | :--- | :--- |
| **Non-zero origin, scaling & boundary geometry** | Sign bugs (`+ xMin` vs `- xMin`), `/` vs `*`, off-by-one clamping/rounding | Test grid, bin, track, or site math with `xMin > 0, yMin > 0` and non-multiple die sizes; assert idempotency (`snap(snap(p)) == snap(p)`) and partition sums (bins/tracks/rows sum to total) (`odb`, `gpl`, `dpl`, `grt`, `pdn`, `ppl`, `fsv`) |
| **Conservation & undo/round-trip laws** | Dual-structure drift, wrong sign on remove/undo, `* cost` → `/ cost` hidden by unit weights | Apply + undo restores exact state (rip-up, buffer insert/remove, cell move/revert, DB journal); summary totals equal sum of parts (2D vs. 3D capacity, bin area vs. cell area); test non-unit weights (`edge_cost > 1`, multi-height cells, weighted edges) (`odb`, `grt`, `drt`, `dpl`, `rsz`, `par`) |
| **Incremental vs. from-scratch equivalence** | Stale caches, missed invalidations, broken dirty-flag tracking | Run a sequence of incremental edits (timing, congestion, legalization, DRC, netlist changes) and assert the final state agrees with recomputing from scratch (`dbSta`, `rsz`, `gpl`, `dpl`, `grt`, `drt`, `odb`) |
| **Directional, rotational & permutation symmetry** | One-way test bias (e.g., routing only East/North or scanning only left-to-right) | Mirror/rotate obstacles or floorplans across all 4 cardinal directions + Up/Down layers and assert equal optimal cost/legality; permute pin/cell order where invariants should hold (`gpl`, `dpl`, `grt`, `drt`, `cts`, `ppl`, `mpl`) |
| **Reference-model oracle** | Corrupted heaps, R-trees, bit-packed pools, or numerical helpers | Drive custom priority queues, spatial indices, constant pools, or matrix/solver primitives with randomized `insert`/`update`/`erase`/`query` ops against a trivial `std::vector`/`std::map`/dense oracle (`odb`, `grt`, `drt`, `syn`, `fsv`, `rcx`, `utl`) |
| **Multi-entity key & namespace isolation** | Broken composite hash/index keys or cross-talk across corners/layers/domains | Simultaneously populate adjacent `(x, y, dir, layer)` keys, multiple timing corners, or multiple power domains; mutate or delete one and assert neighbors stay untouched (`odb`, `grt`, `drt`, `rsz`, `dbSta`, `pdn`, `syn`) |
| **Structural validity & domain invariants** | Broken connectivity, overlaps, out-of-bounds geometry, or lost elements | Emitted routes/guides/clock trees form one connected graph reaching every pin's `(x, y, layer)`; legalized cells have zero overlaps on valid sites; scan chains preserve the exact multiset of flops; netlists stay acyclic (`odb`, `dpl`, `grt`, `drt`, `cts`, `dft`, `syn`, `pdn`) |
| **Monotonicity & exact-fit feasibility** | Flipped boundary (`>=` vs `>`), inverted cost/penalty signs (`+` vs `-`) | Exact-fit capacity/limit (`available == required`) succeeds while `required + 1` triggers fallback/error; increasing a penalty (resistance, slew, congestion, antenna ratio) never makes the penalized choice *more* preferred (`rsz`, `grt`, `drt`, `ant`, `rcx`, `gpl`) |

## 6. Produce a prioritized report (and verify once implemented)

Present findings ranked by **real-world breakage risk and mutants killed per
test**, separating:
1. **Suite-wide summary table** (per-file killed / survived / score).
2. **Prioritized test proposals** — for each: surviving file:line hotspots,
   why it matters in real flows/refactors, and the exact non-brittle
   properties to assert.
3. **Filtered-out survivors** — brief note on what was intentionally skipped
   so reviewers know the analysis was selective.

When implementing a proposed test (follow `add-test` for Bazel registration
and `bazelisk run //:tidy_cc` for formatting), verify it actually kills the
targeted mutants:

```bash
bazelisk test --config=mull \
  --test_env=MULL_INCLUDE_PATH=openroad/MODULE/src/TargetFile\.cpp$ \
  //openroad/MODULE/test:YourNewTest
```
