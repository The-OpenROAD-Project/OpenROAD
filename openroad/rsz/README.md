# Gate Resizer

Gate Resizer commands are described below.  The `resizer` commands stop when
the design area is `-max_utilization util` percent of the core area. `util`
is between 0 and 100.  The `resizer` stops and reports an error if the max
utilization is exceeded.

## Commands

```{note}
- Parameters in square brackets `[-param param]` are optional.
- Parameters without square brackets `-param2 param2` are required.
```

### Set Don't Use

The `set_dont_use` command removes library cells from consideration by
the `resizer` engine and the `CTS` engine. `lib_cells` is a list of cells returned by `get_lib_cells`
or a list of cell names (`wildcards` allowed). For example, `DLY*` says do
not use cells with names that begin with `DLY` in all libraries.

```tcl
set_dont_use lib_cells 
```

### Unset Don't Use

The `unset_dont_use` command reverses the `set_dont_use` command.

```tcl
unset_dont_use lib_cells
```

### Reset Don't Use

The `reset_dont_use` restores the default dont use list.

```tcl
reset_dont_use
```

### Report Don't Use

The `report_dont_use` reports all the cells that are marked as dont use.

```tcl
report_dont_use
```

### Set Don't Touch

The `set_dont_touch` command prevents the resizer commands from
modifying instances or nets.

```tcl
set_dont_touch instances_nets 
```

### Unset Don't Touch

The `unset_dont_touch` command reverse the `set_dont_touch` command.

```tcl
unset_dont_touch instances_nets
```

### Report Don't Touch

The `report_dont_touch` reports all the instances and nets that are marked as dont touch.

```tcl
report_dont_touch
```

### Buffer Ports

The `buffer_ports -inputs` command adds a buffer between the input and its
loads.  The `buffer_ports -outputs` adds a buffer between the port driver
and the output port. Inserting buffers on input and output ports makes
the block input capacitances and output drives independent of the block
internals. It uses the buffer library cell defined by `-buffer_cell` if it is given.

```tcl
buffer_ports 
    [-inputs] 
    [-outputs] 
    [-max_utilization util]
    [-buffer_cell buf_cell]
    [-verbose]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-inputs`, `-outputs` | Insert a buffer between the input and load, output and load respectively. The default behavior is `-inputs` and `-outputs` set if neither is specified. |
| `-max_utilization` | Defines the percentage of core area used. |
| `-buffer_cell`     | Specifies the buffer cell type to be used. |
| `-verbose`         | Enable verbose logging. |

#### Instance Name Prefixes

`buffer_ports` uses the following prefixes for the buffer instances that it inserts:

| Instance Prefix | Purpose |
| ----- | ----- |
| input | Buffering primary inputs |
| output | Buffering primary outputs |

### Remove Buffers

Use the `remove_buffers` command to remove buffers inserted by synthesis. This
step is recommended before using `repair_design` so that there is more flexibility
in buffering nets.  If buffer instances are specified, only specified buffer instances
will be removed regardless of dont-touch or fixed cell.  Direct input port to output port
feedthrough buffers will not be removed.
If no buffer instances are specified, all buffers will be removed except those that are associated with
dont-touch, fixed cell or direct input port to output port feedthrough buffering.

```tcl
remove_buffers
    [ instances ]
```

### Balance Row Usage

The `balance_row_usage` command balances cell utilization across hybrid row
heights (multiple single-row base sites). It models per-base-site usable row
supply (accounting for blockages, macros, and hard halos) and demand (including
multi-row cells and fixed standard cells) on local bins, and surgically swaps
movable single-row combinational cells out of locally overloaded base sites
into underloaded base sites. Candidates are ranked by area efficiency, leakage,
and—when timing constraints are loaded—setup slack, hold slack, cumulative
fanin capacitance, and output/fanin slew and capacitance limits.

```tcl
balance_row_usage
    [-target_utilization util]
    [-verbose]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-target_utilization` | Per-site local bin utilization threshold (percentage in `(0, 100]`) above which cells are swapped to another base site with headroom. The default value is `85`. |
| `-verbose` | Print per-site bin utilization summaries before and after balancing. |

### Repair Design

The `repair_design` command inserts buffers on nets to repair max slew, max
capacitance and max fanout violations, and on long wires to reduce RC delay in
the wire. It also resizes gates to normalize slews.  Use `estimate_parasitics
-placement` before `repair_design` to estimate parasitics considered
during repair. Placement-based parasitics cannot accurately predict
routed parasitics, so a margin can be used to "over-repair" the design
to compensate.

When neither the liberty libraries nor the SDC constrain fanout,
`repair_design` uses a default limit of 50 load pins to build a buffer tree
for high-fanout nets. Use `set_max_fanout` to constrain fanout explicitly.

When the design has logic standard cells and none of them is placed, as in a
netlist straight from synthesis, fanout repair by location cannot split the
loads of a net, whose pins are all at one point. Placed well taps and other
non-logic cells do not count. `repair_design` then runs its `-pre_placement`
round on the nets over their fanout limit only: it buffers them by gain and
sizes their drivers, and leaves the buffers it inserts unplaced. A design with
any placed logic standard cell is repaired as before.

```tcl
repair_design 
    [-max_wire_length max_length]
    [-slew_margin slew_margin]
    [-cap_margin cap_margin]
    [-max_utilization util]
    [-pre_placement]
    [-buffer_gain float_value] (deprecated)
    [-match_cell_footprint]
    [-reroute]
    [-verbose]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-max_wire_length` | Maximum length of wires (in microns), defaults to a value that minimizes the wire delay for the wire RC values specified by `set_wire_rc`. |
