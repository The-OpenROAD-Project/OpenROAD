# CTS: load-driven, bottom-up buffer selection

Status: `-buffering model` implemented behind a flag; `-buffering lut` remains
the default.

This document is the study log, so it records experiments that were later
dropped. Not on this branch: `-buffering_load_derate`,
`-buffering_max_load_ratio`, the rsz extension of the inferred buffer list
beyond the clock-buffer family (the model now uses the family only), and
post-construction skew tuning, which moved to its own branch.

## Problem

`HTreeBuilder` selects buffers top-down, one level at a time, before the
subtree below that level exists. It therefore has no way to know the load a
level drives — and rather than estimating it, it *invents* it.

`computeMinDelaySegment` (`HTreeBuilder.cpp:1650`) sweeps the entire load axis
of the characterization LUT and keeps whichever bucket minimizes delay, then
returns it (`:1732`):

```cpp
outputCap = bestSegment.getLoad();
```

`computeLevelTopology` turns that into the *next* level's input cap (`:1596`):

```cpp
inputCap = std::max(outCap, minInputCap_);
```

So `load` — an axis the characterization spends 20 grid points on — is used as
a free optimization variable rather than a constraint, and capacitance
propagates root->leaf, backwards from the physics.

Nothing repairs this downstream. Grepping every capacitance in
`HTreeBuilder.cpp` confirms there is:

* no fanout term (a level-k node drives 2 branches; nothing multiplies by 2),
* no downstream wire capacitance,
* no sink capacitance — sink caps enter only at `:88-90`, feeding the
  clustering `matching`, and never reach buffer selection.

The only real electrical seed for the entire tree is the scalar
`minInputCap_ = techChar_->getActualMinInputCap()`.

Consequences:

* The tree's max-cap and max-slew compliance is never actually checked, because
  the load being checked against is fictional.
* `repairClkNets` does not clean this up. It iterates `sdc()->clocks()`, takes
  the pins the clock is *defined* on, and repairs only the net driven by that
  pin, with resizing suppressed. That is the clock-root-to-tree-root
  connection, one net per clock. It never walks the tree.

Secondary (and downstream of the above): the LUT is an eager, dense, coarse
precompute serving a sparse, lazy, precision-sensitive query pattern. Defaults
are 4 wirelengths x 20 loads x 7 slews (`CtsOptions.h:364-366`), quantized onto
`charCapStepSize_`/`charSlewStepSize_` grids and then normalized to integers in
`[1, 1023]`. Queries that land off-grid are answered by relaxing `tolerance`
up to 10 steps. Only 4 wirelength points is also why the H-tree runs off the
bottom of the table at deep levels and needs `createFakeEntries` at all.

Fixing the model without fixing the direction just computes a wrong quantity
more precisely. **Direction first.**

## Approach

Split the two problems, which want opposite traversal directions:

* **Geometry** (branch points, segment lengths, depth) is inherently top-down —
  recursive bisection of the sink region. Keep it.
* **Electrical** (which master, how many, where) is inherently bottom-up —
  load is defined by the subtree. This is van Ginneken's core insight.

The current code fuses them into one top-down pass, which is what forces the
load fiction.

The recurrences separate. Input pin capacitance is a cell property — constant
under NLDM, only weakly driver-dependent under CCS effective-cap — so the load
recurrence does not depend on slew and is exactly solvable in one bottom-up
pass given a per-level master choice:

```
C_load(k)    = fanout(k) * C_in(buf(k+1)) + c_wire * len(k)
C_load(leaf) = cluster load
```

Slew and delay propagate top-down, but once masters are chosen those are
*evaluations*, not decisions. So: **bottom-up decides, top-down verifies**,
iterating only on violation.

The leaf boundary condition already exists today: `preSinkClustering` runs
inside `initSinkRegion()` (`HTreeBuilder.cpp:1245`), before the level loop at
`:1248`. Cluster loads are known before the first buffering decision is made —
they are simply never propagated upward.

## Reuse from rsz

`cts` already holds a `rsz::Resizer*`. These are **public** and need no header
changes:

| Need | rsz API |
|---|---|
| Buffer delay/slew from NLDM | `Resizer::bufferDelay(cell, rf, load_cap, scene, min_max)`, `bufferDelays`, `gateDelays` |
| Max wire length per buffer | `Resizer::findMaxWireLength(LibertyCell*, corner)` — "max wire length before it is faster to split the wire in half with a buffer" |
| Target load for a target slew | `Resizer::findTargetLoad(cell)`, `maxLoad(cell)` |
| Unit wire R and C | `est::EstimateParasitics::wireClkResistance/Capacitance` (already used at `TechChar.cpp:452-455`) |
| Cell-driving-wire ground truth | `Resizer::cellWireDelay` — builds a scratch STA, so calibration only, not inner loop |

`rsz::BufferedNet` (`src/rsz/src/BufferedNet.hh`) is the right data structure
for phase 5: node types `{load, junction, wire, via, buffer}`, `float cap()`
documented as "Capacitance looking downstream from here" (the bottom-up load
recurrence, already written), plus `wireRC()`, `arrivalDelay()`, `delay()`,
`bufferCount()`, `area()`, and a `visitTree` recursion helper. An H-tree maps
onto it directly: junction = branch point, wire = segment, buffer = buffer,
load = sink cluster.

**Do not reuse `rsz::Rebuffer`'s optimization.** It is a real van Ginneken
implementation (`bufferForTiming`, `insertBufferOptions`,
`pruneCapVsAreaOptions`, `recoverArea`) but it maximizes slack:
`annotateLoadSlacks` pulls required times off `sta::Vertex` objects in a real
timing graph. During CTS the tree does not exist in the db yet, so there are no
vertices to annotate — and "maximize worst slack" is the wrong objective for a
clock tree, which wants minimum insertion delay subject to slew/cap with skew
handled by symmetry. Reuse the data structure and primitives; write the
objective.

Access chores, only if we reach phase 5:

* `BufferedNet.hh` lives in `src/`, not `include/rsz/` — promote it.
* `makeBufferedNet*` sit below `protected:` (`Resizer.hh:776`), reachable only
  via the `friend` list at `:1083-1096`. Promoting the header is preferable to
  adding `cts` as a friend.

## Phases

Goal: buffer selection driven by actual downstream load, computed bottom-up,
using rsz's delay primitives.

Non-goals: changing H-tree geometry/topology, changing sink clustering,
touching `repairClkNets`.

**Scope decision: the leaf region stays out of this work.** Attribution showed
it is 84% - 91% of the buffers, so it is not small — but its problems are of a
different nature (clustering capacity and diameter, not a load recurrence over
a chain), and folding it in would make an already large change larger. The
trunk is where the invented load lives and where path depth is. The leaf region
is separate follow-up work.

### Phase 0 — Instrument and baseline (no behavior change)

The evidence for everything else. After the tree is built, compute each level's
**actual** load and report it against the load the LUT invented.

* predicted: `topologyForEachLevel_[L].getOutputCap() * charCapStepSize_`
* actual: for each `ClockSubNet` at tree level L, sum of liberty input pin caps
  of its sinks, plus `capPerDBU_ * ` star wirelength.

The comparison is exact: `computeLevelTopology` ends with
`topology.setOutputCap(inputCap)`, the load the last segment of level L's chain
was selected to drive; `createClockSubNets` labels the subnet ending that chain
`setTreeLevel(levelIdx)`. Same quantity, same net.

Capture baseline skew, insertion delay, buffer count, area, and
max-slew/max-cap violation counts across the regression suite.

**Gate:** if predicted/actual divergence is small in practice, most of this
plan is not worth doing. Find out before building anything.

#### Result: gate passed

`src/cts/test/array.tcl` (Nangate45, 2475 sinks, 2 clocks, 906 buffers), with
`set_debug_level CTS "load model" 1`:

`set_debug_level CTS "load model" 1`. "actual" is the timer's own load,
`GraphDelayCalc::loadCap` on each subnet's driving pin, so it includes wire
parasitics with no wirelength model of ours in the loop:

```
Load model accuracy, clock clk (farads):
level    predicted drivers   actual min  actual mean   actual max  mean/pred
    0   1.2116e-14      1   3.9424e-14   3.9424e-14   3.9424e-14       3.25
    1   1.2116e-14      2   2.5995e-14   2.7707e-14   2.9419e-14       2.29
    2   1.2116e-14      4   2.6238e-14   3.3241e-14   4.8312e-14       2.74
    3   1.2116e-14      8   2.5598e-14   3.3032e-14   3.7933e-14       2.73
    4   1.2116e-14     16   1.9069e-14   2.4134e-14   2.9154e-14       1.99
    5   1.2116e-14     32   2.0513e-14   3.0120e-14   3.8579e-14       2.49
    6   1.2116e-14     64   8.9048e-15   2.2078e-14   3.4077e-14       1.82
  n/a         none    326   1.9436e-16   2.5399e-14   1.1255e-13          -
  453 subnets total: 127 leveled, 326 unleveled (intra-chain and leaf), 0 with
  no timer load
```

`clk_regs` is the same story on the leveled rows (ratios 1.50 - 3.28), with an
unleveled max of **2.1460e-13**.

Findings:

1. **The predicted load is a single constant, 1.2116e-14 F, at every level of
   both clocks.** It carries no information about the tree whatsoever.

   The structural reason: delay is monotonically increasing in load, so the
   `for load = 1..maxCapacitance` sweep in `computeMinDelaySegment` always
   picks bucket 1 whenever a bucket-1 entry survives the input-cap/slew
   filter. The load axis of the LUT is not merely misused — it is **inert**.
   Every level assumes the lightest load the characterization contains.

2. **Actual load on the leveled nets is 1.5x - 3.3x predicted**, in both
   clocks, always higher, never lower. Consistent with (1).

3. **Only 127 of 453 subnets per clock carry a tree level at all.**
   `createClockSubNets` sets the level once per level-chain, so the 326
   intra-chain and leaf nets — 72% of the tree — are outside the level model
   entirely. They are also where the load actually is: the unleveled bucket
   reaches 1.13e-13 on `clk` and **2.1460e-13 on `clk_regs`, 17.7x the
   predicted constant**. That 2.1460e-13 is exactly the worst-cap pin the
   compliance check flags (214.60 fF on `clkbuf_7_37_0_clk_regs/Z`), which
   confirms the two measurements are consistent and that the tail lives
   outside the leveled set.

4. **Actual load varies within a single level** (level 2 of `clk`: 2.62e-14 to
   4.83e-14, 1.8x) while the prediction is one number. A correct per-level
   scalar is a large improvement but still cannot capture this; the variation
   is concentrated toward the leaves, which is where a per-level recurrence
   will need per-branch refinement.

Divergence is large, systematic and structural, so phases 1+ are justified.
Note that the LUT's *contents* are honest characterization data — it is the
*query* that is degenerate, so the table still works as a phase-1 oracle.

*Superseded measurement:* an earlier version of this instrumentation summed
liberty pin caps plus a star-wirelength estimate instead of asking the timer,
and reported leveled ratios of 2.2x - 4.4x. Those numbers were ~35% high on the
leveled nets, and it reported no unleveled bucket at all, which is what made the
214.60 fF pin look unexplained. Both are fixed above.

#### Constraint compliance today: no violations on array.tcl

A prediction worth recording because it was **wrong**: that trees built against
a 2-4x low load estimate would be under-buffered against their own max-cap and
max-slew limits, with the violations unreported. Measured on `array.tcl`,
immediately after `clock_tree_synthesis` and before `repair_clock_nets`:

```
max slew
Pin                                    Limit    Slew   Slack
clkbuf_7_37_0_clk_regs/Z                0.20    0.07    0.13 (MET)

max capacitance
Pin                                    Limit     Cap   Slack
clkbuf_7_37_0_clk_regs/Z              242.31  214.60   27.71 (MET)
```

Zero max-cap, max-slew and max-fanout violators. Slew has huge margin (35% of
limit). Capacitance is the tight one — the worst pin sits at 89% of its limit —
but nothing breaches.

So on this design the invented load does not translate into broken constraints;
there is enough margin absorb being 2-4x low. The case for the work rests on
delay and skew accuracy, not on fixing violations, and should be expected to
matter more on designs with weaker clock buffers or tighter cap margins.

#### Suite-wide sweep: 48 tests, 80 clock instances

All of `src/cts/test/*.tcl` with the debug key injected before the first
`clock_tree_synthesis`. 46 ran; 2 pre-existing failures, neither related to
this work (see below).

**The degeneracy is universal: predicted load is a single constant across all
levels in 80 of 80 clocks.** Only 7 distinct values appear suite-wide
(3.03e-15, 3.04e-15, 7.40e-15, 9.09e-15, 1.21e-14, 1.50e-14, 6.00e-14), which
track `charCapStepSize_` per buffer library — exactly what "always load bucket
1" predicts. This is the finding to build on; it is not design-specific.

**The sign is not universal, and this refutes an earlier claim here.** Across
the suite the leveled ratio spans 0.22x to 4.67x, so the constant sometimes
*over*-estimates by up to 4.5x. Broken down by tree depth:

| Depth | Clocks | Leveled ratio | Over-estimates? |
|---|---|---|---|
| 1 level | 65 | 0.22 - 1.0 | always |
| 2 levels | 3 | 0.34 - 4.00 | 3 of 3 somewhere |
| >= 3 levels | 12 | 1.25 - 3.87 | never |

So under-estimation is a property of *deep* trees, and over-estimation
dominates trivial ones.

**Caveat that matters more than the numbers:** the 12 deep clocks are 2 clocks
x 6 variants of the *same* `array_tile` design. The multi-level evidence is
n=1 design measured six times, not 12 independent samples. And 65 of 80 clocks
are single-level trees with 2-3 subnets — not H-trees in any meaningful sense.

**Coverage:** 1606 of 6836 subnets carry a tree level suite-wide (23.5%; 26%
among multi-level clocks). 0 subnets had no timer load. The unleveled tail runs
from 0.1x to **39.7x** predicted.

#### Consequence: the suite is not an adequate phase-2 gate

A CTS regression suite that is 81% single-level trees, with exactly one deep
design, cannot tell "different" from "worse" for a change to level buffering.
Before phase 2 flips anything, the comparison set needs realistic multi-level
designs. Without that, the phase-2 gate would be measuring `array_tile` and 65
degenerate cases.

#### Flow change: drop `-buf_list` pinning; extension gated on model mode

`flow.tcl` no longer pins `-buf_list $cts_buffer`, so CTS infers a
multi-drive-strength list. `Resizer::inferClockBufferList` gained an
`extend_past_family` argument, passed as `options_->isModelBuffering()` — the
ceiling extension is only safe alongside an area-aware selector, which the
model has and the characterization path does not.

Measured on the **LUT engine**, before vs after, across all 13 checkpoints:

```
design                   bufs           skew          latency   trunk spread
aes_sky130hd          184->96    0.27->0.12    1.66->1.08           -65%
aes_sky130hs         184->102    0.17->0.19    1.14->1.02           +36%
ibex_sky130hd        531->218    0.26->0.32    1.81->1.65           -65%
ibex_sky130hs        547->222    0.17->0.26    1.16->1.24           -73%
jpeg_sky130hd       1343->619    0.26->0.24    2.14->1.70            -8%
jpeg_sky130hs       1460->615    0.16->0.06    1.52->0.96           -75%
aes_asap7             134->46   10.87->12.31 119.65->102.05         -13%
aes_nangate45          58->103    0.02->0.02    0.17->0.20            +0%
tinyRocket_nangate45  313->605    0.03->0.03    0.23->0.27            +0%
gcd_* (4)                5->5           flat           flat      -32%..+1%

suite total: 4774 -> 2646 buffers (-45%)
```

Large win on sky130 — buffer count roughly halves and trunk spread drops
65% - 75% — and asap7 improves on both count (134 -> 46) and latency (-15%).

**But the two changes conflict on nangate45.** `aes_nangate45` goes 58 -> 103
buffers and `tinyRocket_nangate45` 313 -> 605, because nangate45's `CLKBUF`
family tops out at `CLKBUF_X3` — weaker than the `BUF_X4` the flow was pinning
— and the extension that would reach `BUF_X4..X32` is now gated off for the LUT
path. Dropping the pin and gating the extension are individually sensible and
together leave nangate45 worse than before.

`report_clock_skew` is mixed (better on aes_sky130hd and jpeg_sky130hs, worse
on both ibex and aes_sky130hs) while trunk spread improves sharply on the same
designs — the single-pair-vs-distribution divergence documented earlier.

**Resolution taken:** `flow.tcl` keeps its pin, and the comparison runs each
engine in its native configuration — LUT with the pinned single-cell list it
was designed around, model with an inferred multi-drive list and the extension.
No effort is spent making the LUT path work with inferred lists.

##### Native-configuration comparison, and what it can and cannot show

Running LUT-pinned against model-inferred over 13 checkpoints gives median
buffer count -50% and trunk spread -48%, which looks decisive and is not: the
leaf region also responds to the buffer list, and it is 84% - 91% of the
buffers. Splitting by region shows the whole power regression sits there —
median trunk power **-1%**, median leaf power **+34%**, leaf area up 34% -
243% as `SinkClustering` picks much larger sink buffers from the richer list.
That is a region the trunk engine never touches.

Re-running with `-sink_clustering_buffer` pinned identically in both arms, so
only the trunk engine differs:

```
median: trunk spread -6%  trunk area +24%  trunk power +7%  total clock power +2%
trunk spread: better 10, worse 1, flat 2
```

So there are two comparisons and they answer different questions:

| | isolates | result |
|---|---|---|
| same list, both inferred | the engine with cells held equal | trunk area -17% to -48%, trunk power -3% to -19% |
| native configs | what each would ship as | trunk spread better 10/13, median -6%; area +24%, power +7% |

**Area and power cannot be read from the native comparison.** Their sign is set
by which list each configuration is given: restricted to `clkbuf_4` the LUT
wins on area
trivially, and given the same list the model wins by 17% - 48%. Only the
quality metrics survive the configuration difference, and there the model is
modestly and fairly consistently ahead.

##### The principled alternative: price the distribution, retire the proxy

`-buffering_max_load_ratio` was scaffolding for a missing objective term. Total
delay and area both favour dropping buffers, so the DP settled into an
alternating pattern that concentrated 99.96% of trunk delay into a third of the
stages -- cheap by both measures and maximally exposed to per-branch load
variation. Nothing priced that exposure, so a load bound stood in for it.

Two changes replace it:

* **Real per-level load spread.** The earlier sensitivity attempt was fed zero
  spread on every level but the deepest, on the reasoning that upper levels
  drive a uniform head-buffer pin. Measurement contradicted that (load-delay
  correlation ~0.9 at *every* level). It is now derived from actual
  per-branch segment length variation -- branches at one level differ
  physically, so they differ in wire capacitance whatever their pin load.
* **Sensitivity as the objective**, not a tie-break: within the delay budget,
  minimize how far path delay moves across the branch load range, then break
  ties on area.

Against the LUT baseline with the leaf pinned, `-buffering_max_load_ratio`
left at 1.0 so it does nothing:

```
design                  trunk spread          trunk area         trunk n
                    ratio0.1  principled  ratio0.1 principled
aes_asap7                 -4%        -5%      +24%        -3%     25->21
aes_nangate45            -36%        -8%       +0%        +0%       5->5
aes_sky130hd             +16%       +87%      +51%       -29%     25->19
aes_sky130hs              -3%        +7%     +108%        -2%     25->19
ibex_sky130hd             -6%       +55%      +46%       -10%     68->56
ibex_sky130hs            -36%       -17%      +23%       -10%     60->56
jpeg_sky130hd            -30%       -14%      +74%        -6%    169->133
jpeg_sky130hs            -27%       -20%      +28%       -31%    169->133
tinyRocket_nangate45      +0%        +0%     +168%       +10%     54->44
gcd_* (4)              unchanged  unchanged   +0%        +0%

median spread: -6% -> -5%      median area: +24% -> -2%
better than LUT: 10/13 -> 8/13
```