| `-slew_margin` | Add a slew margin. The default value is `0`, the allowed values are integers `[0, 100]`. |
| `-cap_margin` | Add a capactitance margin. The default value is `0`, the allowed values are integers `[0, 100]`. |
| `-max_utilization` | Defines the percentage of core area used. |
| `-pre_placement` | Enables performing an initial pre-placement sizing and buffering round. |
| `-buffer_gain` | Deprecated alias for `-pre_placement`. The passed value is ignored. |
| `-match_cell_footprint` | Obey the Liberty cell footprint when swapping gates. |
| `-reroute` | Enable resistance-aware wire rerouting to fix slew violations post-GRT (experimental). |
| `-verbose` | Enable verbose logging on progress of the repair. |

#### Instance Name Prefixes

`repair_design` uses the following prefixes for the buffer instances that it inserts:

| Instance Prefix | Purpose |
| ----- | ----- |
| fanout | Fixing max fanout |
| gain | Gain based buffering |
| load_slew | Fixing max transition violations |
| max_cap | Fixing max capacitance |
| max_length | Fixing max length |
| wire | Repairs load slew, length, and max capacitance violations in net wire segment |

### Repair Tie Fanout

The `repair_tie_fanout` command connects each tie high/low load to a copy
of the tie high/low cell.

```tcl
repair_tie_fanout 
    [-separation dist]
    [-max_fanout fanout]
    [-verbose]
    lib_port
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-separation` | Tie high/low insts are separated from the load by this value (Liberty units, usually microns). |
| `-verbose` | Enable verbose logging of repair progress. |
| `lib_port` | Tie high/low port, which can be a library/cell/port name or object returned by `get_lib_pins`. |

### Repair Timing

The `repair_timing` command repairs setup and hold violations.  It
should be run after clock tree synthesis with propagated clocks.
Setup repair is done before hold repair so that hold repair does not
cause setup checks to fail.

The worst setup path is always repaired.  Next, violating paths to
endpoints are repaired to reduced the total negative slack.

```tcl
repair_timing 
    [-setup]
    [-hold]
    [-repair_power]
    [-recover_power percent_of_paths_with_slack]
    [-vt_budget {lib_cells percent ...}]
    [-setup_margin setup_margin]
    [-hold_margin hold_margin]
    [-slack_margin slack_margin]
    [-libraries libs] (deprecated)
    [-allow_setup_violations]
    [-sequence]
    [-phases]
    [-path_group path_group]
    [-skip_pin_swap]
    [-skip_gate_cloning]
    [-skip_size_down_fanout]
    [-skip_buffering]
    [-skip_buffer_removal]
    [-skip_buffer_to_inverters]
    [-skip_last_gasp]
    [-skip_vt_swap]
    [-skip_crit_vt_swap]
    [-skip_crpr]
    [-effort low|medium|high]
    [-profile_mode mode]
    [-profile_dir dir]
    [-repair_tns tns_end_percent]
    [-max_passes passes]
    [-max_iterations iterations]
    [-max_repairs_per_pass max_repairs_per_pass]
    [-max_utilization util]
    [-max_buffer_percent buffer_percent]
    [-match_cell_footprint]
    [-verbose]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-setup` | Repair setup timing. |