**The proxy is retired.** With the ratio disabled the objective holds median
trunk spread (-5% against -6%) while eliminating the area cost the ratio
imposed: median trunk area goes +24% -> **-2%**, with per-design swings like
jpeg_sky130hd +74% -> -6% and tinyRocket +168% -> +10%, and consistently fewer
trunk buffers. That is the test the framing implied -- if distribution is
priced, the load bound should be able to sit at its cell rating and do nothing.
It can.

**It is not strictly better.** Consistency drops from 10/13 to 8/13, with two
real regressions: `aes_sky130hd` +16% -> +87% and `ibex_sky130hd` -6% -> +55%.

##### Correction: the objective change was a no-op

Isolating those regressions showed the sensitivity term never engaged. Dumping
the spread the model plans against beside the spread that actually
materialises:

```
                assumed   actual (post-CTS)
aes_sky130hd     0.000     0.195, 0.262
ibex_sky130hd    0.000     0.099, 0.211, 0.219
jpeg_sky130hs    0.000     0.024, 0.191
jpeg_sky130hd    0.000     0.019, 0.185
```

**The assumed spread is exactly zero on every level of every design**, and the
reason is structural rather than arithmetic: the H-tree places branch points on
a regular bisection grid, so every branch at a level has an *identical planned
length*. The 2% - 26% variation that shows up later is introduced downstream by
`legalizeOneBuffer`, detailed placement and actual routed distance — none of
which exists when the plan is made.

So per-branch spread **cannot be derived from planned geometry at all**. With
sensitivity identically zero, "minimise sensitivity, tie-break area" is
identical to "minimise area", which is also what the previous ordering reduced
to. The objective change contributed nothing.

The measured table above is therefore entirely the effect of the *other*
change: disabling `-buffering_max_load_ratio`. Turning the load bound off
improves trunk area (+24% -> -2%, unsurprising — the bound forces more and
larger buffers) and costs spread consistency (10/13 -> 8/13). That is a real
and useful result, but it is not evidence that pricing distribution works,
because distribution was never priced.

Pricing it needs an estimate of variation that **placement will introduce**,
which the tree structure cannot supply. The options were a fixed assumed
relative spread from the measured 0.02 - 0.26 range (a tunable, i.e. the same
class of thing as the load bound it was meant to replace), something derived
from sink-distribution non-uniformity, or treating it as a post-placement
concern.

##### Scope decision: placement-induced spread is not the planner's problem

**Taken: the third.** CTS plans on a uniform grid and placement perturbs it;
asking the planner to anticipate a perturbation it cannot observe is asking for
a tunable dressed as a model. Trunk skew arising from placement-induced load
variation is therefore **out of scope for CTS planning** and belongs in a
post-placement pass, where the information actually exists.

Consequences, all applied:

* The sensitivity machinery is **removed** — `Plan::sensitivity`,
  `sensitivityOf()`, the `Option` accumulator and the `load_spread` plumbing.
  It computed a quantity that is identically zero, cost two extra `bufferDelay`
  calls per candidate, and never changed a decision. Removing it is
  behaviour-neutral: median trunk spread -5%, trunk area -2%, 8/13 better,
  identical to before.
* The root objective is documented as deliberately having no distribution term,
  with the reason, so the omission is not mistaken for an oversight.
* `-buffering_max_load_ratio` keeps its default of **1.0, i.e. off**. It was
  scaffolding for the missing term; with the term declared out of scope, the
  bound has no principled setting, and measurement says leaving it off costs
  spread consistency (10/13 -> 8/13) but saves 26 points of trunk area.

Where such a pass would live is worth noting: `repair_clock_nets` currently
repairs only the net driven by each clock's source pin — one net per clock, as
established at the top of this document. It never walks the tree. A
post-placement pass that *did* walk the tree, with real placed locations and
real per-branch loads, is the natural home for distribution repair, and the
gap is already there.

Three ways to resolve the nangate45 conflict:

* **Ungate the extension** and accept that the LUT selector will take the
  largest cell offered — measured at 3.5x trunk area on nangate45.
* **Bound the extension** rather than gate it: add candidates only up to some
  multiple of the matched family's drive, instead of everything to `BUF_X32`.
  This fixes the "family too weak" case without handing an area-blind selector
  a 32x cell, and looks like the right answer for both engines.
* **Keep the pin per-PDK**, leaving nangate45 configured as it was.

#### Benchmark set: pre-CTS checkpoints from test/

`test/` has real designs — aes, ibex, jpeg, tinyRocket, gcd across nangate45,
asap7, sky130hd and sky130hs — but they run the whole flow, which is far too
slow to iterate a CTS change against. Split it in two:

* **Stage A (slow, once).** `flow.tcl` truncated after `repair_clock_inverters`
  — the exact state `clock_tree_synthesis` would see — then `write_db`. Drive
  it by substituting the truncated flow for `include -echo "flow.tcl"` in each
  design's tcl, so all the design and platform variables come from the stock
  files and nothing is transcribed by hand.

* **Stage B (fast, repeatable).** The design tcl with the flow include removed,
  giving the variables, then `read_libraries`, `read_db <checkpoint>`,
  `read_sdc`, both `set_wire_rc` calls, and `clock_tree_synthesis` with the
  flow's own arguments. Liberty and SDC must be re-read; `read_db` restores
  only odb.

This is a **development loop, not the validation gate**: stage B is seconds per
design, so the before/after comparison can be re-run on every iteration of pass
B. Final validation is a full ORFS run across its design suite. The harness is
therefore deliberately throwaway — it is not committed, and it is not worth
hardening (the stage A script carries a frozen copy of `flow.tcl`'s preamble,
which is fine for a pinned checkout and would not be for anything durable).

#### Results on the real designs

13 checkpoints, 18 clock instances:

```
design                   clk         sinks lvls       pred  rmin  rmax tail/pred  lev/total
jpeg_sky130hd            clk          4380    4  2.586e-14  4.20  5.03      4.7x    23/1343
jpeg_sky130hs            clk          4380    4  2.496e-14  0.94  5.74      5.1x    77/1460
aes_sky130hd             clk           530    3  2.586e-14  1.55  4.23      5.6x     13/184
aes_asap7                clk           562    2  9.216e-15  1.03  1.62      1.5x      5/134
aes_sky130hs             clk           530    2  2.496e-14  3.54  4.94      8.5x      5/184
ibex_sky130hd            clk_i_regs   1933    2  2.586e-14  1.07  5.49      5.1x     9/247
ibex_sky130hd            core_clock   1933    2  2.586e-14  4.37  5.23      3.7x      5/282
ibex_sky130hs            clk_i_regs   1933    2  2.496e-14  0.92  5.36      5.7x     9/247
ibex_sky130hs            core_clock   1933    2  2.496e-14  4.70  5.70      4.2x      5/298
tinyRocket_nangate45     clock_regs   3828    2  1.212e-14  3.88  4.76      5.7x      5/310
aes_nangate45            clk           530    1  1.212e-14  3.17  3.17      8.7x      1/58
gcd_{ng45,asap7,hd,hs}   clk            35    1        ...  0.53  1.60   0.9-2.7x       1/5
ibex_sky130{hd,hs}       clk_i        1933    1        ...  0.18  0.20   0.1-0.2x       1/2
tinyRocket_nangate45     clock        3828    1  1.212e-14  0.73  0.73      2.2x       1/3
```

1. **Constant predicted load: 18 of 18 again**, so 98 of 98 clock instances
   across everything measured. Not design-, platform- or library-specific.

2. **The under-estimate is worse than `array_tile` suggested** — up to **5.74x**
   on real designs versus 3.87x on the synthetic one, with the unleveled tail
   reaching 8.7x.

3. **The error is not a uniform bias.** Within a *single* clock the ratio
   spans 0.94x to 5.74x (`jpeg_sky130hs`) and 0.92x to 5.36x
   (`ibex_sky130hs/clk_i_regs`) — a 6x spread across levels of the same tree,
   with both over- and under-estimation present. This matters for the phase-2
   gate: a uniform scale error would largely cancel in skew, a 6x scatter
   across levels of one tree will not.

#### Attribution: the two regions matter for different things

The `lev/total` column above invites a wrong conclusion — that levels are 1.7%
to 7% of the tree and therefore nearly irrelevant. **That number is subnet
*labels*, not level buffers.** `createClockSubNets` sets a tree level once per
level chain, but a chain contains several buffers, so label coverage understates
the level region by roughly 6x.

Measuring it directly, via `-debug_level cts "attribution" 1`, over the 11
clocks with >= 100 sinks:

```
design                 clock         sinks  lvl#  leaf#   lvl% depth lvl depth leaf lvl depth share
aes_asap7              clk             562    21    113  15.7%      3.00       1.00             75%
aes_nangate45          clk             530     5     53   8.6%      2.00       1.00             67%
aes_sky130hd           clk             530    29    155  15.8%      4.00       1.00             80%
aes_sky130hs           clk             530    21    163  11.4%      3.00       1.00             75%
ibex_sky130hd          clk_i_regs      995    25    222  10.1%      3.00       1.00             75%
ibex_sky130hd          core_clock_g    937    37    245  13.1%      3.00       1.00             75%
ibex_sky130hs          clk_i_regs      995    25    222  10.1%      3.00       1.00             75%
ibex_sky130hs          core_clock_g    937    37    261  12.4%      3.00       1.00             75%
jpeg_sky130hd          clk            4380   151   1192  11.2%      5.00       1.00             83%
jpeg_sky130hs          clk            4380   205   1255  14.0%      5.00       1.00             83%
tinyRocket_nangate45   clock_regs     3826    37    273  11.9%      3.00       1.00             75%
```

* **Leaf owns the bulk:** 84% - 91% of buffer instances and, since it is one
  cell type, the same share of area and switching power.
* **Levels own the path:** every sink sits behind 2 - 5 level buffers and
  **exactly 1 leaf buffer** (1.00 in 11 of 11 clocks). Level buffers are
  67% - 83% of the stages on any root-to-sink path.

So the earlier "this re-scopes the work" reading was wrong. The two regions
divide cleanly:

| | share of cells/area | share of path depth | what a load error costs |
|---|---|---|---|
| level | 9 - 16% | 67 - 83% | insertion delay and skew, compounded over 2-5 stages |
| leaf | 84 - 91% | 1 stage, always | area and power; cannot compound |

The invented load lives in the *level* model — which is the part that owns
insertion delay and skew, the things CTS exists to control, and where the error
propagates through several stages. The phase ordering stands.

The leaf region is worth its own work later for area and power, but a load
error there is one stage deep and cannot compound, so it is not where the
skew story is.

Percentages here are over *materialized* instances. CTS keeps candidate
`ClockInst`s in `clockBuffers_` that never reach the db — 959 of 2302 on
`jpeg_sky130hd` — and counting those distorts the split badly. The report
prints the discarded count separately.

#### Pre-existing failures found by the sweep (not caused by this work)

* `array_dummy` — `clock_tree_synthesis -use_dummy_load is not a known keyword`
  (STA-0562). Test predates the flag's removal/rename in this tree; never
  reaches CTS.
* `array_full_flow` — crashes in `sta::ClkSkews::reportClkSkew` ->
  `CheckCrpr::findCrpr`. Reproduced **with and without** the debug key on the
  same binary (SIGSEGV one run, SIGABRT the other, which is the usual
  signature of memory corruption). Worth a separate bug; unrelated to CTS
  buffering.

Still to capture for the phase-2 comparison: baseline skew, insertion delay,
buffer count and area, on a comparison set that includes real multi-level
designs.

### Phase 1 — Delay model wrapper (no behavior change)

`cts::ClockDelayModel`, a thin facade over the public `Resizer` calls above:

```
bufferDelaySlew(master, C_load, inSlew) -> {delay, outSlew}
wireDelay(len, C_load)                  -> {delay, outSlew}   // Elmore/D2M
maxWireLength(master)                   -> len
```

Implemented in `ClockDelayModel` (`src/ClockDelayModel.{h,cpp}`), validated by
`TritonCTS::validateDelayModel()` behind `-debug_level cts "delay model" 1`.

#### The LUT cannot be the oracle

The plan assumed the characterization LUT could serve as a test oracle. It
cannot: **every pure-wire entry carries delay 0** — 560 of 560 on both
`aes_nangate45` and `jpeg_sky130hd`, with non-zero slews on the same entries.
`characterizationPostProcess` reads arrival at the output port of a circuit
that has no driving cell, so there is no arrival to report.

This is worth chasing independently, because `computeMinDelaySegment` selects
on `seg.getDelay()`: every unbuffered candidate scores a perfect zero. Buffer
placement is therefore not coming from the delay minimization at all — it comes
from the `remainingLength`/`getBufferDistance()` rule and the slew threshold.
That is a second inert mechanism alongside the inert load axis.

The oracle used instead is `Resizer::bufferWireDelay`, which builds a real
driver-wire-load circuit in a scratch block with parasitics and measures it.
(Call the 4-argument overload; the `unique_ptr<dbSta>&` overload requires the
caller to have already made the scratch STA and segfaults on a null one.)

#### Result: bounded, smooth, understood

`BUF_X4` on nangate45 over 0 - 719um, and `sky130_fd_sc_hd__clkbuf_4` over
0 - 3089um:

```
   len(um)   oracle dly    model dly      err  oracle slew   model slew      err
      89.9   2.8893e-11   3.3938e-11   +17.5%   8.8873e-12   9.2862e-12    +4.5%
     269.8   4.2862e-11   4.3521e-11    +1.5%   1.8919e-11   2.0083e-11    +6.2%
     449.7   6.2489e-11   5.6218e-11   -10.0%   3.7031e-11   3.7741e-11    +1.9%
     719.5   1.0346e-10   8.6801e-11   -16.1%   7.9046e-11   7.8590e-11    -0.6%
  worst |error|: delay 17.5%  slew 7.1%   (sky130: delay 15.5%, slew 13.0%)
```

Error is within +-18%, and — the part that matters — **monotonic and smooth in
length**: over-estimating short wires, under-estimating long ones, crossing
zero around a third of the max wire length. That is the signature of a lumped
Elmore model against a distributed RC line, plus the gate seeing total rather
than effective capacitance.

For skew this is the good kind of error. It is correlated across branches at
similar lengths, so it largely cancels, unlike the LUT's quantization which
jumps discontinuously between grid points. If the absolute delay level needs
tightening later, the fixes are known: a D2M or two-pole wire metric, and an
effective-capacitance calculation feeding `gateDelays`.

**Gate: passed**, with the disagreement characterized rather than merely
bounded — *on nangate45 and sky130 only*. See below.

#### The model is only accurate on two of the three PDK families

`aes_asap7` has been the persistent outlier: worst result at every
configuration, single-cell or inferred, every derate and every load ratio, and
the only design that never responded to anything. The cause is the delay model,
not the algorithm — and it was hiding behind a validation gap, since the sweep
above was only ever run on nangate45 and sky130.

On ASAP7:

```
   len(um)   oracle dly    model dly      err  oracle slew   model slew      err
      17.3   2.1024e-11   2.0742e-11    -1.3%   9.6356e-12   7.7005e-12   -20.1%
      69.3   3.4028e-11   2.9119e-11   -14.4%   4.7388e-11   1.9656e-11   -58.5%
     138.5   6.7973e-11   4.8932e-11   -28.0%   1.5102e-10   5.6278e-11   -62.7%
  worst |error|: delay 28.0%  slew 62.7%
```

Against +-18% delay / +-13% slew elsewhere. **Slew is under-estimated by up to
2.7x**, and monotonically worse with length.

That matters more than the raw error: `evaluate()` rejects a stage whose slew
exceeds the cell's limit, so an optimistic slew estimate means **the slew
constraint never binds on ASAP7**. Buffer selection there has been running
effectively unconstrained.

The cause is the wire regime. RC comes from `set_wire_rc -clock -layer`, which
the flow sets per PDK — asap7 `M6`, nangate45 `metal6`, sky130 `met5`, so all
three are upper clock layers and the comparison is like for like:

| PDK | resistance | capacitance | RC per um^2 |
|---|---|---|---|
| asap7 (M6) | **11.86 ohm/um** | 0.176 fF/um | 2.1e-15 |
| nangate45 (metal6) | 1.50 ohm/um | 0.073 fF/um | 1.1e-16 |
| sky130hd (met5) | 0.018 ohm/um | 0.154 fF/um | 2.8e-18 |

ASAP7's RC product per unit length is ~19x nangate45's and ~750x sky130hd's. A
single lumped `R*(C/2 + CL)` approximates a capacitance-dominated wire well and
a resistance-dominated one badly, which is the 7nm regime. It also explains
`maxWireLength` being 138um on ASAP7 against 3089um on sky130.

Both engines read these from the same source — `TechChar::initClockLayerResCap`
calls the identical `wireClkResistance`/`wireClkCapacitance` — so the ASAP7
divergence is not a difference of inputs. It is that `TechChar` measured real
STA on real parasitics while the analytic model lumps them, and lumping only
holds where the wire is capacitance-dominated.

Ruled out along the way: the RC-to-transition factor. `Resizer` computes it
from the library's own slew thresholds and derate (`computeSlewShapeFactor`),
and `getSlewRCFactor()` returns 2.1972 on ASAP7 — identical to the hardcoded
ln(9). The model now reads the library value rather than hardcoding it, which
is more correct in principle and a no-op here.

##### Two attempted fixes, both refuted

**Segmenting and chaining does nothing.** The first idea was to split the wire
into N sections and walk them. Elmore is additive over a uniform line —
`sum(tau_i) = R(C/2 + C_L)` exactly — so the delay term is unchanged for any N,
and combining N smaller terms in quadrature gives *less* slew than one lump,
which is the wrong direction for an under-estimate. Never implemented; the
arithmetic rules it out.