| `-hold` | Repair hold timing. |
| `-repair_power` | Run batched VT-only power recovery (same engine as `repair_power`). Cannot be combined with `-recover_power`. |
| `-recover_power` | Set the percentage of paths to recover power for. The default value is `0`, and the allowed values are floats `(0, 100]`. |
| `-vt_budget` | With `-repair_power`, pairs of library cells and the most percent of the logic cells their instances may be. |
| `-setup_margin` | Add additional setup slack margin. |
| `-hold_margin` | Add additional hold slack margin. |
| `-libraries` | Deprecated. The passed value is ignored. |
| `-allow_setup_violations` | While repairing hold violations, buffers are not inserted that will cause setup violations unless `-allow_setup_violations` is specified. |
| `-sequence` | Specify a particular order of setup timing optimization moves. The default is "unbuffer vt_swap sizeup swap buffer clone split". Also accepts `buffer_to_inverters`, `reroute`, `size_down`, and `decompose`. Obeys skip flags also. |
| `-phases` | Specify a particular order of setup timing optimization phases. The default is "LEGACY LAST_GASP CRIT_VT_SWAP". The `DECOMPOSE` policy is described in [DECOMPOSE Policy](#decompose-policy). The experimental `PARALLEL_EVAL` policy is described in [PARALLEL_EVAL Policy](#parallel_eval-policy). `CAPTURE_VT_SWAP` VT-swaps capture registers with failing data-input setup checks to the VT that shortens setup without worsening output setup timing. `PARALLEL_EVAL` VT-swaps the capture flip-flops of its violating data-input setup checks itself, including multi-bit and statetable flip-flops, so it needs no `CAPTURE_VT_SWAP` after it for them. It does not swap capture latches or registers whose only violations are recovery checks; list `CAPTURE_VT_SWAP` after it for those. |
| `-path_group` | Restrict setup and hold repair to one path group: `reg2reg`, `in2reg`, `reg2out`, `in2out`, `gated_clock`, or a group the SDC defines with `group_path`. Any other name warns and repairs every path group, which is the default. A built-in group that the SDC has no `group_path` for is created, so timing reports group paths the same way `repair_timing` optimizes them. |
| `-skip_pin_swap` | Flag to skip pin swap. The default is to perform pin swap transform during setup fixing. |
| `-skip_gate_cloning` | Flag to skip gate cloning. The default is to perform gate cloning transform during setup fixing. |
| `-skip_size_down_fanout` | Flag to skip fanout gate down sizing. The default is to perform non-critical fanout gate down sizing transform during setup fixing. |
| `-skip_buffering` | Flag to skip rebuffering and load splitting. The default is to perform rebuffering and load splitting transforms during setup fixing. |
| `-skip_buffer_removal` | Flag to skip buffer removal.  The default is to perform buffer removal transform during setup fixing. |
| `-skip_buffer_to_inverters` | Flag to skip buffer-inverters swap.  The default is to perform buffer-to-double inverter replacement transform during setup fixing. |
| `-skip_last_gasp` | Flag to skip final ("last gasp") optimizations.  The default is to perform greedy sizing at the end of optimization. |
| `-skip_vt_swap` | Flag to skip threshold voltage (VT) swap optimizations.  The default is to perform VT swap optimization to improve timing QoR. |
| `-skip_crit_vt_swap` | Flag to skip critical threshold voltage (VT) swap optimizations at the end of optimization.  The default is to perform critical VT swap optimization to improve timing QoR beyond repairing just the worst path per each violating endpoint. |
| `-skip_crpr` | Disable Clock Reconvergence Pessimism Removal (CRPR) in clock paths during repair to reduce runtime at the expense of increased area and power. Timing reported during repair excludes CRPR. |
| `-effort` | Optimization effort of the `PARALLEL_EVAL` policy: `low`, `medium` or `high` (default). `low` stops when the batches stall and skips the WNS tail on the worst endpoints. `medium` declares the batch stall after half as many batches, asks twice the progress to reset it, and gives the WNS tail a quarter of the maximum tail endpoints and a quarter of the work budget of `high`. `high` runs the full tail. Other policies ignore the option, and `repair_timing` warns when `-phases` does not list `PARALLEL_EVAL`. |
| `-repair_tns` | Percentage of violating endpoints to repair (0-100). When `tns_end_percent` is zero, only the worst endpoint is repaired. When `tns_end_percent` is 100 (default), all violating endpoints are repaired. |
| `-profile_mode` | Setup repair profiler level: `0` (default) writes nothing. `1` records a lightweight runtime breakdown, counters, and WNS/TNS trajectory. `2` includes mode 1 data and adds pass/batch/move events and OpenDB edits for diagnosing repair decisions; the trace adds I/O overhead. `3` adds per-move analysis. Each `repair_timing -setup` call writes one `run_N` directory under `-profile_dir`. Mode 3 updates parasitics and timing before and after every move to observe it, so its result can differ slightly from mode 0. |
| `-profile_dir` | Directory of the profiler output; the default is `repair_setup_profile` under the current directory. |
| `-max_repairs_per_pass` | Maximum repairs per pass, default is 1. On the worst paths, the maximum number of repairs is attempted. It gradually decreases until the final violations which only get 1 repair per pass. |
| `-max_utilization` | Defines the percentage of core area used. |
| `-max_iterations` | Defines the maximum number of iterations executed when repairing setup and hold violations. The default is `-1`, which disables the limit of iterations. |
| `-max_buffer_percent` | Specify a maximum number of buffers to insert to repair hold violations as a percentage of the number of instances in the design. The default value is `20`, and the allowed values are integers `[0, 100]`. |
| `-match_cell_footprint` | Obey the Liberty cell footprint when swapping gates. |
| `-verbose` | Enable verbose logging of the repair progress. |

Use `-path_group` to focus optimization on one class of paths, where a path
starts at a primary input (`in`) or a register clock pin (`reg`) and ends at a
register data pin (`reg`) or a primary output (`out`). `gated_clock` is the
group of clock gating checks, whose endpoints are the enable inputs of gates
driving the clock network; those paths are never part of `reg2reg` or `in2reg`,
matching how OpenSTA reports them.

An endpoint is repaired when the group's own worst path at that endpoint
violates, and the slack that drives WNS, TNS and the repair order is that
group's slack rather than the endpoint's. This matters because an endpoint
hosts paths from several groups at once: a register data pin fed by both a
primary input and another register is in `in2reg` and `reg2reg` at the same
time, and its overall worst path decides neither group on its own. The groups
therefore overlap rather than partition - the same endpoint can be repaired
under two of them - and `repair_timing -path_group G` agrees with
`report_checks -path_group G` on which paths are violating.

A group the SDC defines with `group_path`, for example `group_path -name G
-through <nets>`, is used as it is: an endpoint is repaired when it has a
violating path in that group, and its slack is the worst of those paths. Its
endpoints are not classified as the built-in groups' are. Repair moves can
change an endpoint's paths outside the group, which can get worse; an
unrestricted `repair_timing` afterwards repairs those.

Group membership is evaluated by scanning endpoints directly with OpenSTA's
`VisitPathEnds` rather than running per-endpoint `findPathEnds` queries,
pruning non-violating endpoints in O(1) from cached vertex slacks (in scalar
mode) and parallelizing large scans across `set_thread_count` workers. Under
`PARALLEL_EVAL`, endpoint worst paths are cached across the batch and WNS/TNS
are collected in one pass, keeping runtime close to an unrestricted run.

The startpoint TNS column only reflects the start side of the group, since a
startpoint's worst path can leave the group.

Use`-recover_power` to specify the percent of paths with positive slack which
will be considered for gate resizing to save power. It is recommended that
this option be used with global routing based parasitics.

#### PARALLEL_EVAL Policy

`-phases PARALLEL_EVAL` repairs setup timing in batches: worker threads
estimate the moves of many targets at once, the non-conflicting moves with the
best estimates are committed as one batch, and one timing update judges the
batch against its checkpoint. Batches stop when they stall, and a WNS tail
then works on the worst endpoints one batch at a time. The policy differs from
`LEGACY` in these ways:

- Threads: `set_thread_count` gives the policy its workers (the thread count
  minus one). The result does not depend on the thread count. Endpoint scans
  of 4096 endpoints or more also run on the workers. Buffer tree planning on
  the workers counts its warnings instead of logging them, and the phase ends
  with one warning that lists the counts; a single-thread run logs each one.
- Area: a batch that leaves the design above `-max_utilization` is undone,
  and the first such batch prints a warning. The design area counts the
  standard cells, not macros or fillers. Without `-max_utilization` there is
  no area limit, as in `LEGACY`.
- Iterations: `-max_iterations` counts batches, the WNS tail included.
- Retries: an instance in three undone batches is not tried again in the
  run, the WNS tail included.
- Progress: without `-verbose` the progress table prints the first and the
  final row only; `-verbose` prints a row per batch.
- Effort: `-effort` tunes the stall and WNS tail limits.
- Moves: `-sequence` lists the moves of the batches; the default is
  `unbuffer vt_swap sizeup buffer split decompose`, and the `-skip_*` options
  apply. Without `-sequence` the WNS tail also tries `swap` and `size_down`.
  Buffering plans up to three buffer trees per driver with fewer than 20
  loads, for at most 128 targets per batch, worst slack first.
- Endpoints: `-repair_tns` limits each batch to that share of the violating
  endpoints, as `LEGACY` limits the endpoints it repairs. When `-repair_tns 0`
  is given, batches focus strictly on the worst path (zero WNS drift tolerance
  and the multi-bit flip-flop bank-swap TNS exemption / bank-split salvage
  apply, just as in the WNS tail).
- Flip-flops: `vt_swap` and `sizeup` swap a flip-flop that launches a
  violating path, and `vt_swap` also swaps the flip-flop that captures a
  violating endpoint. Every flip-flop swap, single- or multi-bit, is judged
  the same way over the setup checks of its data inputs and the paths its
  outputs launch: it may not lower their worst setup slack, and it is scored
  by the rise of that worst slack or, when larger, by the gain of its own path
  bounded by the change in their summed negative slack. The other loads of its
  input nets may not fall below the worst slack of the design by more than
  that gain, its connected outputs keep their max capacitance and max slew,
  and hold is left to hold repair. A register that drives a clock in any mode,
  or lies on a generated clock's source path, is never swapped. In the WNS
  tail, a batch of only multi-bit flip-flop swaps that improves WNS is kept
  even when it loses more TNS than the tail otherwise allows, unless missed
  batches are still pending.
- Path groups: under `-path_group` a batch is judged by the group's WNS and
  TNS, as in `LEGACY`. The paths beside a move are still kept above the
  design's worst slack, whatever group they belong to.
- No effect: `-max_passes` and `-max_repairs_per_pass` drive the
  per-endpoint policies only; `repair_timing` warns when they are given and
  `-phases` lists only `PARALLEL_EVAL` or `DECOMPOSE`.
- Profiling: `-profile_mode` records the batch decisions under
  `-profile_dir`.

#### DECOMPOSE Policy

`-phases DECOMPOSE` restructures timing-critical multi-input complex gates
(up to 8 inputs) into equivalent trees of faster lower-stack primitives.
Cell Boolean functions and pin roles are extracted from Liberty `FuncExpr`
trees at runtime without cell-name patterns, and every candidate DAG is
checked for bit-exact truth-table equivalence before timing evaluation.

- Baseline: a candidate plan is accepted only when its polarity-propagated
  Liberty arc slack beats the best swappable single-cell VT/drive variant of
  the original gate, accounting for fanin capacitance changes, critical
  sibling side loads, upstream `max_capacitance` limits, and local hop/via RC
  penalties.
- Batches: worker threads (`set_thread_count`) plan candidate replacements in
  parallel; non-overlapping cones are committed in a journaled batch with one
  incremental timing update and binary-split rollback if a cone regresses or
  exceeds `-max_utilization`.
- Options: `-path_group`, `-repair_tns`, `-setup_margin`, `-max_iterations`
  (counting batch passes), `-max_utilization`, and `-match_cell_footprint`
  apply; `-max_passes` and `-max_repairs_per_pass` have no effect.
- Skipped gates: a gate in a region or a group, or a gate whose pin is the
  `START`, `STOP`, internal scan-enable, or test-mode pin of a scan chain, is
  not decomposed, and a two-gate pair is merged only when the supply pins of
  both gates connect to the same nets.
- OpenDB properties: like other moves that delete instances, decomposition
  drops the properties of the gates and the net it replaces, and an ECO undo
  restores those objects without their properties.
- Replacement cells: like other cells that `repair_timing` inserts, they get
  no supply connection, region or group, and detailed placement legalizes
  them.
- Parasitics: after `read_spef`, until the next `estimate_parasitics`, the
  `DECOMPOSE` phase and the `decompose` move are skipped with a warning.
  Detailed-routing parasitics skip them the same way.
- Moves: `decompose` can also be listed in `-sequence` for `LEGACY` or
  `PARALLEL_EVAL`. Replacement instances use the `<orig>_dg<N>` suffix (or
  `<sink>_dg<N>` when merging a two-gate pair) and internal nets use
  `<base>_dnet<N>`.

#### Instance Name Prefixes

`repair_timing` uses the following prefixes for the buffer and gate instances that it inserts:

| Instance Prefix | Purpose |
| ----- | ----- |
| clone | Gate cloning |
| hold | Hold fixing |
| rebuffer | Buffering for setup fixing |
| split | Split off non-critical loads behind a buffer to reduce load |

### Repair Power

The `repair_power` command (also available as `repair_timing -repair_power`)
swaps cells (combinational and sequential) to a
higher-VT variant of the same footprint where setup and hold slack allow,
ranking swaps by total power saved at STA activities per unit of setup slack
spent. Unlike `repair_timing -recover_power`, it performs batched VT-only swaps
without resizing or buffering and supports explicit VT cell-share budgets via
`-vt_budget`. A batch is kept only while setup and hold worst slack stay above
their margin (or no worse than at the start when already violating) and total
negative slack stays within 1% of the start. Swaps whose estimate
creates or worsens a max slew or capacitance violation are skipped.

With `-vt_budget`, the command first brings each budget's share of the logic
cells down to its limit, taking the swaps that spend the least setup slack
first. It keeps the setup contract while it can; then it allows endpoints to
fall to the setup worst slack (spending the full room of each swap), and while
that stalls it lowers the floor by a growing share of the clock period. The
power swaps that follow preserve every budget. Instances that cannot change VT,
such as clock cells, raise a budget's limit to their count.

```tcl
repair_power
    [-setup_margin setup_margin]
    [-hold_margin hold_margin]
    [-vt_budget {lib_cells percent ...}]
    [-verbose]
```

For example, `-vt_budget {*_SL 5 {*_SL *_L} 20}` keeps the `*_SL` cells at
most 5% of the logic cells, and the `*_SL` and `*_L` cells together at most
20%.

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-setup_margin` | Setup slack the moves leave untouched. The default is 0. |
| `-hold_margin` | Hold slack the moves leave untouched. The default is 0. |
| `-vt_budget` | Pairs of library cells, as names, patterns or `get_lib_cells` objects, and the most percent of the logic cells their instances may be. Budgets may share cells. |
| `-verbose` | Print one row per batch. |

### Repair Clock Nets

The `clock_tree_synthesis` command inserts a clock tree in the design
but may leave a long wire from the clock input pin to the clock tree
root buffer.

The `repair_clock_nets` command inserts buffers in the
wire from the clock input pin to the clock root buffer.

```tcl
repair_clock_nets 
    [-max_wire_length max_wire_length]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-max_wire_length` | Maximum length of wires (in microns), defaults to a value that minimizes the wire delay for the wire RC values specified by `set_wire_rc`. |

### Repair Clock Inverters

The repair_clock_inverters command replaces an inverter in the clock
tree with multiple fanouts with one inverter per fanout.  This
prevents the inverter from splitting up the clock tree seen by CTS.
It should be run before clock_tree_synthesis.

```tcl
repair_clock_inverters
```

### Report Design Area

The `report_design_area` command reports the area of the design's components
and the utilization.

```tcl
report_design_area
```

### Report Placement Density

The `report_placement_density` command reports the placement density of the core, or with `-region` of the rectangle given by two opposite corners, for the placement as it currently stands in the database. Only the part of the region inside the core counts.

The density is counted as the GUI's placement density heat map counts it with its default settings: the area of the placed instances inside the region over the area of the region. Fixed instances, macros, taps and endcaps count; filler cells, pads and covers do not. The density goes over `1` where instances overlap.

The report also gives the blocked area, where no standard cell can be placed: off the rows, under placement blockages, and in the halos of placed instances. Soft blockages and soft halos do not block, and partial blockages block whole, as in detailed placement. The area under a macro, or under an instance with a hard halo, is instance area, not blocked area. The free area is what is left for new standard cells: the area inside the core less the blocked area and the instance area.

The instance and blocked areas are kept per GCell, the global router's grid: squares from the lower left corner of the die, sized from the routing track pitches, so the routing layers must be set, as `set_routing_layers` does. The density of a GCell, or of any region made of whole GCells, is exact. A GCell the region covers only in part adds that share of its instance and blocked areas, as if they were spread evenly over the GCell. The report states the GCell size.

```tcl
report_placement_density
    [-region {x1 y1 x2 y2}]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-region` | The two opposite corners of the region to measure, in microns. The default is the core area. |

### Report Floating Nets

The `report_floating_nets` command reports nets with connected loads but no connected drivers.

```tcl
report_floating_nets 
    [-verbose]
```

### Report Overdriven Nets

The `report_overdriven_nets` command reports nets with connected by multiple drivers.

```tcl
report_overdriven_nets
    [-include_parallel_driven]
    [-verbose]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-include_parallel_driven` | Include nets that are driven by multiple parallel drivers. |
| `-verbose` | Print the net names. |

### Eliminate Dead Logic

The `eliminate_dead_logic` command eliminates dead logic, i.e. it removes standard cell instances which can be removed without affecting the function of the design.

```tcl
eliminate_dead_logic
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-verbose` | Print the net names. |

## Useful Developer Commands

If you are a developer, you might find these useful. More details can be found in the [source file](./src/Resizer.cc) or the [swig file](./src/Resizer.i).

| Command Name | Description |
| ----- | ----- |
| `repair_setup_pin` | Repair setup pin violation. |
| `parse_time_margin_arg` | Get the raw value for timing margin (e.g. `slack_margin`, `setup_margin`, `hold_margin`) |
| `parse_percent_margin_arg` | Get the above margin in perentage format. |
| `parse_margin_arg` | Same as `parse_percent_margin_arg`. |
| `parse_max_util` | Check maximum utilization. |
| `parse_max_wire_length` | Get maximum wirelength. |
| `check_max_wire_length` | Check if wirelength is allowed by rsz for minimum delay. |

### Setting Optimization Configuration

The `set_opt_config` command configures optimization settings that apply to
data cell selection, affecting all optimization commands like repair_design and repair_timing.
However, this does not apply to clock cell selection in clock_tree_synthesis or repair_clock_nets.

```tcl
set_opt_config 
    [-limit_sizing_area float_value]
    [-limit_sizing_leakage float_value]
    [-keep_sizing_site boolean_value]
    [-keep_sizing_vt boolean_value]
    [-set_early_sizing_cap_ratio float_value]
    [-set_early_buffer_sizing_cap_ratio float_value]
    [-disable_buffer_pruning boolean_value]
    [-rebuffer_size_driver boolean_value]
    [-sizing_area_limit float_value] (deprecated)
    [-sizing_leakage_limit float_value] (deprecated)
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-limit_sizing_area` | Exclude cells from sizing if their area exceeds <float_value> times the current cell's area. For example, with 2.0, only cells with an area <= 2X the current cell's area are considered. The area is determined from LEF, not Liberty. |
| `-limit_sizing_leakage` | Exclude cells from sizing if their leakage power exceeds <float_value> times the current cell's leakage. For example, with 2.0, only cells with leakage <= 2X the current cell's leakage are considered. Leakage power is based on the current timing corner. If no larger cell is within the limit, the smallest larger cell is still allowed so the current cell can always be upsized. |
| `-keep_sizing_site` | Ensure cells retain their original site type during sizing. This prevents short cells from being replaced by tall cells (or vice versa) in mixed-row designs. |
| `-keep_sizing_vt` | Preserve the cell's VT type during sizing, preventing swaps between HVT and LVT cells. This works only if VT layers are defined in the LEF obstruction section. |
| `-set_early_sizing_cap_ratio` | Maintain the specified ratio between input pin capacitance and output pin load when performing initial sizing of gates. |
| `-set_early_buffer_sizing_cap_ratio` | Maintain the specified ratio between input pin capacitance and output pin load when performing initial sizing of buffers. |
| `-disable_buffer_pruning` | Disable buffer pruning to improve hold fixing by not filtering out delay cells or slow buffers. |
| `-rebuffer_size_driver` | In timing-driven global placement rebuffering, choose the driver cell together with the buffer tree: each candidate tree is evaluated with each cell the driver may be sized to, and the smallest total area that meets the slack target is used. This lets an upsized driver replace buffers. Candidate cells follow the other sizing options, e.g. `-keep_sizing_vt`. Fixed, sequential and multi-output drivers keep their cell. This can improve timing and area, but it can add significant runtime to timing-driven global placement, because each driver resize triggers an incremental timing update of the nets driving that driver's inputs. Off by default. |
| `-sizing_area_limit` | Deprecated.   Use -limit_sizing_area instead. |
| `-sizing_leakage_limit` | Deprecated.  Use -limit_sizing_leakage instead. |

### Reporting Optimization Configuration

The `report_opt_config` command reports current optimization configuration

```tcl
report_opt_config 
```

### Resetting Optimization Configuration

The `reset_opt_config` command resets optimization settings applied from `set_opt_config` command.
If no options are specified, all optimization configurations are reset.

```tcl
reset_opt_config 
    [-limit_sizing_area]
    [-limit_sizing_leakage]
    [-keep_sizing_site]
    [-keep_sizing_vt]
    [-set_early_sizing_cap_ratio]
    [-set_early_buffer_sizing_cap_ratio]
    [-disable_buffer_pruning]
    [-rebuffer_size_driver]
    [-sizing_area_limit] (deprecated)
    [-sizing_leakage_limit] (deprecated)
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-limit_sizing_area` | Remove area restriction during sizing. |
| `-limit_sizing_leakage` | Remove leakage power restriction during sizing. |
| `-keep_sizing_site` | Remove site restriction during sizing. |
| `-keep_sizing_vt` | Remove VT type restriction during sizing. |
| `-set_early_sizing_cap_ratio` | Remove capacitance ratio setting for early sizing. |
| `-set_early_buffer_sizing_cap_ratio` | Remove capacitance ratio setting for early buffer sizing. |
| `-disable_buffer_pruning` | Restore buffer pruning for optimization. |
| `-rebuffer_size_driver` | Stop sizing drivers during rebuffering. |
| `-sizing_area_limit` | Deprecated.  Use -limit_sizing_area instead. |
| `-sizing_leakage_limit` | Deprecated.  Use -limit_sizing_leakage instead. |

### Setting Global Sizing Configuration

The `set_global_sizing_config` command configures the Lagrangian-Relaxation
global gate sizing phase (`repair_timing -phases GLOBAL_SIZING`). Values
persist on the block as dbProperties.

```tcl
set_global_sizing_config
    [-max_iterations int_value]
    [-timing_bias float_value]
    [-power_objective objective]
    [-size_registers boolean_value]
    [-include_clock_network boolean_value]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-max_iterations` | Maximum number of LR iterations. Default 20. |
| `-timing_bias` | Dimensionless timing weight multiplier relative to power in the LR objective. Default 1.0. |
| `-power_objective` | Power metric minimized by global sizing: `total` (default; leakage plus internal and input-pin switching power using OpenSTA switching activities) or `leakage` (static cell leakage). |
| `-size_registers` | If true, allow global sizing to resize flip-flops (latches are excluded). Default false. |
| `-include_clock_network` | If true, allow global sizing to resize cells driving clock nets. Default false. |

### Reporting Global Sizing Configuration

The `report_global_sizing_config` command reports the current global sizing
configuration. Each value shows the configured override or `undefined` when
the option has not been set (the policy falls back to its built-in default).

```tcl
report_global_sizing_config
```

### Resetting Global Sizing Configuration

The `reset_global_sizing_config` command clears global sizing configuration
that was applied with `set_global_sizing_config`. With no options, all
global sizing configuration is reset. Cleared options revert to the
policy's built-in defaults.

```tcl
reset_global_sizing_config
    [-max_iterations]
    [-timing_bias]
    [-power_objective]
    [-size_registers]
    [-include_clock_network]
```

### Finding Equivalent Cells

The `report_equiv_cells` command finds all functionally equivalent library cells for a given library cell with relative area and leakage power details.

```tcl
report_equiv_cells 
    [-match_cell_footprint]
    [-all]
    [-vt]
    lib_cell
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-match_cell_footprint` | Limit equivalent cell list to include only cells that match library cell_footprint attribute. |
| `-all` | List all equivalent cells, ignoring sizing restrictions and cell_footprint.  Cells excluded due to these restrictions are marked with an asterisk. |
| `-vt`  | List all threshold voltage (VT) equivalent cells such as HVT, RVT, LVT, SLVT. |

### Reporting Buffers

The `report_buffers` command reports all usable buffers to include for optimization.
Usable buffers are standard cell buffers that are not clock buffers, always on buffers,
level shifters, or buffers marked as dont-use.  VT type, cell site,
cell footprint and leakage are also reported.

```tcl
report_buffers
    [-filtered]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-filtered` | Report buffers after filtering based on threshold voltage, cell footprint, drive strength and cell site.  Subset of filtered buffers are used for rebuffering. |

### Reporting VT Usage

The `report_vt_usage` command reports the instance count, area, and leakage
power of each threshold voltage (VT) type, and their share of the total. The VT type of a
cell comes from the implant layers in its LEF obstructions, as in
`report_buffers`. Cells without an implant layer are reported in a `-` row,
listed last. Only `CORE` standard cells are counted, so fillers, tap and endcap
cells, tie cells, and macros are left out. By default, leakage is the liberty
leakage of each cell times its instance count: per primary power pin, the
average of the state-dependent `leakage_power` values. It needs no activity, so
it is fast, and it can differ from `report_power`, which weighs the states by
duty (`-activity_weighted`). VT types are listed by name unless `-vt_order`
sets the order.

```tcl
report_vt_usage
    [-verbose]
    [-activity_weighted]
    [-vt_order vt_names]
    [module_inst]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-verbose` | Also report each cell master under its VT type. |
| `-activity_weighted` | Weight state-dependent leakage by state duty from activity, as `report_power` does. The first call propagates activity over the whole design. |
| `-vt_order` | List of VT type names to report first, in this order, such as `{SL L R}`. VT types not in the list follow by name. A name with no cells gets a warning. |
| `module_inst` | Report only the cells under this hierarchical module instance. The default is the whole design. |

#### Example

Count%, Area%, and Leak% are shares of the total over the CORE cells. Area is
in square microns, leakage in watts.

```tcl
report_vt_usage -vt_order {SL L R}
```

```text
VT type report:    Count   Count%         Area    Area%   Leakage(W)    Leak%
  SL                 125   34.15%        20.53   48.60%    1.335e-06   94.94%
  L                   61   16.67%         4.69   11.11%    4.773e-08    3.39%
  R                  180   49.18%        17.01   40.28%    2.344e-08    1.67%
  Total              366  100.00%        42.24  100.00%    1.407e-06  100.00%
```

### Reporting Delay Estimator Accuracy

The `report_delay_estimator_accuracy` command compares a delay
estimator's predictions against the reference STA delay for a candidate
library cell at the given instance.  It is intended as a developer aid
for evaluating estimator accuracy when sizing.  The estimator runs with the
STA slew bias of the setup repair policies, which corrects the table slew of
the fanin driver stage with STA slews sampled at three loads.

```tcl
report_delay_estimator_accuracy
    -inst instance
    -lib_cell lib_cell
    -estimator estimator
    [-delay_levels level]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-inst` | Instance whose driver pin is used as the candidate sizing site. Required. |
| `-lib_cell` | Liberty cell to evaluate as a replacement for `-inst`. Must resolve to exactly one cell. Required. |
| `-estimator` | Delay estimator to evaluate. Required. `legacy`: the estimate of the LEGACY moves, the gate delay at the current load plus the fanin drive resistance times the input pin cap. `stage_window`: Liberty tables propagated over a window of stages around the target (see `-delay_levels`), as the Mt moves estimate. |
| `-delay_levels` | Number of downstream stages to include in the accuracy comparison: `0`, `1`, or `2`. Default `0`. Not valid for the `legacy` estimator. |

### Reporting Rebuffering Delay Estimator Accuracy

The `report_delay_estimator_accuracy_for_rebuffering` command plans and scores
the Rebuffer trees of a driver as RebufferMt does in `PARALLEL_EVAL`, and
compares the estimate of the tree it scores best, including its target and
side-load paths, with post-ECO STA.

```tcl
report_delay_estimator_accuracy_for_rebuffering
    -inst instance
    [-driver_pin pin]
    [-delay_levels level]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-inst` | Instance whose output net is rebuffered. Required. |
| `-driver_pin` | Output pin of `-inst` to rebuffer. Without it, the report takes the worst setup path through any output pin of `-inst` and rebuffers the output pin on that path. |
| `-delay_levels` | Stages before and after the driver stage in the estimator window: `0`, `1`, or `2`. Default `1`. |

### Optimizing Arithmetic Modules

The `replace_arith_modules` command optimizes design performance by intelligently swapping hierarchical arithmetic modules based on realistic timing models.
This command analyzes critical timing paths and replaces arithmetic modules with equivalent but architecturally different implementations to
improve Quality of Results (QoR) for the specified target.

#### Arithmetic Module Types

Yosys and OpenROAD support the following arithmetic module variants with different timing/area trade-offs.

ALU (Arithmetic Logic Unit) Variants

Han-Carlson (default)
: Balanced delay and area.  Best for general purpose applications.

Kogge-Stone
: Fastest, largest area.  Best for timing-constrained designs.

Brent-Kung
: Slower, smaller area.  Best for area-constrained designs.

Sklansky
: Moderate delay/area.  Best for balanced optimization.

MACC (Multiply-Accumulate) Variants

Booth (default)
: Balanced delay and area.  Best for general purpose applications.

Base (Han-Carlson)
: Fastest, potentially larger area.  Best for timing-constrained designs.

#### Requirements for Arithmetic Module Swap

1. Hierarchical netlist with arithmetic operators.  Yosys can produce such designs by enabling "wrapped operator synthesis".
In OpenROAD-flow-scripts, this can be done as follows:

cd OpenROAD-flow-scripts/flow

make SYNTH_WRAPPED_OPERATORS=1

This requires a Verilog netlist.  DEF netlist alone is not sufficient for hierarchical optimization.

2. Hierarchically linked design.  The design needs to be linked to preserve hierarchical boundaries.  For example,

link_design top -hier

read_db -hier

```tcl
replace_arith_modules 
    [-path_count num_critical_paths]
    [-slack_threshold float]
    [-target setup | hold | power | area]
```

#### Options

| Switch Name | Description |
| ----------- | ---------- |
| `-path_count`           | Number of critical paths to analyze to identify candidate arithmetic modules to swap. The default value is `1000`, and the allowed values are integers. |
| `-slack_threshold`      | Slack threshold in library time units.  Use positive values to include paths with small positive slack. The default value is `0.0`, and the allowed values are floats. |
| `-target`               | Optimization target. Valid types are `setup`, `hold`, `power`, `area`. Default type is `setup`, and the allowed value is string. |

#### Arguments

Setup
ALU: replace all candidate modules with Kogge-Stone (fastest)
MACC: replace all candidate modules with Base (fastest)

Hold
Not available yet

Power
Not available yet

Area
Not available yet

#### SEE ALSO

replace_hier_module

#### EXAMPLES

Arithmetic modules follow this naming convention per Yosys:

ALU_\<io_config\>_\<width\>_\<config\>_\<architecture\>

MACC_\<io_config\>_\<width\>_\<architecture\>

Examples:

ALU_20_0_25_0_25_unused_CO_X_HAN_CARLSON

ALU_20_0_25_0_25_unused_CO_X_KOGGE_STONE

ALU_20_0_25_0_25_unused_CO_X_BRENT_KUNG

ALU_25_0_20_0_25_unused_CO_X_SKLANSKY

\\MACC_14'10001011010100_19_BOOTH

\\MACC_14'10001011010100_19_BASE

## Example scripts

A typical `resizer` command file (after a design and Liberty libraries have
been read) is shown below.

```
read_sdc gcd.sdc

set_wire_rc -layer metal2

set_dont_use {CLKBUF_* AOI211_X1 OAI211_X1}

buffer_ports
repair_design -max_wire_length 100
repair_tie_fanout LOGIC0_X1/Z
repair_tie_fanout LOGIC1_X1/Z
#clock tree synthesis...
repair_timing
```

Note that OpenSTA commands can be used to report timing metrics before
or after resizing the design.

```
set_wire_rc -layer metal2
report_checks
report_tns
report_wns
report_checks

repair_design

report_checks
report_tns
report_wns
```

## Regression tests

There are a set of regression tests in `./test`. For more information, refer to this [section](../../README.md#regression-tests).

Simply run the following command:

```shell
bazelisk test //openroad/rsz/...
```

## Limitations

## Using the Python interface to rsz

```{warning}
The `Python` interface is currently in development and is subject to change.
```

The `Python` API tries to stay close to the API defined in the `C++` class
`Resizer` that is located [here](./include/rsz/Resizer.hh).

When initializing a design, a sequence of `Python` commands might look like
the following:

```python
from openroad import Design, Tech

tech = Tech()
tech.readLiberty("my_lib.lib")
tech.readLef("my_tech.lef")

design = Design(tech)
design.readDef("my_design.def")

resizer = design.getResizer()
```

Here are some common operations on the `Resizer` object:

```python
resizer.setMaxUtilization(0.8)
resizer.bufferInputs(None, False)
resizer.bufferOutputs(None, False)
resizer.repairDesign(0.0, 0.0, 0.0, 0.0, False, False)
resizer.repairClkNets(0.0)
resizer.repairClkInverters()
resizer.repairHold(0.0, 0.0, False, 0.2, 10000, -1, False, False)
resizer.eliminateDeadLogic(True)
resizer.reportLongWires(10, 2)
resizer.reportDontUse()
resizer.reportDontTouch()
```

There are also some useful `Python` functions located in the
[`rsz_aux.py`](./test/rsz_aux.py) file that provide Pythonic keyword-argument
wrappers with unit conversions (microns → metres, nanoseconds → seconds,
percentages → fractions), but these are not considered part of the *final*
API and may be subject to change.

## License

BSD 3-Clause License. See [LICENSE](../../LICENSE) file.