**Linear accumulation makes it worse.** rsz adds slew contributions linearly
(`RepairDesign` subtracts each element's from a budget), which looked like the
principled form to copy. Measured like-for-like, single-cell, same buffer as
the phase-1 validation:

| PDK | phase 1 (quadrature) | linear |
|---|---|---|
| aes_sky130hd | slew 13.0% | 13.2% |
| aes_nangate45 | slew **7.1%** | **48.3%** |

A budget is a conservative bound for *constraint checking*, not an
accuracy-optimal estimator; copying it into a model meant for *ranking*
candidates was a category error. Reverted.

**The library-derived shape factor also makes it worse.** `getSlewRCFactor()`
is only populated by `Resizer::resizePreamble()` — which `repair_design` runs
and a CTS-only invocation does not — so an earlier claim in this document that
it "returns 2.1972, identical to ln(9)" was reading the fallback, not the
library. Recomputing it locally from the library's own thresholds gives 1.3863
on sky130hd (20%/80%) and 0.8473 on nangate45 (30%/70%), and both fit *worse*
than ln(9).

So the principled derivation and the empirical fit disagree, and the reason is
not understood. The model keeps ln(9) with quadrature because that is what
measures best, with the disagreement recorded rather than rationalised.

Current state, single-cell, like-for-like:

```
aes_sky130hd    delay 15.5%   slew 13.0%
aes_nangate45   delay 17.5%   slew  7.1%
aes_asap7       delay 19.9%   slew 56.5%
```

##### Resolved by substitution: the delay model was never the constraint

Rather than keep guessing at closed forms, `ClockDelayModel::stageDelay()` now
evaluates a stage through the **session's configured `sta::ArcDelayCalc`** on a
real parasitic network — the same machinery that will time the finished tree.
OpenSTA registers seven (`dcalc/DelayCalc.cc:45`): `unit`, `lumped_cap`,
`dmp_ceff_elmore`, `dmp_ceff_two_pole`, `arnoldi`, `ccs_ceff`, `prima`. The
scratch block and block-STA are built once and reused, which is what makes it
affordable.

Accuracy against `bufferWireDelay`, all three PDK families:

```
              closed form            configured dcalc
aes_sky130hd  delay -15.5%  slew  -9.8%    +0.0%   +0.0%
aes_nangate45 delay -16.1%  slew  -0.6%    -0.0%   +0.0%
aes_asap7     delay -19.9%  slew -56.5%    +0.6%   +0.0%
```

Cost: 3389 - 4653 ns per stage against 168 - 182 ns for the closed form. 20x -
27x, not the 1000x that `bufferWireDelay`'s per-call scratch build implied, and
comfortably affordable against a 1.4ms solve.

**And it changes nothing.** With 19,324 stage evaluations going through the
calculator and zero fallbacks, every design produces byte-identical results:

```
aes_sky130hd   -8%    aes_sky130hs  -51%    jpeg_sky130hd  +43%
ibex_sky130hd  -9%    aes_asap7     +75%    aes_nangate45   +0%
```

That is the answer to a question this document spent a great deal of effort on.
Selection is *comparative*: every candidate is evaluated with the same model, so
a monotone error preserves the ranking and the argmin is unchanged. A 57% slew
error on ASAP7 did not alter a single choice.

So the Elmore form, the combination rule, the shape factor and the segmentation
idea were all chasing something that does not affect outcomes. The closed form
was adequate for *ranking* all along; what it was not adequate for was
*absolute* constraint checking, and even that did not bind here.

**ASAP7's regression therefore has yet another cause**, and the delay model is
now definitively excluded — not by argument but by substituting an exact one and
observing no change.

The calculator path is kept as the default anyway: 4us per stage is affordable,
it makes the slew and capacitance limits meaningful in absolute terms rather
than approximately, and it retires an entire class of "is the model accurate
enough" doubt that consumed a disproportionate share of this investigation.

ASAP7's slew error is still unexplained. What is now ruled out: the shape
factor, the combination rule, and segmentation. What remains: the lumped
single-pole form itself is inadequate for resistance-dominated wires, and
fixing it needs a genuinely different metric (two-pole/PERI) rather than a
reparameterisation of this one — or the model should defer to a real delay
calculator on that PDK. Until then, **ASAP7 results are not evidence about the
buffering algorithm.**

#### Cost: the inner loop is free, one call is not

Measured on both platforms:

| call | ns/call | notes |
|---|---|---|
| `wireDelay` | 1 | arithmetic only |
| `bufferDelay` | 170 | NLDM lookup via `Resizer::gateDelays` |
| `maxWireLength` (uncached) | 493,000 (ng45) / 1,956,000 (sky130hd) | binary search, scratch STA per step |
| `maxWireLength` (memoized) | 4 | |
| `bufferWireDelay` (oracle) | 322,000 / 1,765,000 | calibration only, never in a loop |

A pass B candidate evaluation is ~171ns, so a 10-level tree x 8 masters x 100
depth trials is **~1.4ms**. Phase 3's depth search is effectively free.

The trap is `maxWireLength`: uncached it is ~3000x - 11000x a `bufferDelay`,
and calling it inside a buffering loop would dominate the runtime entirely.
It depends only on the cell and the scene, so `ClockDelayModel` memoizes it per
`LibertyCell`. Keep it that way — this is the one call in the model that must
never be hot.

### Phase 2 — Invert the direction (flagged, default off)

The corrected primitive — load in, input cap out:

```
select(length, C_load, fanout) -> {master, count, offsets, C_in}
```

Two implementations behind `-cts_buffering {lut|model}`: the existing top-down
LUT path, and the new bottom-up pass.

Pass B replaces the electrical half of `computeLevelTopology`: walk levels
leaf->root over the recurrence above, seeded from the sink clusters. Pass C,
top-down, propagates slew and delay and checks limits; on violation, bump the
master at the offending level and repeat. Cap at ~3 iterations and log
non-convergence rather than silently accepting.

Document the constant-input-capacitance assumption in the code; it is what
makes the two recurrences separable.

#### Status: shadow mode landed, one modeling gap open

`LevelBuffering::select()` and `::solve()` implement the primitive and the
recurrence, and `TritonCTS::reportShadowBuffering()` runs them over the tree
CTS just built, seeded with the measured leaf load, reporting what they would
have chosen without changing anything (`-debug_level cts "shadow" 1`).

It runs end to end. Two things learned immediately:

1. **Topology levels outnumber labeled levels.** `jpeg_sky130hd` has 7 levels
   of topology but only 4 carry a `setTreeLevel` label, because the label is
   applied only to branches that end up with sinks. Seeding the recurrence at
   `info.size()-1` found no load at all. It now solves over the labeled depth,
   so the recurrence and its seed describe the same tree.

2. **`select()` does not yet decide buffer offsets, and offsets are what set
   the parent's load.** The current model puts a buffer at the head of each
   segment, so a parent sees `fanout * C_in` and nothing else — 4.456e-15 on
   `jpeg_sky130hd`, against measured level loads 20x - 30x that. Head placement
   is a defensible choice (it decouples levels), but it is *a different tree*
   from the one CTS builds with fractional offsets, so the `model load` column
   is not yet comparable to `lut load`.

   `offsets` is now part of `Plan`, fixed at head placement — a buffer on the
   parent's branching point, then equal spans. That is deliberate: the parent
   sees only `C_in` and no wire of this segment, so each level's delay depends
   solely on its own geometry, which is the decoupling a skew-driven tree
   wants. It does mean level *loads* are permanently incomparable between the
   two schemes, so the shadow report compares **per-path** quantities instead.

#### Shadow results: the model wants more buffers, as predicted

```
design                 clock            lut buf/path  model buf/path   delta
jpeg_sky130hd          clk                         3               5    +67%
aes_sky130hd           clk                         2               4   +100%
ibex_sky130hd          clk_i_regs                  1               4   +300%
ibex_sky130hd          core_clock_gate_i.clk_o     1               3   +200%
tinyRocket_nangate45   clock_regs                  1               3   +200%
```

Consistent with the phase-0 prediction: the LUT under-estimates level load by
1.5x - 5.7x, so a load-driven pass buys more buffering. The sign is right on
every real design.

#### But master selection is untestable as ORFS is configured

The model picks `count = 1` at every level of every design — because the flow
passes a **single-cell buffer list**: `set cts_buffer "sky130_fd_sc_hd__clkbuf_4"`
in the platform vars, handed to CTS as both `-root_buf` and `-buf_list`. With
one master and segments shorter than its max wire length, `select()` has
essentially nothing to choose; it degenerates to "one buffer per level".

That matters for validation. The whole point of load-driven selection is
picking *drive strength* against a known load, and with one available drive
strength that half of the work cannot show any benefit at all. Before
concluding anything from an ORFS run, either:

* give CTS a multi-drive-strength `-buf_list`, or
* let it infer one (`Resizer::inferClockBufferList`, already wired up at
  `TritonCTS.cpp:676` for the case where no list is supplied),

and compare against the single-cell baseline. Otherwise the measurement
answers a narrower question than the one being asked.

#### Measured: inference helps on sky130hd, hurts on nangate45

Dropping `-root_buf`/`-buf_list` so CTS infers its own list
(`Resizer::inferClockBufferList`), against the flow's explicit single cell:

```
design                clock         cfg       cand lut/path mdl/path   mdl delay tree bufs  master
aes_sky130hd          clk           explicit     1        2        4   9.403e-10       184  clkbuf_4
aes_sky130hd          clk           inferred     5        2        3   5.606e-10        96  clkbuf_16
jpeg_sky130hd         clk           explicit     1        3        5   1.427e-09      1343  clkbuf_4
jpeg_sky130hd         clk           inferred     5        3        5   9.414e-10       619  clkbuf_16
ibex_sky130hd         clk_i_regs    explicit     1        1        4   7.433e-10       531  clkbuf_4
ibex_sky130hd         clk_i_regs    inferred     5        0        1   2.585e-10       218  clkbuf_16
aes_nangate45         clk           explicit     1        0        1   5.604e-11        58  BUF_X4
aes_nangate45         clk           inferred     3        1        3   1.351e-10       103  CLKBUF_X3
tinyRocket_nangate45  clock_regs    explicit     1        1        3   1.227e-10       313  BUF_X4
tinyRocket_nangate45  clock_regs    inferred     3        1        3   1.808e-10       605  CLKBUF_X3
```

`tree bufs` is the whole tree the existing LUT path built, so most of this is
a property of *today's* CTS, not of the new model.

* **sky130hd: inference is a large win.** Buffer count roughly halves (aes
  184 -> 96, jpeg 1343 -> 619, ibex 531 -> 218) and model path delay drops
  34% - 65%, because inference offers `clkbuf_16` where the flow pinned
  `clkbuf_4`.
* **nangate45: inference is a loss.** aes 58 -> 103 buffers and tinyRocket
  313 -> 605, because inference picks the weak `CLKBUF_X2/X3` clock buffers
  where the flow's hand-chosen `BUF_X4` is stronger.

So the explicit selection cannot simply be deleted from `flow.tcl`. It is
carrying real value on nangate45 and real cost on sky130hd. Tie the change to
the new method and validate per platform, or fix `inferClockBufferList` on
nangate45 first.

##### Root cause: the inference ladder is exclusive, not additive

`Resizer::inferClockBufferList` (`src/rsz/src/Resizer.cc:6639`) walks a strict
priority ladder and takes **the first non-empty set**:

1. liberty `is_clock_cell` attribute
2. LEF input pin with `USE CLOCK`
3. user-configured string / footprint
4. name contains `CLKBUF`
5. name contains `BUF`
6. all candidates

On nangate45, rule 4 fires — confirmed with
`-debug_level RSZ inferClockBufferList 1`, which reports only
`CLKBUF_X1/X2/X3 found by 'CLKBUF' pattern match`. Every `BUF_X*` cell is then
discarded, and that is where the drive range goes:

| cell | area | input cap (proxy for drive) |
|---|---|---|
| CLKBUF_X1 | 0.80 | 0.780 |
| CLKBUF_X2 | 1.06 | 1.406 |
| **CLKBUF_X3** | **1.33** | **1.421** |
| BUF_X4 | 1.86 | 3.402 |
| BUF_X8 | 3.46 | 6.585 |
| BUF_X32 | 13.03 | 26.704 |

The whole CLKBUF family tops out around the drive of a `BUF_X2` — weaker than
the `BUF_X4` the flow picks by hand — and the ladder throws away an 18.8x
range of stronger cells above it. That is exactly the 58 -> 103 and 313 -> 605
buffer-count regressions.

Sky130hd does not hit this because its clock family (`clkbuf_1` through
`clkbuf_16`) spans a useful range on its own.

The ladder's exclusivity made sense when the consumer could not choose between
candidates: hand it a small curated list and hope. With load-driven,
area-aware selection the incentive inverts — more candidates is strictly
better, since the selector now has a reason to prefer a small cell. Options,
cheapest first:

* **Warn** when the matched family's maximum drive is far below what other
  candidates offer. Makes a silent, consequential choice visible.
* **Extend** the selected set with stronger candidates above the matched
  family's ceiling, rather than replacing it.
* **Hand over all candidates** and let selection do its job — but note true
  clock cells are picked for balanced rise/fall, and mixing in general buffers
  may cost duty-cycle quality that none of these metrics capture. That
  trade-off should be measured, not assumed.

This is a pre-existing rsz issue, independent of this work, but it will
contaminate the ORFS validation if left alone.

##### Implemented: extend past the ceiling, and warn

`inferClockBufferList` now keeps the matched family and appends any candidate
that drives harder than the strongest cell already in it, ranked by
`LibertyPort::driveResistance`. It warns when it does (RSZ-111), so a
consequential choice is no longer silent:

```
[WARNING RSZ-0111] Inferred clock buffer list tops out at CLKBUF_X3; adding 4
stronger buffer(s) the name match excluded: BUF_X16 BUF_X32 BUF_X4 BUF_X8.
```

Correctly a no-op on sky130hd, whose clock family already spans the range.

**But it must not land on its own.** With today's LUT-based selector, more
candidates simply means the strongest one gets used everywhere:

| aes_nangate45 | buffers | cell | clock buffer area |
|---|---|---|---|
| explicit `BUF_X4` | 58 | BUF_X4 | 107.9 |
| CLKBUF-only inference | 103 | CLKBUF_X3 | 137.0 |
| **extended inference** | **29** | **BUF_X32** | **377.9 (3.5x)** |

tinyRocket_nangate45 is the same shape: 323 x `BUF_X4` (600.8) becomes 94 x
`BUF_X32` (1224.8), roughly 2x the area.

Buffer *count* drops sharply, which looks like a win and is not: the existing
selector has no area term, so handed a bigger cell it simply takes it. Slew
stays met and the one max-cap violation (`wire694/Z`, -33.25) is byte-identical
in the baseline, so it is pre-existing and unrelated -- the cost here is area
and power, not constraints.

This is the clearest argument yet for the delay-budget/minimum-area objective:
the extension is only safe once the consumer has a reason to prefer a small
cell. Land the two together, and treat "fewer buffers" as a metric that must
always be read alongside area.

#### The objective: delay budget, then minimum area

Minimizing delay alone always picks the largest cell that fits — drive
strength buys delay monotonically and nothing pushes back — and a clock
network is a large share of dynamic power, so that is the wrong answer.

`select()` now finds the best achievable delay, then takes the **cheapest plan
within `kDelayTolerance` (5%) of it**. This deliberately avoids inventing a
weighting constant between seconds and area: there is no principled exchange
rate, and a budget expresses the real preference better than a scalarization.
Insertion delay in a clock tree is not a timing path, so a few percent is
cheap; the power is not. Slew and capacitance limits are hard constraints
either way, now checked per stage in `evaluate()` against the cell's liberty
`slewLimit`/`capacitanceLimit` (a zero limit means *unconstrained*, not zero).

Effect on sky130hd with the inferred list, against the delay-only objective:

| clock | delay-only | area-aware | delay cost | area |
|---|---|---|---|---|
| aes_sky130hd clk | 5.606e-10, all clkbuf_16 | 5.756e-10, 16/8/16 | +2.7% | 75.0 -> 63.8 (-15%) |
| jpeg_sky130hd clk | 9.414e-10, all clkbuf_16 | 9.563e-10, 16/16/8/8/16 | +1.6% | 125.0 -> 102.6 (-18%) |
| ibex core_clock_gate | 5.031e-10, clkbuf_16 | 5.164e-10, all clkbuf_8 | +2.6% | 75.0 -> 41.3 (-45%) |

It also still discriminates at the small end — `clkbuf_2` for ibex's 13600 dbu
`clk_i`. So the selection is now genuinely load-driven in both directions
rather than saturating at the top of the library.

`kDelayTolerance` is the one tunable knob in the objective and the obvious
thing to sweep during ORFS validation.

#### First A/B with the model actually building the tree

`-buffering model` now drives construction: `applyModelBuffering()` solves the
recurrence after the level loop has fixed the geometry, attaches a plan to each
`LevelTopology`, and `SegmentBuilder::build()` places from the plan's offsets
and master instead of from LUT wire segments. Geometry is untouched, so the
two paths are directly comparable.

Same checkpoint, `-buffering lut` vs `model`, flow's explicit single-cell
buffer list:

```
design                 bufs lut bufs mdl skew lut skew mdl lat lut lat mdl   viol
aes_sky130hd                184      186     0.27     0.20    1.66    1.48    0/0
jpeg_sky130hd              1343     1447     0.27     0.25    2.18    1.75    0/0
ibex_sky130hd               531      563     0.25     0.31    1.81    1.68    0/0
aes_nangate45                58       60     0.02     0.02    0.17    0.19    1/1
tinyRocket_nangate45        313      339     0.03     0.04    0.23    0.25    1/1
gcd_nangate45                 5        7     0.00     0.00    0.05    0.07    0/0
aes_asap7                   134      144    11.37    11.72  119.76  135.39    1/1
```

**This is a mixed result, not a win.**

* sky130hd improves: latency down 7% - 20% on all three, skew down on aes
  (-26%) and jpeg (-7%), up on ibex (+24%).
* nangate45 and asap7 regress on latency: +9% to +13%, with skew flat or
  slightly worse.
* Buffer count rises 1% - 8% everywhere.
* Violation counts are unchanged (the 1s are the pre-existing `wire694`-class
  violations present in both).

#### Diagnosis: the model cannot choose "no buffer"

`select()` computes `min_count = max(1, ceil(length / maxWireLength))`, so the
floor is one buffer per level, and head placement then puts it at every
branching point. The LUT path frequently chooses **zero** buffers on a level —
visible as `lut buf 0` throughout the shadow tables — letting a short, lightly
loaded segment run as plain wire.

So on every design the model adds one to two extra stages per root-to-sink
path, and each stage costs a gate delay. Where the tree was under-buffered
(sky130hd, whose loads are 1.5x - 5.7x the assumed constant) that trade pays
off. Where it was already adequately buffered (nangate45, asap7) it is pure
added latency, which is exactly the pattern in the table.

Allowing `count = 0` — evaluate the segment as pure wire driving the load, and
let it compete with the buffered options — is the next fix and should be done
before any ORFS run. It is also the correct behavior on its own terms: a
buffer that does not pay for its own delay should not be inserted.

#### `count = 0` implemented — and it broke the formulation open

With the unbuffered option competing on equal terms:

```
design                          bufs            skew           latency   viol
                          lut -> mdl      lut -> mdl        lut -> mdl
aes_sky130hd             184 ->  172   0.27 -> 0.23   -15%    1.66 ->  2.12   +28%    0/0
jpeg_sky130hd           1343 -> 1321   0.27 -> 0.17   -37%    2.18 ->  6.38  +193%    0/2
ibex_sky130hd            531 ->  519   0.25 -> 0.16   -36%    1.81 ->  2.17   +20%    0/0
aes_nangate45             58 ->   58   0.02 -> 0.01   -50%    0.17 ->  0.19   +12%    1/1
tinyRocket_nangate45     313 ->  309   0.03 -> 0.03    +0%    0.23 ->  0.31   +35%    1/1
gcd_nangate45              5 ->    5   0.00 -> 0.00    +0%    0.05 ->  0.05    +0%    0/0
aes_asap7                134 ->  130  11.37 ->11.34    -0%  119.76 ->124.67    +4%    1/1
```

**Skew improved everywhere** — up to -50%, no regressions, including the ibex
case that got worse before. But latency exploded (+193% on jpeg) and jpeg
picked up two constraint violations.

##### The greedy per-level rule is unsound

The unbuffered option has **no gate delay**, so its segment delay is always
lower than any buffered alternative, and its area is zero. It therefore
dominates on both terms of the objective and wins almost every time.

That is not a bug in the objective; it is a hole in what the objective can
see. A buffer's value is not local. It *isolates load*: with no buffer at the
head, `in_cap` becomes the whole segment's wire plus everything downstream,
and the cost of driving that lands on the **parent** level. Pass B runs
leaf-to-root, so when level k is chosen, level k-1 has not been evaluated yet
and the cost it will pay is invisible. Each level greedily minimizes its own
delay and pushes the bill upward.

The buffer counts confirm the mechanism: only 12 fewer buffers on aes (184 ->
172) for +28% latency, and 22 fewer on jpeg for +193%. Those removals are in
the *trunk*, which attribution showed is 9% - 16% of cells but 67% - 83% of
path depth — so each one has outsized reach.

##### What this means for the plan

The claim that the load recurrence "is solvable in a single bottom-up pass"
holds for **evaluation** and not for **optimization**. Given a choice per
level, the loads follow exactly. But *choosing* greedily per level is not
sound, because the choice at level k changes the cost at level k-1.

The correct structure is to carry a set of non-inferior `(in_cap,
cumulative_delay)` options up from the leaves and let each parent pick against
the whole frontier — which is precisely van Ginneken's option-set DP, the
thing this plan deferred to phase 5 as "only needed where symmetry breaks".
It is needed for the symmetric case too, and it is needed now.

`rsz::Rebuffer` implements this machinery for a general Steiner tree. It turned
out not to be the right thing to reuse: because the H-tree is symmetric, the
levels form a **chain**, not a tree, so the DP is a one-dimensional recurrence
with Pareto pruning — about 60 lines in `LevelBuffering`, against promoting
`BufferedNet`, arranging friend access and replacing a slack-based objective.
`Rebuffer` stays in reserve for where symmetry genuinely breaks, which restores
the original phase-5 boundary.

#### The DP alone changed nothing — the blind spot had moved, not gone

First run of the chain DP reproduced the greedy numbers almost exactly (jpeg
still +193%). The reason is worth recording, because it is the same mistake in
a different place: **nothing was charging for the load at the top of the
chain.** An all-unbuffered chain accumulates enormous capacitance, presents it
to `frontier[0]`, and scores a *lower* total than a buffered chain — because no
level pays for it and the root driver was not modeled at all.

Adding a root charge (the fastest available master driving `frontier[0]`'s
`in_cap`, a lower bound on what the real root driver pays) closes it:

```
design                   bufs lut->mdl         skew lut->mdl         latency lut->mdl   viol
aes_sky130hd              184 ->   176     0.27 ->   0.21   -22%       1.66 ->     1.47   -11%    0/0
jpeg_sky130hd            1343 ->  1405     0.27 ->   0.31   +15%       2.18 ->     1.68   -23%    0/0
ibex_sky130hd             531 ->   527     0.25 ->   0.33   +32%       1.81 ->     1.63   -10%    0/0
aes_nangate45              58 ->    58     0.02 ->   0.02    +0%       0.17 ->     0.17    +0%    1/1
tinyRocket_nangate45      313 ->   317     0.03 ->   0.03    +0%       0.23 ->     0.20   -13%    1/1
gcd_nangate45               5 ->     5     0.00 ->   0.00    +0%       0.05 ->     0.05    +0%    0/0
aes_asap7                 134 ->   130    11.37 ->  11.58    +2%     119.76 ->   113.51    -5%    1/1
```

* **Latency: improved or flat everywhere** — -5% to -23%, no regressions.
* **Violations: back to parity** on every design; jpeg's two are gone.
* **Buffer count: within +-5%.**
* **Skew: regresses on jpeg (+15%) and ibex (+32%)**, improves on aes_sky130hd
  (-22%), flat elsewhere.

Skew looked like the outstanding regression. Measuring the distribution rather
than the reported pair changed that conclusion.

#### Arrival spread: measure the distribution, not the worst pair

`report_clock_skew` names a **single pair of sinks**, which can move between
runs while the bulk of the tree is unchanged. `-debug_level cts "skew" 1` now
walks root-to-sink, takes the timer's arrival at each stage, and attributes
each per-stage delta to the region of the buffer that drove it — reporting the
distribution over all sinks, split into trunk and leaf.

**Measure it after `detailed_placement`, not inside CTS.** `legalizeOneBuffer`
runs *during* CTS and only snaps buffers off blockages (gated on
`obsAware_`); the real legalization of every clock buffer is
`detailed_placement`, which `flow.tcl` runs immediately after
`repair_clock_nets`. An in-CTS report therefore measures a placement the flow
is about to change. `reportArrivalSpread()` is exposed as
`cts::report_arrival_spread` for that reason, with the region classification
and sink list snapshotted before the `TreeBuilder`s are destroyed.

Spread is p95 - p5, in seconds, measured post-DPL:

| design / clock | reported skew | total spread | trunk spread | leaf spread |
|---|---|---|---|---|
| jpeg_sky130hd clk | +12% | 1.481e-10 -> 1.685e-10 (**+14%**) | 1.006e-10 -> 1.254e-10 (**+25%**) | 5.04e-11 -> 5.28e-11 (+5%) |
| ibex clk_i_regs | +23% | 1.447e-10 -> 1.089e-10 (**-25%**) | 8.93e-11 -> 6.67e-11 (-25%) | 5.59e-11 -> 4.14e-11 (-26%) |
| ibex core_clock_gate | — | 1.506e-10 -> 1.242e-10 (-18%) | 1.073e-10 -> 8.20e-11 (-24%) | 4.25e-11 -> 4.62e-11 (+9%) |
| aes_sky130hd clk | -19% | 1.746e-10 -> 1.515e-10 (-13%) | 1.076e-10 -> 8.43e-11 (-22%) | 6.05e-11 -> 5.66e-11 (-6%) |

DPL moves the numbers only slightly against the pre-DPL measurement (jpeg
+17% -> +14%, ibex -26% -> -25%), so the conclusions below were not an artifact
of measuring too early — but they are now measured where the flow actually
lands.

Three conclusions:

1. **ibex's "+32% skew regression" is an artifact.** Its actual arrival
   distribution *improved* 26%, in both regions. `report_clock_skew` moved to a
   different sink pair. Validating the metric before chasing it was worth
   doing — one of the two regressions was not real.

2. **The leaf region is exonerated, so the scope boundary holds.** Leaf spread
   moves +2% on jpeg and improves on ibex and aes. The trunk change is not
   leaking into the leaf region, and the decision to leave leaf code alone
   stands.

3. **jpeg's regression is real and is entirely in the trunk**: +26% spread
   while the leaf is flat. Note the trunk mean *fell* over the same change
   (1.771e-9 -> 1.406e-9), so relative spread nearly doubled, 5.8% -> 9.1%.

##### Next: why do uniform per-level plans give non-uniform branch delays?

Every branch at a level gets the same master and the same offsets, so trunk
spread should be near zero — yet it is 1.0e-10 even in the LUT path. The
spread must come from per-branch *geometry*: branches at one level differ in
actual routed length, and `legalizeOneBuffer` moves buffers off their intended
positions by differing amounts.

`legalizeOneBuffer` is not the culprit: it only moves buffers sitting on
blockages, and the post-DPL numbers barely differ from the pre-DPL ones, so
displacement is not what is varying.

The remaining candidate is that branches at one level differ in *routed
length*, and that buffers linearize delay against length: a segment carrying
fewer or weaker stages has delay growing super-linearly, so the same
per-branch length variation produces a larger delay variation. jpeg has the
longest segments of the set and is the only design affected, which fits.

##### Measured: length is not the driver

`cts::report_branch_length_delay` records every trunk stage's physical span and
the delay the timer attributes to it, deduplicated by driving instance and
bucketed by depth from the root.

```
jpeg_sky130hd, lut                      jpeg_sky130hd, model
 level   n  len spread  dly spread corr  level   n  len spread  dly spread corr
     1   2        3000  5.9959e-12 -1.00     1   4       66767  1.4120e-11 +0.29
     2   4       62669  9.6440e-12 +0.67     2  16       48128  1.0044e-11 +0.32
     3  16       63761  1.2306e-11 +0.26     3  64       33830  4.8849e-12 +0.30
     4 128       42940  2.3874e-11 +0.21     4 128       42723  2.5405e-11 +0.18
```

**Correlation between stage length and stage delay is weak — +0.18 to +0.35 in
both modes.** Length variation is real but it is not what determines the delay
variation, so the "buffers linearize delay against length" hypothesis is
wrong, and an objective term penalizing length sensitivity would be aimed at
the wrong thing.

Two other things fall out:

* The deepest trunk level is nearly identical between modes — n=128, length
  spread 42940 vs 42723, delay spread 2.39e-11 vs 2.54e-11. Whatever widens
  jpeg's trunk spread is not happening there.
* The model places more trunk stages overall (212 vs 150).

**Caveat on this measurement:** the level index is depth-from-root *within each
sink's own chain*, and chains differ in length between branches, so a given
index does not always name the same geometric level. The pooled correlation is
sound; the per-level rows should not be read too closely, and the differing
`n` between modes is partly this artifact rather than pure structure.

##### Next candidate: per-branch load, not per-branch length

The model assumes one load per level — `fanout * in_cap`, uniform across every
branch. But branches at a level drive different downstream subtrees: sink
distribution is not uniform, so actual per-branch load varies even when the
plan does not. That would produce delay variation uncorrelated with length,
which is exactly what was measured.

If that holds, it is a more fundamental finding than a tuning issue: a *uniform
per-level plan cannot equalize delay across non-uniform branches*, and the
trunk would need per-branch selection rather than per-level. The recurrence
would take a load per branch instead of a scalar per level.

##### Confirmed: load explains the delay variation, length does not

Same walk, now correlating stage delay against both the stage's length and the
load its driver actually sees:

```
                          pooled corr(length, delay)   pooled corr(load, delay)
jpeg_sky130hd  lut   151 stages         +0.47                    +0.95
jpeg_sky130hd  model 213 stages         +0.53                    +0.82
aes_sky130hd   lut    29 stages         +0.35                    +0.91
aes_sky130hd   model  21 stages         +0.14                    +0.91
```

Per level the load correlation is frequently +0.91 to +1.00. **Per-branch load
variation is what drives per-branch trunk delay variation**, and it is not
close: r ~ 0.9 for load against r ~ 0.2 - 0.5 for length.

##### What this means

The H-tree's geometry is symmetric, but its *sink population is not*. Branches
at one level drive different numbers of sinks in different spatial
distributions, so they present materially different loads — jpeg's deepest
trunk level shows a load spread of 1.8e-14 F across 128 branches. A plan that
is uniform per level therefore cannot equalize delay across those branches, and
the residual shows up directly as skew.

This applies to **both** engines. The LUT path is uniform per level too, which
is why its trunk spread is already 1.0e-10 rather than zero. The load-driven
model inherits the same limitation because `solve()` takes one scalar load per
level (`fanout * in_cap`).

So the assumption stated at the top of this plan — that symmetry delivers
matched branches and skew therefore lives in the leaf region — is **wrong for
real designs**. It holds for the geometry and fails for the loads.

Fixing it means per-branch selection: the recurrence takes a load per branch
rather than a scalar per level, and branches at a level may end up with
different masters or buffer counts. That is a change in the shape of
`LevelBuffering::solve()`, not a tuning knob, and it is where the symmetry
argument for preferring a chain DP over full van Ginneken finally breaks down —
per-branch selection over a branching tree *is* the general problem, which
brings `rsz::BufferedNet` and `Rebuffer` back into scope for real.

##### Tried first: keep symmetry, choose drivers that are flat against load

Before per-branch selection, the cheaper idea: keep one plan per level, but
measure the branch-to-branch load spread and prefer plans whose delay varies
least across it. A stronger driver has lower output resistance, so its delay is
flatter against load; that should absorb the variation without giving up
symmetry or runtime. Implemented as `Plan::sensitivity` (delay at
mean+sigma minus delay at mean-sigma, two extra `bufferDelay` calls per
candidate), carried as a fourth Pareto axis and used as the root objective.

**It did not work.**

| | trunk spread vs lut |
|---|---|
| chain DP, area objective | jpeg +25%, aes -22% |
| + sensitivity objective, spread at every level | jpeg **+30%**, aes -14% |
| + sensitivity objective, spread at deepest level only | jpeg +25%, aes -22% |

Applying the spread at every level made jpeg *worse*. The reason is a modeling
error on my part: with head placement, an upper level drives the next level's
head buffer *pin*, which is uniform by construction — only the deepest trunk
level drives the non-uniform leaf clusters. Feeding sink-count spread into
levels whose load does not actually vary pushed the choice toward stronger
drivers for no benefit.

Corrected to apply only at the deepest level, the result is **identical to not
doing it at all**. So the sensitivity term is neutral: either it is too weak to
change the choice at the one level where the spread is real, or the choice
there is already pinned by the delay budget and the cap limits.

It stays in the code as a *tie-break* below area — it is the right preference
among otherwise-equal plans, and it costs 340 ns per candidate — but it is not
a solution to trunk skew.

##### The leaf load was wrong by 3x - 30x, and fixing it made results worse

The other half of the idea: replace the nominal leaf load with a measured
average. The old figure, `sinkBufferInputCap * clusterSize`, conflated the
*size* of a cluster with the *number* of clusters a branch drives — unrelated
quantities. The H-tree is built over clustered sinks, so a deepest-level branch
drives (clusters under it) leaf buffer pins, and `computeBranchingPoints` has
already assigned those to branches before buffering is chosen. Measured:

| design | measured | nominal | error |
|---|---|---|---|
| jpeg_sky130hd | 2.075e-14 (9.3 clusters/branch over 128) | 6.684e-14 | 3.2x high |
| aes_sky130hd | 2.158e-14 (9.7 clusters/branch over 16) | 6.684e-14 | 3.1x high |
| ibex_sky130hd | 2.228e-15 (1.0 cluster/branch) | 6.684e-14 | **30x high** |

Correcting it made the quality metrics **worse**:

| trunk spread vs lut | inflated load | corrected load |
|---|---|---|
| jpeg_sky130hd | +25% | +25% |
| aes_sky130hd | -22% | **+1%** |
| ibex clk_i_regs | -25% | **+2%** |
| ibex core_clock_gate | -24% | -14% |
| aes_asap7 skew | 11.58 | **14.30** |

That is worth stating plainly: **the earlier improvements were substantially an
artifact of over-estimating the load.** A load 3x - 30x too high buys stronger
and more numerous buffers, which lowers driver output resistance, which flattens
delay against the real load variation. The wrong number was acting as an
undeclared robustness margin.

The corrected value stays, because keeping a knowingly wrong input that happens
to flatter the results would make every subsequent measurement misleading. But
it means the honest baseline for this work is weaker than the numbers reported
above it.

It also says something about the objective: it optimizes delay and area within
a budget and has **no term rewarding robustness**, so nothing replaces the
margin the error was silently providing.

That suggested the sensitivity term might have been neutral only because the
inflated load was already supplying margin. Re-tested with the corrected load:
**identical numbers**, so that explanation is wrong too. Sensitivity is
genuinely neutral here.

##### Explicit robustness: `-buffering_load_derate`

Rather than infer margin from a bug, declare it. `-buffering_load_derate`
multiplies the load the recurrence plans against, defaulting to 1.0. Swept
against the LUT baseline:

```
jpeg_sky130hd  (lut: 1343 bufs, trunk 1.006e-10, skew 0.26, lat 2.14)
 derate   bufs  trunk spread   vs lut   skew  latency
    1.0   1405     1.254e-10     +25%   0.29     1.70
    2.0   1405     1.254e-10     +25%   0.29     1.70
    3.0   1405     1.254e-10     +25%   0.29     1.70
    5.0   1341     1.326e-10     +32%   0.30     1.65

aes_sky130hd   (lut: 184 bufs, trunk 1.076e-10, skew 0.27, lat 1.66)
    1.0    180     1.083e-10      +1%   0.24     1.67
    2.0    176     8.432e-11     -22%   0.22     1.48
    3.0    176     8.432e-11     -22%   0.22     1.48
    5.0    176     8.432e-11     -22%   0.22     1.48

ibex_sky130hd  (lut: 531 bufs, trunk 8.927e-11, skew 0.26, lat 1.81)
    1.0    543     9.132e-11      +2%   0.34     1.74
    2.0    527     6.672e-11     -25%   0.32     1.63
    3.0    527     6.672e-11     -25%   0.32     1.63
    5.0    527     6.672e-11     -25%   0.32     1.63
```

**A derate of 2 recovers the earlier results on aes and ibex exactly, and it is
not a trade — spread, latency and buffer count all improve together** (aes 180
-> 176 buffers, latency 1.67 -> 1.48; ibex 543 -> 527, 1.74 -> 1.63). It
saturates immediately: 2, 3 and 5 are identical, so this is a threshold effect
rather than a continuum, and 5 starts to hurt jpeg.

**jpeg is untouched by it** — 1.0 through 3.0 are byte-identical. So jpeg never
benefited from the inflated load either, and its +25% trunk regression has a
different cause that remains undiagnosed.

##### Full coverage overturns the derate=2 conclusion

The sweep above covered three sky130hd designs. Run across all 13 checkpoints
x {lut, derate 1/2/3}, trunk spread vs the LUT path:

```
design                 derate=1.0  derate=2.0  derate=3.0
aes_asap7                   +15%       +15%        -6%
aes_nangate45                -8%        -8%        -8%
aes_sky130hd                 +1%       -22%       -22%
aes_sky130hs                 +0%        +0%       -13%
ibex_sky130hd                +2%       -25%       -25%
ibex_sky130hs                -8%       -34%       -34%
jpeg_sky130hd               +25%       +25%       +25%
jpeg_sky130hs               -32%       -21%        +4%
tinyRocket_nangate45         +0%        +0%        +0%
gcd_* (4 designs)            +0%        +0%       0/+2%
```

| derate | better | worse | flat | median spread | median latency |
|---|---|---|---|---|---|
| 1.0 | 3 | 3 | 7 | +0% | +0% |
| 2.0 | 5 | 2 | 6 | +0% | +0% |
| 3.0 | 6 | 2 | 5 | +0% | +0% |

**The derate is not a general win.** Median effect is zero; it helps 5-6
designs, hurts 2, and does nothing on the rest. "Derate 2 recovers the results"
was true of the three sky130hd designs it was measured on and does not
generalize.

Worse, **the best derate is design-specific and inconsistent**:
`aes_sky130hd` and `ibex_*` want >= 2, `aes_sky130hs` wants 3, and
`jpeg_sky130hs` is best at **1.0** and degrades monotonically as the derate
rises. There is no defensible universal value, which undermines shipping it as
a default at all.

**jpeg's regression is a sky130hd property, not a jpeg property.**
`jpeg_sky130hs` — same design, sibling PDK — *improves* 32% at derate 1.0.
That kills the "jpeg has the longest segments" framing and means the outlier
is the hd variant specifically.

Two further notes on coverage:

* **Five of the 13 checkpoints carry no signal.** The four `gcd` variants build
  5-buffer trees and `tinyRocket_nangate45` shows 0% spread change at every
  derate. They are worth keeping as crash tests but should not be counted as
  evidence.
* The violation column is **invalid for the sweep runs**: `sweep.sh` never
  calls `report_check_types`, so its zeros mean "not measured", not "none".
  Only the `ab.sh` lut/model pairs have real violation counts.

##### Diagnosis: the DP produces an alternating buffered/unbuffered pattern

Dumping the chosen plan per level (`-debug_level cts "shadow" 1`) on
`jpeg_sky130hd` at derate 1.0:

```
level   len(dbu)  fan   count        delay       in_cap             master
    0     353600    2       0   1.9963e-13   5.8941e-14       (unbuffered)
    1     353600    2       1   3.4656e-10   2.2280e-15 sky130_fd_sc_hd__clkbuf_4
    2     190400    2       0   6.4854e-14   3.3794e-14       (unbuffered)
    3     190400    2       1   2.2867e-10   2.2280e-15 sky130_fd_sc_hd__clkbuf_4
    4      81600    2       0   1.5612e-14   1.7029e-14       (unbuffered)
    5      81600    2       1   2.4343e-10   2.2280e-15 sky130_fd_sc_hd__clkbuf_4
    6      54400    2       0   2.4163e-14   2.9131e-14       (unbuffered)
```

**The pattern strictly alternates**, and it is self-reinforcing rather than
coincidental:

* A buffered level presents `in_cap` = one buffer pin, 2.23e-15 F.
* Its parent therefore sees `fanout * 2.23e-15` = 4.5e-15 F — almost nothing —
  so the zero-area unbuffered option wins easily.
* That unbuffered level presents wire + everything downstream, 5.9e-14 F, **26x
  larger**, which forces its own parent to buffer.

The consequence is that **essentially all trunk delay is concentrated in the
buffered stages**: 3.47e-10 + 2.29e-10 + 2.43e-10 = 8.2e-10 s across three
stages, against ~3e-13 s total for the four unbuffered ones. 99.96% of the
delay sits in three heavily loaded stages.

That is exactly the wrong shape for skew. Per-branch load variation acts on
those few stages with nothing to average against, whereas the same total delay
spread evenly over seven lightly loaded stages would let the variation
partially cancel. It also explains the derate's impotence on `jpeg_sky130hd`:
scaling the load 3x does not break the alternation, it just moves the numbers.

`jpeg_sky130hs` at derate 1.0 — its best configuration, -32% — is the one that
*escapes* the pattern, running levels 0 and 1 both unbuffered before its first
buffer; at derate 3.0 it falls into strict alternation and degrades to +4%.

##### What that implies

The objective optimizes **total** path delay and area and is entirely
indifferent to how delay is *distributed* across stages. Skew depends on the
distribution. An unbuffered stage costs ~0 delay and 0 area, so the delay
budget never pushes back on concentration — the budget is satisfied precisely
because the skipped stages are free.

The fix belongs in the objective or the constraints, not in a load derate:
bound the load any single stage may drive (beyond the cell's own limit), or
penalize variance of per-stage delay along the path. Either would force the
buffering to spread out. That is a smaller change than per-branch selection and
addresses a mechanism that is now measured rather than hypothesized.

##### Fix: `-buffering_max_load_ratio`, full 13-checkpoint sweep

Bound the load a single stage may drive as a fraction of the driving cell's
liberty `max_capacitance`. The unbuffered option has no driver, so it is
checked at the *parent*, where the driver is known and the child's `in_cap` is
part of the parent's stage load; if no candidate can drive it, the Pareto
frontier supplies a child that buffered.

Why the existing limits never bound: `clkbuf_4` on sky130hd has
`maxLoad` 5.17e-13 F, `maxWireLength` 3089um against ~354um segments, and a
1.5ns slew limit inherited from the library default. All three are an order of
magnitude away, which is exactly the freedom the alternation exploited.

Trunk spread vs the LUT path:

```
design                    r=1.0    r=0.2   r=0.15    r=0.1   r=0.05
aes_asap7                     -     +15%     +15%     +15%      -6%
aes_nangate45                 -     -36%     -36%     -36%     -36%
aes_sky130hd                +1%     -22%      -8%      -8%      +7%
aes_sky130hs                  -      +0%      +0%      +0%     +23%
ibex_sky130hd               +2%      +2%     -25%     -25%     -29%
ibex_sky130hs                 -      -8%     -34%     -34%     -31%
jpeg_sky130hd              +25%      -9%      -9%     -16%     -16%
jpeg_sky130hs              -32%     -24%     -30%     -29%     -31%
gcd_* (4), tinyRocket         -       +0%      +0%      +0%      +0%
```

Counting only the **8 designs that carry signal** (the four gcd variants and
tinyRocket build 5-buffer trees and never move), at ratio 0.10 - 0.15:

* **6 improve** — aes_nangate45 -36%, ibex_sky130hs -34%, jpeg_sky130hs -30%,
  ibex_sky130hd -25%, jpeg_sky130hd -16%, aes_sky130hd -8%
* **1 regresses** — aes_asap7 +15%
* **1 flat** — aes_sky130hs

That includes `jpeg_sky130hd`, which no derate value ever improved, and
`aes_nangate45` at -36%, its best result under any configuration. Median
latency change is 0%.

**0.05 overshoots**: median latency +12%, and aes_sky130hd (+7%) and
aes_sky130hs (+23%) turn negative. So the useful range is roughly 0.10 - 0.15
and there is a real optimum rather than the saturating step the derate showed.

Note the summary median over all 13 checkpoints reads +0%, which understates
this: five inert designs sit exactly at 0% and dominate the middle of the
distribution. Report the informative subset, or the metric hides the effect.

**Remaining regression: `aes_asap7`,** +15% at every useful ratio and only
negative at 0.05 where everything else degrades. asap7 is the most different
PDK in the set and deserves its own diagnosis rather than a tuning compromise.

##### With a real buffer list, the tuning does not transfer

Every sweep above ran with the flow's **single-cell** `-buf_list`, so `select()`
could only change buffer counts, never drive strength — the capability this
whole change exists to provide. Re-run with CTS inferring a multi-drive-strength
list (plus the rsz ceiling extension), **both arms using the same list** so only
the engine differs:

```
design                 cand   bufs lut->mdl   trunk vs lut   single-cell was
aes_asap7                12     46->46              +70%              +15%
aes_nangate45             7     29->29               +0%              -36%
aes_sky130hd              5     96->92               -8%               -8%
aes_sky130hs              5    102->98              -47%               +0%
ibex_sky130hd             5    218->214              -6%              -25%
ibex_sky130hs             5    222->218              +1%              -34%
jpeg_sky130hd             5    619->613             +41%              -16%
jpeg_sky130hs             5    615->619             +41%              -29%
```

3 better, 3 worse, 1 flat. **The ratio=0.10 optimum was overfit to the
single-cell configuration and does not survive** — the two jpeg designs go from
the largest wins to the largest regressions. Given a real choice of drive
strength the DP can answer a tight load bound by picking a stronger cell rather
than adding a stage, and the constraint that helped when only counts could move
now mis-steers.

##### The buffer list is worth far more than the buffering engine

Isolating the list change on the **unmodified LUT engine**:

```
design                    bufs        skew        latency    trunk spread
aes_sky130hd           184->96   0.27->0.12    1.66->0.85           -65%
aes_sky130hs          184->102   0.17->0.07    1.14->0.58           -61%
ibex_sky130hd         531->218   0.26->0.14    1.81->1.32           -65%
ibex_sky130hs         547->222   0.17->0.11    1.16->0.93           -73%
jpeg_sky130hd        1343->619   0.26->0.10    2.14->1.29           -65%
jpeg_sky130hs        1460->615   0.16->0.06    1.52->0.76           -75%
aes_nangate45           58->29   0.02->0.05    0.17->0.18          +249%
tinyRocket             313->87   0.03->0.03    0.23->0.19            -4%
```

Buffer count roughly halves, skew roughly halves, latency drops 20-45% and
trunk spread improves 61-75% — **on the existing CTS, with no algorithm change
at all**. The nangate45 spread regression is off a tiny absolute base
(8.1e-12 -> 2.8e-11, still ~4x smaller than any sky130 figure) and comes with
half the buffers.

That is the largest measured improvement anywhere in this work, and it is a
configuration change: stop pinning `-buf_list` to one cell, and let
`inferClockBufferList` (with the ceiling extension) supply a range. It should
be pursued independently of, and ahead of, the load-driven model.

Against that stronger baseline the model is currently **a wash**. Everything
above that reported model gains was measured against a baseline crippled by a
single-cell list.

##### Measured advantage: trunk area, 17% - 48% lower at matched buffer count

Buffer count has been the reported proxy throughout this document, and it hid
the one place the model clearly wins. The model has an area objective; the LUT
path has none and simply uses whatever master the buffer list offers. Real cell
area, both arms on the inferred list:

```
design            bufs lut->mdl        trunk area lut->mdl        total clock area
aes_sky130hd            96->92     3.253e+08->2.252e+08  -31%              -4%
jpeg_sky130hd         619->613     2.177e+09->1.126e+09  -48%              -7%
ibex_sky130hd         218->214     6.006e+08->5.005e+08  -17%              -2%
aes_asap7               46->46     2.070e+06->1.370e+06  -34%              -3%
aes_nangate45           29->29     1.564e+08->1.564e+08   +0%              +0%
```

Counts are within 1%, so this is entirely cell selection: the model picks the
smallest master meeting its constraints where the LUT takes what it is handed.
That is the load-driven selection doing exactly what it was built for, and it
is invisible in every count-based table above.

**Total clock-network area moves only 2% - 7%**, because the untouched leaf
region is 84% - 91% of the buffers and dominates the sum. That is not a
disappointment so much as a signpost: the trunk work is doing its job, and the
remaining area is all in the region this plan deliberately excluded.

`aes_nangate45` shows 0% with 7 candidates available — the model picked the
same cells the LUT did, so nothing was left on the table there.

##### Power follows area, but only partly

Per-region power from `sta::Sta::power()`, summed over the same snapshot as the
area figures:

```
design            bufs lut->mdl   trunk area   trunk power              total clk power
aes_sky130hd            96->92          -31%   2.710e-03->2.580e-03  -5%          -2%
aes_sky130hs           102->98          -31%   4.003e-03->3.773e-03  -6%          -2%
jpeg_sky130hd         619->613          -48%   6.865e-03->5.554e-03 -19%          -5%
ibex_sky130hd         218->214          -17%   1.098e-03->1.071e-03  -3%          -1%
aes_asap7               46->46          -34%   4.576e-04->3.889e-04 -15%          -2%
aes_nangate45           29->29           +0%   1.945e-03->1.945e-03  +0%          +0%
```

Trunk power drops 3% - 19%, roughly **a third to a half of the area saving**.
The gap is expected and worth stating rather than hoping otherwise: a clock
buffer's power is dominated by switching its *load* — wire capacitance plus
downstream pin capacitance — and that load is set by the topology, not by the
buffer's size. Only internal power and the buffer's own input capacitance scale
with the cell. Choosing a smaller master shrinks the silicon proportionally and
the switched capacitance only marginally.

Total clock-network power moves 1% - 5%, again because the untouched leaf
region dominates.

So the area result is real and the power result follows it, but "smaller cells
save clock power" is worth roughly a third of what the area figure suggests.

Caveat: this uses whatever activity the power engine derives for propagated
clock nets. It has not been cross-checked against `report_power`'s clock group,
which would be the way to confirm the activity assumptions are sane.

##### Runtime: real but small in absolute terms

Characterization against total CTS time:

```
aes_sky130hd    1.3s total, 0.7s characterization (58%)
jpeg_sky130hd   1.8s total, 1.1s characterization (58%)
ibex_sky130hd   1.4s total, 0.6s characterization (44%)
aes_asap7       1.7s total, 1.4s characterization (83%)
aes_nangate45   1.0s total, 0.7s characterization (69%)
```

Characterization is 44% - 83% of CTS, but CTS is 1 - 2s, so dropping it saves
0.6 - 1.4s — negligible against a flow that runs for minutes. Note the cost is
roughly *constant* rather than scaling with design size: the sweep is a fixed
grid whose cost tracks the buffer list (asap7's 12 candidates are the most
expensive), so the fraction shrinks further on larger designs.

The honest case for removing the LUT is therefore **not runtime**. It is the
machinery that goes with it: `createFakeEntries` and the length-quantization
floor, the `MAX_NORMALIZED_VAL` ceiling, the tolerance-relaxation fallback, the
`-tech_char_*` surface, and two selection axes that measurement showed carry no
information at all.

Two caveats before treating derate=2 as a default:

* The cell mix is unchanged — `clkbuf_4` throughout, just fewer of them —
  because the flow pins a **single-cell** buffer list. The derate is changing
  buffer *counts*, not drive strength. With a multi-drive-strength list it may
  behave quite differently, and that is the configuration the work is actually
  aimed at. Untested.
* "More conservative estimate produces fewer buffers and lower latency" is
  counter-intuitive enough to deserve an explanation before it is trusted. The
  likely reading is that at derate 1 the DP values isolation too little and
  distributes counts poorly across levels, but that is a hypothesis, not a
  measurement.

It also raises a question worth answering before building it: buffers that
differ between branches at a level trade skew against uniformity, and CTS's
existing skew story rests on branches being identical. Whether per-branch
selection actually reduces skew or just moves the variation around needs
measuring on a prototype before committing to the rewrite.

Default remains `-buffering lut`, so nothing ships in this state.

**Gate — the real decision point.** Compare against the phase-0 baseline.

*Predicted direction, from the phase-0 sweep — and it is depth-dependent.* The
constant is not uniformly low. On trees of >= 3 levels it under-estimates by
1.25x - 3.87x, so pass B will see more load and respond with stronger and/or
more buffers: **expect buffer count, area and power to go up on deep trees.**
On 1- and 2-level trees the constant frequently *over*-estimates (down to
0.22x), so those should get *less* buffering. A mixed-sign result across the
suite is the expected outcome, not a red flag.

Do not aggregate area or buffer count over the whole suite as a single number —
the two effects cancel and hide both. Bucket by tree depth.

Superseded by the real-design results: the under-estimate reaches 5.74x, and
within a single clock the ratio spans 0.94x to 5.74x. The error is scattered
across levels, not a uniform scale factor, so do not expect it to cancel in
skew.

Scope check before running this gate: level buffers are only 9% - 16% of
instances, so a suite-wide buffer-count or area delta will be swamped by the
untouched leaf region. Measure the level buffers specifically. The place to
look for improvement is insertion delay and skew, where levels are 67% - 83%
of the path.

How strongly it moves depends on margin. `array.tcl` has none of its
constraints violated today and 11% cap margin at the worst pin, so the
corrected load may change little there — the levels are already legal, just
legal by luck.

Judge on **skew distribution across the suite, not per-segment delay error**:
correlated model error is harmless here, discontinuous error is not. Note that
the current scheme is fictional but perfectly symmetric, so same-level branches
match by construction — the gain should be in insertion-delay *accuracy* and in
constraint headroom, with skew improving mainly at the leaves where real load
variation lives. If skew regresses, stop and reassess rather than pushing
through.

Do not use "max-cap/max-slew violations dropped" as the success criterion.
There are none to drop on `array.tcl`, and there may be none anywhere in the
suite.

### Phase 3 — Separate geometry from electrical; make depth a search

Split the level loop into pass A (pure geometry: bisect, emit branch points and
lengths, no electrical decisions) and passes B/C. With A electrically inert,
depth stops being a greedy stopping rule and becomes a cheap outer loop: run
A/B/C for D over a small range, keep the best on insertion delay and power.

The stop criterion becomes physical — minimum region size and minimum buffer
spacing — not table granularity.

#### Audit: what model mode still reads from TechChar

Before phase 4 can be scoped, which `techChar_` reads still affect model-mode
*output*? Classifying all 32 call sites in `HTreeBuilder`/`TreeBuilder`:

**Dead in model mode** — every LUT query (`getWireSegment`,
`forEachWireSegment`, `reportSegment`), `getActualMinInputCap()`,
`getMaxSegmentLength()`, `getMaxCapacitance()`, `getMaxSlew()`. These all feed
`computeLevelTopology`'s segment selection and `computeMinDelaySegment`, whose
output `applyModelBuffering()` overwrites wholesale. `SegmentBuilder`'s
`getWireSegment` at `:2582` is likewise unreachable once a plan is attached.
`getCapStepSize()` is instrumentation only.

**Live but not actually characterization-dependent** — `getLengthUnit()`, used
in 11 places for the whole coordinate system (`wireSegmentUnit_`, buffer
width/height normalisation, blockage scaling). `TechChar::create()` sets it as
`charBuf_->getHeight() * 10 / 2` (`TechChar.cpp:593`) — pure geometry off the
buffer master, computed before any sweep runs. Replaceable with a one-line
formula.

**Live and genuinely characterization-derived — exactly one:**
`getMinSegmentLength()` at `HTreeBuilder.cpp:1243`, feeding
`minLengthSinkRegion_`, which gates the level-loop stop criterion and the
`segmentLength` rounding — and therefore the level lengths
`applyModelBuffering()` plans against.

But follow the arithmetic and even that dissolves. `minSegmentLength_` is the
shortest characterized wirelength, and `wirelengthsToTest_` starts at exactly
one `wireSegmentUnit`, so it normalises to 1 and `toInternalLengthUnit()`
scales it by `lengthUnitRatio_ = wireSegmentUnit / lengthUnit_` = 2 by default.
So `minSegmentLength_` = 2 and `minLengthSinkRegion_` = 4 internal units =
`2 * bufferHeight * 10` dbu.

Confirmed against the data: sky130 rows are 2720 dbu, giving `lengthUnit` =
13600, and every observed level length is a multiple of it — 54400, 81600,
190400, 353600 — with the shortest exactly 4 units. **The one remaining
dependency is a geometric constant wearing a characterization costume.**

Consequences:

* Phase 4 is far smaller than this plan assumed. Deleting `TechChar` from the
  model path means replacing two formulas (`lengthUnit`, `minLengthSinkRegion`)
  with direct expressions in buffer height, not re-deriving anything measured.
* The caveat is `-wire_unit`. Set explicitly, `lengthUnitRatio_` is no longer 2
  and `minSegmentLength_` stops being a constant, so model-mode geometry would
  move with it. That is the single channel a `-wire_unit` sweep would exercise,
  and it only opens when the user overrides the default.
* The `createFakeEntries` branch (`:1257`) is dead in model mode as a LUT
  operation but its **side effect is live**: it also sets
  `minLengthSinkRegion_ = 1`, which changes tree depth. That assignment has to
  survive, or be replaced, even though the fake entries themselves do not.

#### `minLengthSinkRegion_ = 1` in model mode: quality-neutral, removes the last dependency

The floor existed only because the LUT had no entries below `minSegmentLength`
— which is why tripping it calls `createFakeEntries` and then sets
`minLengthSinkRegion_ = 1` for every remaining level anyway. Any design deep
enough to trip it already runs at 1 for most of its tree, so "always 1" removes
a transient rather than introducing a regime.

Measured, model mode, floor vs 1:

| design | with LUT floor | with =1 |
|---|---|---|
| aes_sky130hd | -8% | -8% |
| aes_sky130hs | -47% | -51% |
| jpeg_sky130hd | +41% | +43% |
| ibex_sky130hd | -6% | -9% |
| aes_asap7 | +70% | +75% |
| aes_nangate45 | +0% | +0% |

Trunk spread moves at most 5 points with no consistent direction; trunk area
and power are identical. So it is **quality-neutral and decoupling-positive**:
adopt it for the second reason, not the first.

Effects worth knowing:

* Segment length quantization becomes `width/2` at unit granularity instead of
  even multiples of `lengthUnit`.
* The level-loop stop criterion becomes sink-count only
  (`isNumberOfSinksTooSmall`, bounded by `clockTreeMaxDepth_`), which is the
  criterion that carries meaning. Halving sinks per level reaches the fanout
  limit in ~9 levels on the largest design here, so termination is not at risk.
* With this, `getMinSegmentLength()` is no longer read in model mode, and the
  only remaining `TechChar` read is `getLengthUnit()` — which is
  `charBuf_->getHeight() * 10 / 2` and needs no characterization at all.

**Model mode is now free of characterization outputs except one geometric
formula.**

#### Phase 4, applied to the model path

`TechChar::createGeometryOnly()` runs `initCharacterization()` — which
establishes the coordinate system (`lengthUnit_ = charBuf->getHeight() * 10 / 2`)
and the clock wire RC, both before any sweep — then destroys the scratch block
and returns. The STA sweep and `compileLut()` never run. `TritonCTS` takes that
path when `-buffering model` is set, and skips `checkCharacterization()`, which
walks a LUT that no longer exists.

Everything the audit listed as dead stays dead: `computeLevelTopology` and
`computeMinDelaySegment` still execute and still read `getMaxSegmentLength()`,
`getMaxCapacitance()`, `getMaxSlew()` and `getActualMinInputCap()`, but those
are now zero, so their loops simply do not run and their output — already
discarded by `applyModelBuffering()` — is empty.

**Quality is unchanged**: median trunk spread -5%, trunk area -2%, 8 of 13
better than the LUT baseline. Identical to the run with characterization
enabled, which is the confirmation that the model genuinely reads nothing the
sweep produces.

Runtime:

```
design            CTS lut   CTS model   char lut   char model
aes_sky130hd         1.3s        0.9s       0.7s         0.3s
aes_sky130hs         1.3s        0.9s       0.9s         0.4s
aes_nangate45        1.0s        0.6s       0.7s         0.3s
aes_asap7            0.9s        0.5s       0.6s         0.2s
gcd_* (4)            0.5s        0.1s       0.5s         0.0s
```

CTS drops 30% - 80%. The residual 0.2 - 0.4s is `initCharacterization()`
itself — buffer selection, max slew/cap, scratch block setup — not the sweep.
Trimming that further means separating the geometry from the sweep setup
inside `initCharacterization()`, which is a further cleanup rather than a
dependency.

What is *not* yet removed: `getLengthUnit()` is still read from `TechChar` in
11 places, so the object still exists in model mode. It is a pure geometric
formula and could move to `TreeBuilder` or `CtsOptions`, at which point model
mode would not construct a `TechChar` at all. That is the remaining step, and
it is mechanical.

### Phase 4 — Delete

Once `model` is default and has held for a release: remove `createFakeEntries`,
`enableFakeLutEntries_`, `minLengthSinkRegion_`'s LUT-derived floor,
`lengthUnitRatio_`/`toInternalLengthUnit`, and the `TechChar` characterization
path. Keep a trimmed `TechChar` only if phase 1's oracle tests still want it;
otherwise fold `res/capPerDBU_` into the delay model and drop the class.

Also removes the `MAX_NORMALIZED_VAL` ceiling, the `tolerance`-relaxation-to-10
fallback, and the `-tech_char_*` options (deprecate with warnings first).

### Phase 5 — Later, only if needed

Where symmetry genuinely breaks — `LevelBalancer`, macro trees, non-uniform
clusters — swap pass B for real van Ginneken on those branches, reusing
`BufferedNet` and `Rebuffer`'s option-set and pruning machinery with a CTS
objective substituted for the slack objective. Do not build it earlier; the
symmetric case reduces to per-level scalars where the recurrence above is
sufficient and far easier to debug.

## ariane136: the load-dispersion correction

An ORFS outlier (nangate45 ariane136, 20663 registers + 136 macros) came in at
0.27 setup skew on `core_clock` against the LUT's 0.11. Diagnosing it turned up
two real bugs and overturned one earlier conclusion.

### Bug 1 — library-level limits were invisible

`ClockDelayModel::maxSlew` called `LibertyPort::slewLimit`, which reports only
the port's own `max_transition`. nangate45 declares **no** per-pin
`max_transition` -- just a library `default_max_transition : 0.198535` (sky130,
by contrast, has 1765 per-pin entries). So every candidate looked
slew-unconstrained. Fixed by calling `Sta::findSlewLimit`, which walks the chain
the timer uses (SDC design limit, port, library default); `maxLoad` gained the
matching `defaultMaxCapacitance` fallback.

Real, but not the cause here: at 198 ps the limit is loose enough that the plan
did not change.

### Bug 2 — buffered stage delay ignored its load

The big one. `stageDelay` passed the downstream load to `ArcDelayCalc::gateDelay`
as the scalar `load_cap` argument. Once a parasitic is supplied, DMP and Arnoldi
derive effective capacitance from the RC network and **ignore that scalar**, so
the probe network's lone pin was the entire load the calculator ever saw. A 5%
load bump moved a buffered stage's delay by exactly zero:

    count 1  d 4.3036e-11 -> 4.3036e-11

Fixed by grounding the extra capacitance at the load node of the *unreduced*
parasitic network (`findParasiticNetwork` + `incrCap`), before `findParasitic`
reduces it to a pi-model. Same stage afterwards: 1.6550e-10, i.e. the model had
been understating buffered-stage delay ~4x wherever the real load exceeded the
probe buffer's pin cap -- which is everywhere at the leaves.

**This invalidates every model-mode measurement taken before it**, including the
trunk area -17% to -48% and trunk power -3% to -19% figures recorded above.
Re-measured, buffer counts sit at parity with the LUT (58/58, 134/138, 184/180,
531/535 ...), so those savings were substantially an artifact of this bug.

### Correction — spread is a *load* phenomenon, not only a placement one

`solve()` carried a comment arguing there was no point pricing how delay is
distributed across stages, because the H-tree plans branch points on a regular
bisection grid: every branch at a level has an identical planned length, so the
visible spread is zero, and what appears in the built tree comes from
legalization, placement and routing afterwards.

The length half of that is right. The conclusion was not, because arrival spread
tracks **load**, not length. On ariane136, per-level `corr(load, delay)` runs
+0.89 to +0.97 while `corr(len, delay)` is inconsistent even in sign (+0.80,
-0.53, +0.57). And the load dispersion is planner-visible: it comes from leaf
clusters of unequal size (1752 sinks on one branch, 63 on another), known at
plan time and nothing to do with routing.

The mechanism, confirmed to the arithmetic: a stage's delay spread is its
resistance times its load spread. At level 0, 2.31e-11 s / 1.07e-13 F = 216 ohms
= `res_per_dbu` x 560000 dbu. A buffer resets what its parent sees to a fixed pin
capacitance, so it *blocks* dispersion from propagating up. The LUT buffers
nearly every level (351 trunk stages) and per-stage load spread collapses to
~1e-15 F; the model left whole levels unbuffered (37 stages) and each driver saw
an entire subtree, dispersing 4.4e-14 to 1.15e-13 F.

So the old objective priced a buffer's delay and area but not its
variance-isolation, and preferred bare wire (9 ps) to a buffer (40 ps) every
time.

### Fix

`HTreeBuilder` now computes the standard deviation of the leaf load alongside its
mean (free -- the same loop already accumulated the cluster counts). `solve()`
threads it up the chain: an unbuffered level passes dispersion through undamped,
a buffered level zeroes it. Each stage is charged `d(delay)/d(load) * sigma`,
taken as a finite difference so one formula covers both cases -- it comes out as
the wire resistance when unbuffered and the driver's output resistance when
buffered. Skew joins the root objective and becomes a fourth Pareto axis in
`prune()` (dominating on the other three alone would discard exactly the options
that keep dispersion out).

Charging buffered stages too is essential: a buffer stops dispersion reaching its
*parent* but still drives the varying load itself. Charging only the unbuffered
case leaves the deepest level free to buffer, zero sigma, and never price the
leaf dispersion -- the largest in the tree. That was the first attempt, and it
changed nothing.

### Result

ariane136 `core_clock` setup skew **0.27 -> 0.15** (LUT 0.11); `clk_i_regs`
arrival spread 1.4147e-10 -> 8.7841e-11, -38%. The plan responds as the theory
predicts, moving the leaf level to `BUF_X16` x2 -- a stronger driver has lower
output resistance and so lower sensitivity to the dispersion it drives.

Across the 12 checkpoint designs the sensitivity term makes
`-buffering_max_load_ratio 0.1` inert (identical results on 10 of 12), so that
knob was a crude stand-in for this term and should be retired. Spread against the
LUT is now a wash: 6 designs better, 6 worse, median -1.5%.

### The rest of the gap was buffer selection, not buffering

The residual 0.15-against-0.11 turned out not to be about macros at all, and not
about the buffering algorithm either.

A skew-weight sweep (0, 1, 3, 10, 30) came back nearly flat -- the term earns its
place, since dropping it costs 0.21, but every weight from 1 up lands within
0.15-0.16. More telling, `clk_i` was completely inert to it (1.1425e-10 to
1.1654e-10 at every weight) while the LUT managed 6.80e-11. Load-dispersion
pricing could not touch it, so something upstream of the objective was wrong.

The two engines were building **different trees**: `clk_i_regs` came out 8 levels
deep under the LUT and 5 under the model. Both stopped on the same criterion
(CTS-0038, sink region HPWL below `-max_wire_length`), so the model's regions
were shrinking faster. They were, because its clusters were bigger, because its
*sink buffer* was `BUF_X32` where the LUT's was `CLKBUF_X3`:

| | LUT | model (before) |
|---|---|---|
| root / sink buffer | `CLKBUF_X3` | `BUF_X32` |
| cluster max size | 9 | 63 |
| cluster diameter | 109 | 324 |
| `clk_i_regs` depth | 8 | 5 |

`selectSinkBuffer` sizes the sink buffer against a wire spanning the whole chip,
then takes the smallest cell clearing that with `sinkBufferMaxCapDerate` applied
-- 0.1 by default. Against a 1.50e-13 F estimate, `BUF_X4`'s 2.42e-13 derates to
2.42e-14 and fails; only `BUF_X32` clears it. On a single-family list the
heuristic saturates harmlessly at the strongest CLKBUF, but the ceiling extension
offered it stronger cells and it took them. Sink clustering is sized by the sink
buffer's max cap, so clusters ballooned and the tree came out three levels
shallower -- fewer, longer, more variable leaf connections, which is exactly the
spread that was left.

Worse, `trimSortBufferList` keeps only cells whose max cap falls between the root
and sink buffers'. Inference picked `BUF_X32` for both, making that interval a
point and erasing everything else, so `CTS-0052` announced a buffer list of
exactly `BUF_X32`. The multi-drive-strength list the extension exists to provide
was being deleted before `LevelBuffering` ever saw it.

Fixed by separating the two roles: `CtsOptions` keeps the name-matched family
alongside the extended list, root and sink inference read the family, and
`trimSortBufferList` does not trim in model mode. The LUT path is untouched --
55/55 regression tests pass.

### Result

ariane136 `core_clock` **0.27 -> 0.11**, matching the LUT, with `clk_i` spread
5.6415e-11 against the LUT's 6.8015e-11 -- **17% better** -- and `LevelBuffering`
now actually receiving `CLKBUF_X1/X2/X3, BUF_X4/X8/X16`.

Re-run unpinned across the 12 checkpoints (no `-buf_list`, no `-root_buf`, no
`-sink_clustering_buffer`, as ORFS runs it), sink buffer and tree depth now agree
with the LUT on every design, and spread is **7 better, 2 equal, 3 worse, median
-10%** where it had been a wash:

    aes_sky130hs  0.62   ibex_sky130hs 0.78   gcd_asap7     1.00
    aes_sky130hd  0.76   ibex_sky130hd 0.83   aes_asap7     1.09
    gcd_sky130hs  0.76   jpeg_sky130hd 0.97   tinyRocket    1.21
    aes_nangate45 0.77   gcd_sky130hd  1.00   jpeg_sky130hs 1.22

Buffer counts sit at or slightly below the LUT's.

**Still open.** `jpeg_sky130hs` (+22%), `tinyRocket_nangate45` (+21%) and
`aes_asap7` (+9%). Also worth revisiting: `selectSinkBuffer`'s chip-spanning wire
estimate is a poor model of what a sink buffer drives -- it drives a cluster --
and the 0.1 derate compounds it. That is shared LUT-path behaviour, so it was
left alone here.

## The three residual regressions: not sink clustering

Apportioning spread between trunk and leaf settles where they live, and it is
not the sink region:

| design | trunk LUT -> model | leaf LUT -> model |
|---|---|---|
| `jpeg_sky130hs` | 2.32e-11 -> 3.31e-11 (+42%) | 1.576e-11 -> 1.560e-11 (-1%) |
| `tinyRocket_nangate45` | 1.86e-11 -> 2.28e-11 (+22%) | 5.61e-12 -> 6.90e-12 |
| `aes_asap7` | 3.90e-12 -> 4.61e-12 (+18%) | 2.46e-12 -> 2.24e-12 (-9%) |

Leaf spread is flat or better in every case. All three are trunk, so sink
clustering is not implicated and does not need to be opened up for them.

What the trunk plans show is under-buffering: `jpeg_sky130hs` buffers 1 level of
6, `tinyRocket` 1 of 6, `aes_asap7` 0 of 2. Pooled `corr(len, delay)` flips from
-0.37 on the LUT to +0.80 on the model -- with few, long stages, length
dispersion takes over from load dispersion, and the planner prices only load.

### Three attempted fixes, all rejected

Recorded so they are not retried. Ratios are model spread over LUT spread,
median across the 12 checkpoints; baseline is 0.899.

**Force a buffer on every level** (drop the `count == 0` option). Median worsens.
The result is strongly PDK-split: huge wins on nangate45 (`tinyRocket` 1.205 ->
0.416, `aes_nangate45` 0.773 -> 0.427) and ruin on sky130 (`jpeg_sky130hs` 1.221
-> 2.403, `gcd_sky130hs` 0.760 -> 2.200). The split follows clock-layer
resistance -- 1.5 ohm/um on nangate45 against 0.018 on sky130hs -- so on
low-resistance metal not buffering really is right. The decision has to stay
per-level; it just is not being made well.

**Price length dispersion** as `sigma_length = alpha * length`, by the same
finite difference as load. At alpha = 0.25: identical results on 11 of 12 and
`aes_asap7` 1.089 -> 1.919. The proxy is wrong -- dispersion evidently does not
scale with planned segment length.

**Scale the unbuffered branch's delay.** The hypothesis was a methodological one
and looked strong: `evaluate()` prices `count == 0` with the closed-form
`wireDelay` but every `count >= 1` through `stageDelay` and the real
`ArcDelayCalc`, so the DP compares two models with known relative bias (the
closed form measured 16% off on sky130, 57% on ASAP7). Correcting it should have
removed a systematic thumb on the scale against buffering. It does not: median
0.899 -> 0.957 at every factor tried (1.5, 2.0, 3.0), with `aes_asap7` 1.089 ->
1.919 and `aes_nangate45` 0.773 -> 0.945, and `jpeg_sky130hs` completely
insensitive. The inconsistency is real and worth cleaning up on its own terms,
but it is not what drives these three.

### The lead worth following

The model badly under-predicts its own chosen plan's trunk delay:

| design | predicted | measured | ratio |
|---|---|---|---|
| `jpeg_sky130hs` | 2.44e-10 | 6.72e-10 | 2.8x |
| `tinyRocket_nangate45` | 6.14e-11 | 2.85e-10 | 4.6x |
| `aes_asap7` | 1.55e-11 | 4.84e-11 | 3.1x |

Some gap is expected -- the measured trunk includes the root buffer stage and any
`LevelBalancer` delay buffers, neither of which is in the plan -- but 3x to 5x is
well past that.

### Explained: the forced deepest-level buffer

**Not `LevelBalancer`.** It does not run on `jpeg_sky130hs` or `aes_asap7` at all
-- neither has a macro tree -- and both show the gap (2.8x, 3.1x). It runs only
on `tinyRocket`, inserting 9 delay buffers, which is a contributor to that design
having the largest gap but is not the cause anywhere.

The cause is in `createClockSubNets`:

    if (levelIdx == topologyForEachLevel_.size() - 1) {
      builder.forceBufferInSegment(options_->getRootBuffer());
    }

Every leaf branch point has to drive its sink subnet, so when a segment ends up
with no buffers the deepest level gets one anyway -- built from the **root buffer
master**, a cell the DP never selected and never priced. The plan's `count = 0`
at the deepest level is silently overridden.

`aes_asap7` shows it unambiguously in the cell counts, because its root and sink
masters differ. Its plan buffers 0 of 2 levels:

| | root master `BUFx16f` | sink master `BUFx24` |
|---|---|---|
| LUT | 1 (root only) | 45 (41 leaf + 4 level) |
| model | **5** (root + 4 forced) | 41 (leaf only) |

The counts confirm it everywhere: `jpeg_sky130hs` has 81 `kLevel` instances = 64
forced at the bottom level + 16 from the one planned level + 1 root.

Reconciling per stage (report level 0 is the root, n = 1, dropped by the
`group.size() < 2` filter, so it is taken by difference):

| | plan sum | planned-buffer stage | forced stage | root stage | measured |
|---|---|---|---|---|---|
| `aes_asap7` | 1.55e-11 | none | 2.85e-11 | 1.99e-11 | 4.84e-11 |
| `jpeg_sky130hs` | 2.44e-10 | 2.24e-10 | 1.70e-10 | 2.78e-10 | 6.72e-10 |
| `tinyRocket` | 6.14e-11 | 6.21e-11 | 4.88e-11 | 1.74e-10 | 2.85e-10 |

The planned-buffer stages match the plan closely, so the delay model is accurate
for what it models. The gap is two stages it does not.

**Correcting the previous entry.** "An objective this far off on the option it
selects" overstated the case. Much of the headline 3x-5x was an artifact of
comparing against the sum of `plan[k].delay`, which excludes the root driver --
but `solve()`'s `root_cost` *does* charge for driving `frontier[0]`'s in_cap, as
a deliberate lower bound using the fastest available master. The root buffer is
priced, just not in the per-level numbers, and only as a lower bound.

What is genuinely unmodelled is the forced buffer, and it is not small: 2.85e-11
against a modelled trunk of 1.55e-11 on `aes_asap7`, 1.70e-10 against 2.44e-10 on
`jpeg_sky130hs`, 4.88e-11 against 6.14e-11 on `tinyRocket`. A stage comparable in
size to everything the DP does model, invisible to it, and built from an
arbitrary master.

It is also not merely an accounting error. The DP believes the deepest level
drives `leaf_load` through wire, when in reality a buffer sits at that branch
point and drives the clusters. So both the delay and the load recurrence are
wrong at the deepest level whenever it plans `count = 0` there.

**But it does not by itself explain the three regressions.** Planning the deepest
level unbuffered does not predict which designs lose -- `gcd_sky130hs` (0.760),
`aes_nangate45` (0.773) and `ibex_sky130hs` (0.782) all do it and all win. The
forced buffer is a real modelling defect affecting every design, not the
discriminator between them.

### The obvious repair, measured, and why it was not kept

Give `solve()` a floor of `count >= 1` on the last level, so the DP chooses that
master and prices its stage instead of having one imposed afterwards. Faithful to
what gets built, and not a net win:

| | model | floor | floor + fastest |
|---|---|---|---|
| `aes_nangate45` | 0.773 | **0.362** | 0.473 |
| `tinyRocket_nangate45` | 1.205 | **0.587** | 0.657 |
| `jpeg_sky130hd` | 0.969 | 1.206 | **0.698** |
| `jpeg_sky130hs` | 1.221 | **1.081** | **1.081** |
| `aes_asap7` | 1.089 | 1.919 | 1.919 |
| `gcd_sky130hs` | 0.760 | 1.216 | 1.216 |
| `gcd_sky130hd` | 1.000 | 1.061 | 1.061 |
| `gcd_asap7` | 1.000 | 1.020 | 1.098 |
| median | **0.899** | 0.924 | **0.805** |
| better / worse | 7 / 3 | 6 / 6 | 7 / 5 |

`aes_sky130hd/hs` and `ibex_sky130hd/hs` do not move -- they already planned the
deepest level buffered.

The reason the floor alone loses is visible in the buffer counts, which barely
change (46 -> 46, 5 -> 5, 99 -> 99). It is not changing how many buffers get
placed, only *which master*: previously the forced buffer was the root master,
typically a large cell, and now the DP's area objective picks a smaller one. On
the designs that got worse, the big cell was the better choice -- the deepest
level drives the whole sink cluster and wants drive strength, which is exactly
what the leaf-load sigma term is supposed to buy and evidently does not buy
enough of.

Taking the fastest option at the deepest level instead confirms that reading and
gives the best median of the three (0.805), but with a worse tail (5 designs
worse, max 1.919). The split is by size: the wins are all large designs
(`jpeg_sky130hd` 0.698, `tinyRocket` 0.657, `aes_nangate45` 0.473) and the losses
are all tiny trees -- `gcd` has 5 buffers over 1-2 levels, where forcing a large
cell is pure waste.

So this is a real trade, not a clean win, and neither variant was kept. The
finding stands on its own: the deepest level is systematically mis-sized, either
by an unpriced root-master buffer (today) or by an area objective that
under-sizes it (with the floor).

## Sizing the deepest level: two mechanisms found, neither shippable yet

### The delay tolerance is diluted across the chain

`kDelayTolerance` is applied to the whole-chain cost. On a six-level tree, 5% of
the total dwarfs any single level's delay range, so area wins every per-level
choice and the deep levels come out under-sized; on a one- or two-level `gcd`
tree it does not, and they are sized fine. That is exactly the large-design /
small-design split seen above.

Confirmed by sweeping it. At 0.005: `jpeg_sky130hd` 0.969 -> 0.698,
`jpeg_sky130hs` 1.221 -> 1.081, `gcd` untouched, median 0.899 -> 0.805, still 7
better / 3 worse.

It also **costs no area**: total buffers across the 12 checkpoints go 2655 ->
2647, jpeg using fewer, not more. The 5% slack was never buying area savings, it
was only letting the DP pick arbitrarily among near-tied options.

The one casualty is `aes_asap7`, 1.089 -> 1.919 -- and it is the same 1.919 that
every other delay-driven intervention produced, so it is one specific bad plan
being selected, not noise.

### Slew is never priced, only feasibility-checked

`aes_asap7` explains itself once the delivered slew is reported:

| deepest level | out_slew | trunk spread | leaf spread |
|---|---|---|---|
| unbuffered, forced `BUFx16f` | 1.1139e-11 | 4.61e-12 | 2.24e-12 |
| DP's `BUFx12f` | **4.4459e-11** | 6.82e-12 | **3.14e-12** |

`BUFx12f` is *faster* on mean trunk delay (4.62e-11 against 4.84e-11) and loses
purely on spread, including 40% more spread in the leaf region below it. It
delivers four times the edge rate, passes the slew limit, and `evaluate()` only
ever tests slew as a hard constraint -- `slew > slew_limit` is infeasible,
anything under it is free. The DP computes `out_slew` and stores it in the plan;
the objective never reads it.

### Both were implemented and neither kept

Charging a fixed `beta * out_slew` at the deepest level, with the tolerance at
0.005, reproduces the mechanism exactly: at beta = 0.1 `aes_asap7` returns to
1.089 (the slew cost rejects `BUFx12f`), `jpeg_sky130hs` holds its 1.081, all
other designs are unchanged, and buffer count *drops* 2655 -> 2647. Identical on
11 of 12 and better on the twelfth, with no area cost -- a strict improvement.

But replacing the tuned 0.1 with a measured slope -- `d(delay)/d(slew)` taken off
the library the same way the load sensitivity is -- does not reproduce it: mean
0.917 -> 0.920, `aes_sky130hs` 0.621 -> 0.671, `jpeg_sky130hs` recovering only to
1.213, buffers up to 2679. The win does not survive removing the tuned constant,
so it is not a mechanism, and a constant fitted to 12 designs is exactly what
will not generalise on the ORFS suite.

On reflection the formulation is wrong anyway. Charging `out_slew` into the
*skew* term is a category error: uniform slew gives uniform leaf delay and no
spread at all. What actually hurts `aes_asap7` is that a slower edge makes the
leaf stage more sensitive to its *own* load variation -- slew and load
sensitivity compound -- so the right quantity is the leaf stage's
`d(delay)/d(load)` evaluated at the delivered slew, times the leaf load sigma.
That needs the leaf stage in the model, which is outside the plan's scope
(Phase 5).

**Where this leaves it.** Two real defects are now identified and quantified: the
tolerance is diluted by chain length, and slew is unpriced. Both are worth fixing
and neither has a correct fix that fits inside the current scope. The tolerance
change alone (0.05 -> 0.005) is the one contained, zero-area-cost candidate, at
the price of `aes_asap7`; it is ready to put through ORFS if that trade is
acceptable.

## jpeg_sky130hd, and an under-converged slew recurrence

`jpeg_sky130hd` is the largest remaining regression at 1.430, and it is the one
design that got *worse* when the leaf-level buffer was planned (0.969 -> 1.430)
where most got better.

### What it does

| | LUT | model |
|---|---|---|
| cells | `clkbuf_16` x 619 | `clkbuf_16` x 541, **`clkbuf_8` x 64** |
| trunk spread | 3.5310e-11 | 5.3964e-11 (+53%) |
| leaf spread | 2.0320e-11 | 2.6209e-11 (+29%) |

Two things happened at once. The plan went from `[0,0,1,0,1,0]` to
`[0,0,1,0,0,1]`: before, it buffered level 4 *and* got a forced buffer at level 5
from `forceBufferInSegment` -- built from the root master, `clkbuf_16`. Planning
the leaf buffer removed that windfall, and the selector then chose one buffered
level instead of two (637 -> 605 buffers) and sized it `clkbuf_8`. So it lost a
buffer level and downgraded the leaf cell in the same step.

### The bug this turned up

`solve()` runs the slew recurrence for a hardcoded 2 sweeps. It propagates
**one level per sweep**, so on a six-level tree the bottom four are evaluated
with essentially zero input slew:

    sweep 0:  2.426e-12  5.954e-13  2.731e-10  7.312e-13  1.269e-13  1.416e-10
    sweep 1:  2.426e-12  2.498e-12  2.732e-10  2.731e-10  7.422e-13  1.416e-10
    sweep 2:  ...                              2.732e-10  2.731e-10  1.416e-10
    sweep 3:  converged

The plan it reports is not internally consistent: level 3 delivers 2.7315e-10
while level 4, unbuffered directly below it, claims an `out_slew` of 7.4217e-13
-- an unbuffered segment sharpening an edge 400x, which is impossible. Converged,
level 5's delay goes 1.8764e-10 -> 3.0082e-10, a **60% underestimate**.

It matters more now than it used to. Slew was previously only an input to the
next level's delay; since the slew-dispersion term it feeds the objective
directly, through `plan.out_slew`.

### Why the fix was not taken

Running to convergence makes results **worse**: mean 0.855 -> 0.932, with
`jpeg_sky130hs` reverting 1.093 -> 2.005 and `jpeg_sky130hd` unmoved at 1.430.
Seeding level 0 with a physical root slew instead of the unphysical
`root_slew = 0` is worse again -- mean 1.023, 7 better / 5 worse, and
`aes_sky130hd` 0.802 -> 1.431.

That is worth stating plainly rather than filing as a curiosity: **the
slew-dispersion term's win on `jpeg_sky130hs` rests partly on the slews being
wrong.** With converged slews it stops rejecting `clkbuf_8` there. The term is
still the right quantity and still needs no tuned constant, but it is not as
robust as its commit message implies, and the two defects have to be resolved
together rather than one at a time.

Shipping a correctness fix that trades one modelling error for another is not an
improvement, so the 2-sweep loop stands for now, documented. Resolving it
properly means understanding why a slower, correct edge weakens the term's
discrimination -- the likely answer being that `d(slew)/dC` flattens once the
edge is already slow, so the term needs the leaf stage's response rather than the
driving stage's, which is gap #3 again.

## ORFS validation

Run through the real flow rather than the checkpoint harness: nangate45
ariane136, re-running CTS from the cached `3_place.odb` with the branch build,
against the metrics from the run that originally flagged this design.

| metric | before | after | |
|---|---|---|---|
| `cts__clock__skew__setup` | 0.268811 | 0.0750925 | **-72%** |
| `cts__power__total` | 0.168006 | 0.158248 | -5.8% |
| `cts__power__internal__total` | 0.110961 | 0.102083 | -8.0% |
| `cts__power__switching__total` | 0.0279365 | 0.0272757 | -2.4% |
| `cts__design__instance__area` | 740122 | 739864 | -0.03% |
| `cts__design__instance__area__stdcell` | 311038 | 310781 | -0.08% |
| `cts__timing__fmax__clock:core_clock` | 169.358 MHz | 171.385 MHz | +1.2% |
| worst slack (max) at CTS | 0.10 | 0.17 | +70 ps |

The skew number the checkpoint harness reports and the one ORFS records are not
the same measurement -- the harness reads `report_clock_skew` after its own
`estimate_parasitics`, ORFS takes its metric inside the CTS stage -- so they are
not directly comparable to each other, only each against its own baseline. Both
move the same way and by a similar factor.

Worth noting the power result arrived without being aimed at. The objective has
an area term as a stand-in for power and no power term at all, and area barely
moved (-0.03%) while total power fell 5.8% and internal power 8%. The saving is
in which cells are switching and how sharp the edges reaching them are, not in
how much silicon the tree uses -- which is the same quantity the slew-dispersion
term prices, arrived at from the other direction.

## Two proprietary designs

Added to the study later, on non-public PDKs, and deliberately described here without naming
the designs or the libraries. Both were run through their own scripts -- CTS,
`estimate_parasitics`, report -- rather than the checkpoint harness, so there is no
`repair_clock_nets` or `detailed_placement` stage and the numbers are **not** comparable with the
12-design table; they are excluded from its aggregates. Both carry many clocks, so the
sink-weighted figure is the fairer one -- max-over-clocks can be set by a nine-sink gated domain.

| | reg sinks | clocks | sink-weighted | max over clocks | clocks better/worse | buffers |
|---|---|---|---|---|---|---|
| design A, foundry mid-node | 11468 | 4 | **0.933** | 0.908 | 3 / 1 | 580 -> 548 |
| design B, advanced node | 6840 | 29 | 1.114 | 1.043 | 11 / 7 | 1459 -> 1453 |

They split along a line the rest of this study predicts, which is the useful part.

**A infers a rich buffer family** and the selector uses three different masters down the chain --
two hierarchical-buffer strengths and a regular one -- winning on every clock but one, with 32
fewer buffers.

**B pins its list to three cells** with `-buf_list`. The selector takes the largest at every
buffered level, because with three closely spaced small cells there is no drive-strength range to
exploit, and it lands slightly behind the LUT at essentially equal buffer count. This is the
clearest evidence yet for something seen repeatedly here: the model's advantage is *choosing among
drive strengths*, and a pinned narrow list removes it. It is also a reminder that
`-buf_list` is not a neutral control when comparing the two engines.

B's regression is concentrated in its one large clock (6840 sinks, ratio 1.182); the 28 small gated
domains are 11 better to 7 worse. The mechanism there is the familiar one: trunk mean latency
8.7457e-11 -> 7.3495e-11, so the model builds a *faster* trunk, and trunk spread 7.4474e-12 ->
9.1432e-12, so it pays in variability. Leaf spread is slightly better. Under-buffering again, on a
design whose buffer list gives the selector no way to buy out of it.

Worth noting B is an advanced node with very small capacitances -- its leaf load is 5.6263e-15 F
against sigma 2.0967e-15, a 37% dispersion -- and the model handles that scale without trouble.
Nothing in the delay model assumed a particular node; this is the first evidence for that.

## One flow for every design

The three designs carrying their own scripts ran a slightly different sequence from the twelve
checkpoints: repair as a standalone `repair_clock_nets` after an explicit
`estimate_parasitics -placement`, plus `set_propagated_clock`. `test/flow.tcl` has since moved
repair inside CTS via `-repair_clock_nets` and dropped `set_propagated_clock`, so the harness and
all fifteen designs were aligned on that.

**Aligning changed the twelve checkpoints' results not at all** -- arrival spread is bit-identical
in both modes, old sequence against new. That is worth recording as a negative result, because it
confirms by measurement what the code says and what was not obvious from the option names:

- `TritonCTS::repairClockNets()` (the `-repair_clock_nets` option) calls
  `resizer_->repairClkNets()`, which is the same `rsz::repairClkNets` the standalone
  `repair_clock_nets` command reaches. They are one function, not two, and the option is not the
  bterm-to-root special case it sounds like.
- `set_propagated_clock [all_clocks]` was redundant: `TritonCTS::runTritonCts()` calls
  `setAllClocksPropagated()` before it returns.

The only behavioural difference left was the explicit `estimate_parasitics -placement` ahead of
repair, and it makes no measurable difference because CTS estimates parasitics itself first.

### All fifteen, one flow

Ratio is model arrival spread over LUT, below 1.0 better; **wtd** weights clocks by sink count,
which matters on the multi-clock designs where the worst clock can be a nine-sink gated domain.

| design | max | wtd | buffers |
|---|---|---|---|
| aes_nangate45 | 0.350 | 0.350 | 103 -> 99 |
| tinyRocket_nangate45 | 0.572 | 0.572 | 605 -> 609 |
| ariane136 (14 clocks) | 0.539 | 0.593 | 3926 -> 3858 |
| aes_sky130hs | 0.671 | 0.671 | 102 -> 98 |
| gcd_sky130hs | 0.760 | 0.760 | 5 -> 5 |
| ibex_sky130hs | 0.783 | 0.779 | 222 -> 218 |
| aes_sky130hd | 0.802 | 0.802 | 96 -> 92 |
| ibex_sky130hd | 0.885 | 0.884 | 218 -> 214 |
| gcd_asap7 | 0.888 | 0.888 | 5 -> 5 |
| design A (4 clocks) | 1.022 | 0.899 | 580 -> 548 |
| gcd_sky130hd | 1.000 | 1.000 | 5 -> 5 |
| aes_asap7 | 1.030 | 1.030 | 46 -> 46 |
| jpeg_sky130hs | 1.093 | 1.093 | 615 -> 611 |
| design B (29 clocks) | 1.047 | 1.116 | 1459 -> 1453 |
| jpeg_sky130hd | 1.430 | 1.430 | 619 -> 605 |

Weighted: median 0.885, mean 0.858, 10 better / 1 equal / 4 worse. Buffers 8606 -> 8466, -1.6%.

ariane136 now measures on the same footing as the rest and comes in at 0.539 worst-clock, 0.593
weighted, with 68 fewer buffers -- consistent with the -72% skew ORFS reports for it.

## Keeping repair out of the tree

`-repair_clock_nets` is `rsz::repairClkNets`, and it is narrower than the name suggests: for every
driver in every SDC clock's pin set it calls `repairNet` with the slew, cap and fanout checks all
disabled and `resize_drvr` false. The only active constraint is **max wire length**. It splits any
clock wire longer than `findMaxWireLength()`, which is itself the minimum over buffers of the length
at which a cell driving a copy of itself hits its slew limit.

Which raises the question of whether it is doing anything the selector should have done. Mostly not:
it fires on 12 of 15 designs not at all, because the unbuffered path's slew check already covers
nearly the same ground -- max wire length being a slew-derived quantity. Where it did fire:

| | long wires, LUT -> model | buffers |
|---|---|---|
| twelve checkpoints | 0 -> 0 | 0 -> 0 |
| ariane136 | 1 -> 1 | 1 -> 1 |
| design A | 7 -> 3 | 9 -> 5 |

Tracing the inserted buffers to their drivers separates two causes:

- **The port net.** ariane136's single buffer is driven by `PORT:clk_i`; three of design A's are a
  chain back to `PORT:clk`. This is the run from the input port to the tree root, which CTS does not
  build at all -- the H-tree starts at the root point -- so it is outside the selector's problem and
  both engines need it equally. Out of scope, correctly.
- **Two H-tree subnets on design A**, driven by CTS's own level-2 buffers. Those are in scope, and
  they were the selector's blind spot: `evaluate()`'s `count == 0` path checked slew but never
  length, so a level could be planned as bare wire at any length and rsz would buffer it afterwards
  with a cell the selector never chose and a stage its delay and skew accounting never saw.

### The fix, and why the obvious version of it failed

Bounding each unbuffered level's own length changed nothing, because that is not the quantity repair
measures. `repairNet` looks at the **net's Steiner span**, and the net driven by a buffer reaches
across its own segment plus every unbuffered level beneath it, weighted by fanout -- 190080 + 2 x
144000 on design A, not 144000.

So `Option` carries a `span_dbu`: this segment plus the unbuffered levels below it, `fan` times the
child's, reset to zero at any buffered level because head placement ends the parent's net at the
buffer's input pin. Both paths are then bounded against it -- an unbuffered level by the tightest
candidate's max wire length, a buffered one by its own master's, counting the child span the last
buffer has to reach across.

**In-scope repair is now a no-op.** Design A drops from three repaired nets to one, ariane136 stays
at one, and in both cases the only net left is the port net. Fourteen of fifteen designs are
unchanged; design A improves 0.899 -> 0.762 weighted, taking ten more buffers of its own in exchange
for the two rsz was inserting. Median across all fifteen 0.884 -> 0.802, mean 0.858 -> 0.849.

The span machinery is also the state the deferred-evaluation idea needs, if that is ever taken up.

## NDRs: created by CTS, invisible to the parasitics

Recorded because it affects every number in this study equally and is therefore easy to miss.

**CTS creates non-default rules by default.** `ndrStrategy_` defaults to `HALF`, so
`writeClockNDRsToDb()` runs unless `-apply_ndr none` is given, creating `CTS_NDR_0` over every
frontside routing layer and applying it to the first half of the tree levels. What it sets:

    const int ndr_width = default_width;      // width UNCHANGED
    const int ndr_space = 2 * default_space;  // spacing DOUBLED

Measured on aes_sky130hd, every layer confirms it -- `met1` space 200 -> 400 at width 140
unchanged, `met5` space 1800 -> 3600 at width 1600 unchanged. Applied to 2 nets of 15677.

**est reads only the width.** Both parasitic paths, `makeWireParasitic` and
`estimateWireParasiticSteiner`, do the same thing:

    float ratio = layer_rules.at(0)->getWidth() / layer_rules.at(0)->getLayer()->getWidth();
    res /= ratio;

Resistance only, via the width ratio. Spacing is never read and capacitance is never adjusted --
est carries one per-unit-length capacitance with no coupling term.

**So the three compose to nothing.** The rule changes spacing, the estimator keys on width, the
ratio comes out 1.0, and `res /= 1.0` is a no-op. The effect CTS is buying -- less coupling
capacitance from double spacing -- is not modelled anywhere. `estimate_parasitics` treats an NDR
clock net exactly like a default one.

This is not a model-path gap. The LUT path, the model path, `repair_clock_nets` and every skew
number here are all computed as though the NDR were absent. Both engines are affected identically,
so the comparisons stand; the absolute numbers are pessimistic on those nets by whatever the spacing
actually buys.

Two things left latent rather than fixed, deliberately:

- `stageDelay` builds its wire on a scratch net, which carries no NDR at all, so
  `getNonDefaultRule()` returns null there. Harmless while CTS's rule leaves width alone; it would
  bite immediately if anyone set a width-increasing rule.
- `res /= ratio` is questionable even when width does change: a wider wire has lower resistance but
  also more area capacitance to substrate, which est does not add, so a width-based NDR would be
  modelled as strictly good when it is a trade. That one is an `est` issue, outside this work.

## Modelling the leaf stage (gap #3), and what it did not fix

Everything below the deepest trunk level was absent from the model: `leaf_load` was
`clusters/branch x sinkBufferInputCap`, so the chain stopped at the leaf buffers' input pins. The
sink buffer's own stage -- driving its cluster's registers over the cluster's wire -- had no
representation at all.

`preSinkClustering()` is the one place a cluster's membership and geometry are both in hand, so the
statistics are gathered there: pin capacitance summed over the cluster's `ClockInst`s, which carry
real caps from `getInputPinCap()`, and the star wirelength from the leaf buffer's legalized position
out to each sink. `LevelBuffering::LeafStage` carries the mean, its spread and the mean star to
`solve()`, which charges the stage per option -- its delay depends on the edge the deepest level
delivers, so it differs between options -- along with its own load dispersion.

The point of doing it was to give the slew-dispersion term its correct operating point. Until now
`d(delay)/d(slew)` was taken from the *driving* master as a stand-in, because the DP does not know
the child's choice; at the deepest level the stage below is the leaf, and now it is used directly.

Two results, one of them negative.

**It is results-neutral.** Eleven of fifteen designs are identical; the rest move by 0.003 to 0.014
in both directions. Median holds at 0.802, mean 0.849 -> 0.848. So the proxy it replaces was, on
these designs, good enough that no ranking changed.

**It did not unblock the slew convergence fix, which was the stated reason for doing it.** Running
the recurrence to convergence still measures worse -- mean 0.848 -> 0.881, with design B going 1.102
-> 1.575. Before the leaf stage the casualty was `jpeg_sky130hs` at 1.093 -> 2.005; now that one is
untouched and a different design fails instead. The failure moved; it did not go away.

That falsifies the reasoning in the previous entry. The claim was that convergence regressed because
the slew term was measured at the wrong place, so fixing the place would make convergence safe. The
place is fixed and convergence still regresses. Either the leaf stage as modelled is still not the
operating point that matters, or -- more likely, given the failure moved to a different design --
the 2-sweep error is compensating for something else in the objective entirely, and adding fidelity
one piece at a time will keep relocating the symptom rather than removing it.

Kept anyway, on the grounds that it is correct, costs nothing measurable, and puts the leaf region
in the model for the first time. It is not kept on the grounds originally argued for it.

### Correction: what that 57% actually is

The claim above was first written as "cluster pin loads are dispersed about 57%, well above the
cluster-count dispersion the model had been using" -- which compared two different populations and
misattributed the cause. Measured properly:

| design | cluster size | sink pin cap |
|---|---|---|
| aes_sky130hd | mean 6.39, sigma 3.64 (**57%**), min 1 max 13 | 1.8683e-15, sigma 1.3290e-17 (**1%**) |
| jpeg_sky130hd | mean 8.23, sigma 2.60 (32%) | 0% |
| ibex_sky130hs | mean 11.57, sigma 2.07 (18%) | 0% |
| tinyRocket_nangate45 | mean 7.18, sigma 1.08 (15%) | 0% |

Flop clock pin caps are uniform to within 1%. The dispersion is entirely **cluster size** -- the pin
cap is a constant multiplier on it. That is a property of sink clustering, not of the library:
`SinkClustering` targets a max size and a max diameter, and geographically isolated sinks form
clusters well under the cap, so a 1-sink cluster beside a 13-sink one is the algorithm working as
intended.

The two dispersions also live at different levels and are not alternatives:

- `leafLoadSigma` measures *clusters per branch*, over ~8 branches.
- the leaf stage measures *sinks per cluster*, over ~83 clusters.

A branch aggregates ~10 clusters, so its relative dispersion is smaller by roughly sqrt(N):
57%/sqrt(10.4) predicts 18% against an actual 25% on aes_sky130hd, and 32%/sqrt(8.3) predicts 11%
against an actual 25% on jpeg_sky130hd. Actual exceeds predicted because cluster sizes are not
independent across branches -- a sparse region yields several small clusters that land on the same
branch and correlate rather than cancel.

**The finding that matters** is not the 57%. It is that `ibex_sky130hs` and `tinyRocket` report
`leafLoadSigma = 0.0000e+00` while carrying 18% and 15% cluster-size dispersion one level down:
their branches happen to hold an identical *count* of clusters, so the per-branch measure sees
nothing and the skew term is handed a zero. That is a case of the model's dispersion input reading
zero when real variation exists, and it is the concrete lead out of this.

## A sixteenth design, and a confirmed non-interaction

Added on sky130hd, hierarchical (`read_db -hier`, the first such case here), configured with
`-distance_between_buffers 600 -sink_clustering_size 10 -sink_clustering_max_diameter 50`.

### The LUT-era knob really is inert in model mode

`-distance_between_buffers` is a hack for the characterization path -- it stops the LUT choosing
long pure-wire entries -- and it reaches `computeLevelTopology()`, which runs in **both** modes, so
its irrelevance to the model was worth testing rather than assuming. Running each mode with and
without it:

| | with | without | |
|---|---|---|---|
| model | 3.9915e-10, 2136 buffers | 3.9915e-10, 2136 buffers | **identical** |
| LUT | 2.7949e-10, 2140 buffers | 3.0711e-10, 2158 buffers | differs |

Confirmed inert for the model and live for the LUT. It feeds only the wire-segment selection that
`applyModelBuffering()` overrides; the geometry it shares -- segment lengths, branch points, stop
criteria -- does not depend on it.

`-sink_clustering_size` and `-sink_clustering_max_diameter` are a different matter: they drive
`SinkClustering`, which is shared, so they change the leaf region for **both** engines. Not
irrelevant, but equally relevant to each, so the comparison stays fair.

### It is a regression

Sink-weighted **1.370**, max over clocks 1.428, at essentially equal buffer count (2140 -> 2136).
Every clock is worse: 1.364 on the 9921-sink register clock, 1.469, 1.413, 1.252. On the main clock
both halves degrade -- trunk 9.6531e-11 -> 1.3077e-10 (+35%) and leaf 1.5759e-11 -> 2.3220e-11
(+47%).

### Slew targeting: hypothesis raised and killed

The plan shows the model taking very slow edges -- `out_slew` 3.3797e-10 at one level, 338 ps --
which are legal only because sky130's `default_max_transition` is 1.5 ns. The LUT path has its own
discipline the model lacks: `kSlewThreshold = options_->getMaxSlew()`, default 4 normalized units,
far tighter than the library bound. The same signature appears on the other sky130 regressions
(`jpeg_sky130hd` 273 ps at 1.430, `jpeg_sky130hs` at 1.093), so "the model has no slew *target*,
only a legality *limit*" looked like a single explanation for all of them.

It is not. Scaling the model's effective slew limit down produced no change at all at 0.5 and 0.25
of the library value -- the bound simply never binds, 338 ps sitting just inside a 375 ps cap -- and
at 0.1 it forced 122 extra buffers and made spread **worse**, 3.9915e-10 -> 4.9135e-10. More
buffering is not the answer here either, which is the same shape as the forced-buffering result much
earlier.

So microwatt joins `jpeg_sky130hd` as a regression with no established cause. Both are sky130, both
have slow delivered edges, and in neither case does acting on the slew explain or fix it.

## The two outliers: cause found

`jpeg_sky130hd` (1.430) and the new sky130hd case (1.370) were the two designs with no established
cause. Comparing per level against the LUT on the first:

| | buffered levels | trunk stages | deepest-level delay spread |
|---|---|---|---|
| LUT | 4 (n = 2, 4, 16, 64) | 87 | 8.6269e-12 |
| model | 2 (n = 8, 64) | 73 | 1.4363e-11 |

Same `n = 64` at the bottom and near-identical load spread there (2.1029e-14 against 1.9794e-14),
but **1.66x the delay spread** -- so the model's sensitivity at that level is 1.66x higher. Both
outliers turn out to have the same signature in the cell counts: `clkbuf_8` at the deepest level
where the LUT uses `clkbuf_16` throughout.

Dumping the deepest level's frontier settles why:

| master | delay | area | skew |
|---|---|---|---|
| `clkbuf_8` | 1.8765e-10 | 13.8 | 3.1391e-11 |
| `clkbuf_16` | 1.6162e-10 | 25.0 | 1.6337e-11 |

`clkbuf_16` is better on **both** delay and skew -- the slew-dispersion term is working, pricing
`clkbuf_8` at roughly twice the spread. `clkbuf_8` wins on **area alone**, and survives because its
combined 4.1e-11 penalty sits inside the ~3e-11 of slack that 5% buys on a 6e-10 chain.

That is the chain-tolerance dilution recorded earlier as gap #6, whose verdict had been carried
forward stale from before the leaf-buffer, slew and span work. Re-measured across all sixteen
designs:

| | t = 0.05 | t = 0.02 | t = 0.005 |
|---|---|---|---|
| median | 0.843 | **0.791** | 0.791 |
| mean | 0.881 | **0.827** | 0.836 |
| better / worse | 10 / 5 | **12 / 3** | 12 / 3 |
| worst | 1.430 | **1.320** | 1.319 |

0.02 wins on every aggregate, so `kDelayTolerance` is now 0.02. `jpeg_sky130hd` 1.430 -> **0.926**,
`idecode` 1.102 -> **0.982**, `gcd_asap7` 0.888 -> 0.605. 0.005 gains nothing further and loses one
design, so the dilution is real but the tolerance is not simply "as tight as possible".

`ariane136` moves the other way on the weighted ratio, 0.590 -> 0.698, which matters more than the
table suggests because it is the ORFS-validated design. Checked rather than assumed: its reported
skew is unchanged at -0.08, and through ORFS `cts__clock__skew__setup` reads 0.080903 against the
0.268811 baseline -- a **70%** reduction, against 72% at the old tolerance -- with power still down
5.2% and fmax still up 1.2%. The regression is real but small and does not touch the end-to-end
result.

**The second outlier is only partly explained.** It improves 1.370 -> 1.320 and remains the worst
design in the set. Its trunk and leaf both degrade (+35%, +47%), it takes very slow edges that the
loose sky130 library limit permits, and neither slew capping nor the tolerance accounts for the
remainder. Left open.

## Objective ordering: what CTS wants, what the two engines do, and a rejected fix

Stated priority for CTS: minimize skew, then area/power, then insertion delay -- with insertion
delay *controlled rather than blindly minimized*, and correctness plus electrical/reliability limits
above all of it.

### Neither engine implements that, and they fail in opposite directions

| | priority | LUT | model (as shipped) |
|---|---|---|---|
| 1 | skew | insertion delay (`minDelay`) | **area** (the only argmin) |
| 2 | area / power | *absent entirely* | delay+skew budget, weighted 1:1 |
| 3 | insertion delay (controlled) | -- | dominates the budget numerically |

`computeMinDelaySegment()` selects on `seg.getDelay()` alone, subject to input cap/slew matching and
a wirelength threshold, with a slew-forced buffered fallback. Grepping the LUT path for area or
power in selection returns nothing.

The correctness and electrical levels are already right in the model: slew, max capacitance and max
wire length -- on buffered stages and unbuffered spans alike -- are hard constraints in
`evaluate()`, so everything reaching the objective is legal.

**Why the LUT gets good skew without a skew term.** Uniformity: the same lookup at every branch of a
level, so branches match. Density: the wirelength threshold and slew fallback buffer frequently --
four buffered levels against the model's two on jpeg_sky130hd -- and every buffer resets the load its
parent sees. And no area pressure, so it never faces the clkbuf_16-against-clkbuf_8 trade the model
loses. It is a delay-optimizing algorithm that gets skew as a by-product of being uniform and
heavily buffered.

### The restructure, measured and rejected

Reordered to match: hard constraints, then a latency *ceiling* rather than an objective, then
minimize skew, then area among skew-equivalent options, insertion delay only as a tie-break.

| variant | median | mean | better/worse | worst |
|---|---|---|---|---|
| as shipped | 0.791 | **0.827** | 12 / 3 | **1.320** |
| reordered, latency ceiling 0.10, skew tol 0.05 | 0.791 | 0.884 | 11 / 4 | 1.814 |
| reordered, latency ceiling 0.10, skew tol 0.30 | 0.791 | 0.874 | 11 / 4 | 1.814 |
| reordered, latency ceiling 0.02, skew tol 0.05 | 0.791 | 0.833 | 12 / 3 | 1.320 |

Nothing improved. The diagnostic is in the sweep: **the skew tolerance barely matters** -- 0.05
against 0.30 moves the mean 0.884 to 0.874 -- while the **latency ceiling decides everything**.
Tighten it to 0.02 and the reordered objective merely reproduces what was already there; loosen it
to 0.10, which is what "controlled rather than minimized" actually means, and it degrades sharply,
with the worst design going 1.320 -> 1.814.

So the latency constraint was doing the real work all along, and minimizing *predicted* skew over
the wider candidate set a loose ceiling admits produces worse *actual* skew. The ordering is right
in principle; the model's skew estimate is not good enough to carry it as the primary objective. It
is serviceable as a guardrail and not as an optimization target.

Reverted. This is the fourth principled restructure to come back neutral or worse -- after the
length-dispersion proxy, the leaf stage, and slew convergence -- against a run of bug fixes that
paid every time. The consistent lesson is that this model's *predictions* are accurate enough to
reject bad options but not to rank good ones, and that effort is better spent finding places where
it disagrees with what actually gets built.

Useful skew and setup/hold-driven CTS -- which would put timing above skew and make deliberate skew
a goal rather than a defect -- are deferred.

### Two corrections to the entry above

**There is no sigma measurement bug.** The claim that `option.skew` is "identically zero on 4 of 13
designs" came from taking the first `sweep 1` line out of a multi-clock log -- the same `head -1`
error that contaminated the tolerance baseline earlier. That first line is always a trivial
auxiliary clock: `1.0 clusters/branch over 1-2 branches`. With one cluster per branch there is no
branch-to-branch variation to measure, so zero is the correct answer, not a defect. Every main
register clock carries nonzero skew -- 1.9192e-11 and 2.6448e-11 on ibex_sky130hd, 3.8661e-12 and
4.8104e-12 on the sixteenth design, 2.7494e-12 on tinyRocket.

The fix proposed off the back of that claim -- combining per-branch count dispersion with
per-cluster size dispersion -- would have been wrong. The deepest trunk level drives N leaf-buffer
*input pins*, which are identical, so its load dispersion genuinely is zero when N is uniform.
Cluster-size dispersion belongs to the leaf stage, one level down, where it is already modelled
separately.

**The skew budget did have a real bug, and it did not matter.** The floor was
`best_skew + 0.002 * best_latency`, which denominates a skew budget in insertion delay -- exactly
the error the reordering exists to remove -- and on a design with 1.4e-09 of latency against
3.9e-12 of skew it nearly doubled the budget, making an intended 5% tolerance behave like 72%.
Removing the floor entirely changes the mean from 0.884 to 0.883 and the worst design from 1.814 to
1.818. Driving the skew tolerance to **0.00**, so that only minimum-skew options survive at all,
gives the same numbers again.

So the skew stage is not being starved by a loose budget. It is active, it does select the
minimum-skew option, and the option it selects produces **worse measured spread** than the one the
shipped objective picks -- on six of sixteen designs. The predicted-skew signal is not merely weak
here; on those designs minimizing it moves actual spread the wrong way.

That leaves the earlier conclusion intact and now free of confounders: the latency ceiling does all
the useful work, and 0.02 on the shipped formulation is the best setting found. It also sharpens why
four successive objective refinements have failed. They all optimize harder against a predictor that
does not track the measured outcome closely enough to be optimized against.

## Carrying an RC network instead of a capacitance

The proposal: an unbuffered subtree is handed upstream as capacitance plus a scalar span, which
loses its resistance and therefore its shielding. Replace that with a reduced RC state so the
driver's calculator sees the real network, which would also retire `span_dbu` and the closed-form
versus STA asymmetry.

The diagnosis is correct and was already recorded in `LevelBuffering.h`. What was missing was a
number, so one was measured first: a throwaway probe comparing `stageDelay`'s lumped far-end
capacitance against a real ladder -- stem, branch, siblings grounded at the branch node, which is
what a symmetric H-tree span is.

| | lumped | ladder | |
|---|---|---|---|
| delay | 1.6923e-10 | 1.7364e-10 | +2.5% |
| d(delay)/dC | 5.5595e+02 | 2.7837e+02 | **lumped ~2x high** |

Across six geometries on two PDKs the mean is right to 2.2-3.2% while the derivative is overstated
by 1.4x to 2.6x. That split matters, because the mean being right is exactly why the earlier
plan-against-measured check agreed to 2.4% and why the lumping had been written off as benign --
that check tested the wrong quantity. The derivative is what `option.skew` is built from.

So it was built: `ClockDelayModel::spanDelay()` constructs stem plus the unbuffered levels below,
lumping each level's siblings at their branch node, and reports delay at the end of the driver's own
segment so the levels below still carry their own delay and nothing is counted twice. `Option` gained
the network description, threaded through `expand()` and `solve()`.

**Fifteen of sixteen designs came out bit-identical.** One regressed, `idecode` 0.982 -> 1.089. Mean
0.827 -> 0.833.

The reason is the caveat noted before running it. Within a level the geometry is fixed and only the
master varies, so a 2x error in the derivative is very nearly a uniform scale factor across the
candidates being compared -- and a uniform scaling of the skew term does not escape a budget it is
compared against, which is the same reason `kSkewWeight` saturated at every value from 1 to 30. The
geometry-dependent part of the error, which does distort buffered-against-unbuffered comparisons,
turns out not to be decisive.

Reverted. Worth recording that it is *correct* and available: it is the prerequisite for deferred
evaluation, and it would let `span_dbu` and the max-wire-length special case go. It simply does not
pay for itself as a results change.

One process note: the first version of this had a capacitance bug of its own -- the sibling weight
multiplied by the fanout *into* the branch being weighed, over-counting terminal capacitance at
every level -- which made results look worse than lumped (mean 0.851, five designs regressing).
Correcting it moved fourteen of those back to identical. A "principled" change measuring worse is
not evidence against the principle until its arithmetic has been checked.

## Expanding the segment candidate space, and why the count enumeration is inert

Two claims were put to this: (a) a candidate should be richer than "one master repeated `count`
times at equal spacing" -- separate intermediate master/count/spacing from a terminal master and
position, the terminal master mattering most at the deepest level; and (b) the enumeration must not
stop when delay first rises, because convexity in count is not guaranteed by NLDM tables, slew
limits, terminal loads or topology.

**(b) is right, and for a sharper reason than "NLDM is not convex".** The break's own justification
was that past the delay minimum extra buffers "only add area and cannot enter the frontier". That
was true when the frontier ranked `(in_cap, delay, area)`. It stopped being true when `skew` became
a fourth axis: more buffers mean shorter stages, less series resistance ahead of the load, hence a
*lower* d(delay)/dC. Extra buffers buy skew, so an option past the delay minimum can be
non-dominated. The premise was invalidated by a later change of my own and the comment was never
revisited.

Both breaks were removed and the full range to `kMaxBuffersPerSegment` enumerated. Cost: the
twelve-design sweep went 11.6s -> 18.1s. Result: **fifteen of sixteen designs bit-identical**,
`swerv_wrapper` 0.754 -> 0.761, identical total buffer count. Mean 0.826 -> 0.827.

Instrumenting to find out *why* is what makes this worth recording. Tagging every option the old
break would have excluded and counting it at three stages:

| design | past-min generated | survive `prune()` | chosen |
| --- | --- | --- | --- |
| aes_sky130hd | 28892 | 310 | 0 |
| jpeg_sky130hd | 80074 | 310 | 0 |
| ibex_sky130hs | 58894 | 558 | 0 |
| ariane136 | 224774 | 813 | 0 |
| microwatt | 265076 | 1284 | 0 |

Survival past `prune()` confirms the argument above: these options are genuinely not dominated, they
win on skew. **Zero are ever chosen, and the blocker is the objective, not the option space.**
Selection is argmin(area) among options inside the `root_cost` budget. An extra-buffer option always
carries more area, so it loses to any cheaper in-budget rival. Skew only gates admission; it can
never be *bought* with area. That is the structural form of the objective-ordering gap recorded
earlier, now with a mechanism and a count: hundreds to over a thousand skew-superior options
available per design, none reachable.

So enumeration and objective order are entangled -- each is inert without the other, which also
means the earlier "objective reordering measured worse" result was confounded by having no extra
options to select. Tested together (full enumeration plus skew-primary selection, area only as a
tie-break -- the stated CTS priority order): mean 0.826 -> 0.832, eleven identical, one better
(ariane136 0.699 -> 0.692), four worse (aes_asap7 1.030 -> 1.089 the worst). **Minimising
model-predicted skew makes measured skew worse.** With the option space now complete, the weak link
is isolated to `option.skew` itself -- the sensitivity proxy is not correlated tightly enough with
measured arrival spread to survive being made primary. That is the thing to fix before any
reordering is retried, and it is a more specific target than "the ordering is inverted".

**(a) does not survive contact with the chosen plans.** Every buffered level, on every design and
all four PDKs, chooses `count = 1`:

```
ariane136  L1=1xBUF_X8 L2=1xBUF_X8 L4=1xBUF_X16 L7=1xBUF_X8
jpeg_hd    L2=1xclkbuf_16 L5=1xclkbuf_16
idecode    L1=1xBUF_S_4 L2=1xBUF_S_4
```

With `count = 1` there is no intermediate-versus-terminal distinction to parameterise: the single
buffer *is* the terminal buffer, and its master is already selected independently per level,
including the deepest one. The richer 4-tuple would add no expressive power at the operating point
the objective actually reaches. H-tree bisection halves segment length each level so `min_count = 1`
almost always suffices, and additional buffers cost area, which is the primary selector. If the
objective is ever reordered so that skew can be bought, (a) should be reconsidered *then* -- it is
gated behind the same fix as (b), not independently useful.

Reverted, both parts. `kDelayTolerance`-style constants and the breaks are unchanged; 55/55 CTS
tests green.

One incidental slip worth recording, since it is the same class as the earlier `head -1` errors:
reading `CHOSEN` lines with `tail -2` on microwatt appeared to show a one-level tree, which would
have been a striking explanation for that outlier. microwatt has four clocks (6, 9921, 217 and 10
sinks) and the trailing lines belong to the 10-sink one. The main clock does show model min-depth 3
against the LUT's 4, which remains an open lead for that outlier but is not what the first reading
claimed.

## Risk and rollback

Phases 0-1 are additive and safe. Phase 2 is the only one that changes results,
and it is flag-gated with the LUT path intact — rollback is a default flip.

The dominant cost is not the algorithm; it is golden-result churn across the
CTS regression suite and the judgment work of separating "different" from
"worse". Phase 0's baseline is what makes that tractable, which is why it is
first.
