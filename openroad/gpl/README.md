# Global Placement

The global placement module in OpenROAD (`gpl`) is based on the open-source
RePlAce tool, from the paper "Advancing Solution Quality and Routability Validation
in Global Placement".

Features:

-   Analytic and nonlinear placement algorithm. Solves
    electrostatic force equations using Nesterov's method.
    ([link](https://cseweb.ucsd.edu/~jlu/papers/eplace-todaes14/paper.pdf))
-   Verified with various commercial technologies and research enablements using OpenDB
    (7/14/16/28/45/55/65nm).
-   Verified deterministic solution generation with various compilers and OS.
-   Supports Mixed-size placement mode.

| <img src="./doc/image/adaptec2.inf.gif" width=350px> | <img src="./doc/image/coyote_movie.gif" width=400px> |
|:--:|:--:|
| Visualized examples from ISPD 2006 contest; adaptec2.inf |Real-world Design: Coyote (TSMC16 7.5T) |

## Commands

```{note}
- Parameters in square brackets `[-param param]` are optional.
- Parameters without square brackets `-param2 param2` are required.
```

### Global Placement

When using the `-timing_driven` flag, `gpl` does a virtual `repair_design` 
to find slacks and
weight nets with low slack. It adjusts the worst slacks (modified with 
`-timing_driven_nets_percentage`) using a multiplier (modified with 
`-timing_driven_net_weight_max`). The multiplier is at its full value for the
worst 0.2% of the timing-constrained nets and is scaled down linearly to 1.0 at
the `timing_driven_nets_percentage` point. That 0.2% is a fraction of the whole
design, not of the selected set, so `timing_driven_nets_percentage` moves only
the top of the ramp. Use the `set_wire_rc` command to set
resistance and capacitance of estimated wires used for timing. 

Timing-driven iterations are triggered based on a list of overflow threshold 
values. Each time the placer execution reaches these overflow values, the 
resizer is executed. This process can be costly in terms of runtime. The 
overflow values for recalculating weights can be modified with 
`-timing_driven_net_reweight_overflow`, you may use less overflow threshold 
values to decrease runtime, for example.

You can also set an overflow value for `keep_resize_below_overflow`, when below that, the modifications made by the rsz tool are maintained (non-virtual `repair_design`).

When using the `-power_driven` flag, `gpl` weights nets by their switching
activity, so that nets that toggle often are kept short and use less switching
power. The activity is read from `read_saif`, `read_vcd` or
`set_power_activity` if given, otherwise from the OpenSTA default propagation,
in the same scene (`set_scene`) that `report_power` uses. The extra weight
scales with activity and covers both signal and clock nets. A signal net gets
it directly. For a clock net, `gpl` predicts the sink clusters that
`clock_tree_synthesis -sink_clustering_enable` would build at the current
placement with the `set_cts_config` settings, and adds a virtual leaf net over
each cluster, weighted by the activity of the clock. The leaf nets are
predicted at each overflow of `-power_driven_clock_leaf_overflow`, and again
right after each timing-driven iteration.

When the routability-driven option is enabled, `gpl` measures routing
congestion along a monotone schedule of falling overflow thresholds during the
Nesterov descent, using RUDY by default (or FastRoute when
`-routability_use_grt` is set). When the weighted congestion exceeds the target
RC (`-routability_target_rc_metric`), standard cells in congested tiles are
inflated in place—split across each hot tile's cells by the RUDY demand on
their pins (or by cell area on the GRT path)—paid for by removing fillers,
without snapshots or reverts.

With timing-driven and routability-driven placement enabled, retained timing
repairs also inflate new cells in congested areas after routability refinement
finishes. This shares the inflation budget and removes fillers to pay for added
area, without raising density.

Initial-placement arguments
- They begin with `-initial_place`.
- `-initial_place_max_iter`, `-initial_place_max_fanout`

Routability-driven arguments
- They begin with `-routability`.
- `-routability_use_grt`, `-routability_target_rc_metric`, `-routability_max_density`, `-routability_inflation_ratio_coef`, `-routability_max_inflation_ratio`, `-routability_min_congestion_for_inflation`, `-routability_max_inflation_total`, `-routability_inflation_overflow`, `-routability_max_inflation_step`, `-routability_rc_coefficients`

Timing-driven arguments
- They begin with `-timing_driven`.
- `-timing_driven_net_reweight_overflow`, `-timing_driven_net_weight_max`, `-timing_driven_nets_percentage`, `keep_resize_below_overflow`, `-timing_driven_repair_timing`, `-timing_driven_repair_tns_end_percent`

Power-driven arguments
- `-power_driven_net_weight`, `-power_driven_clock_leaf_overflow`

```tcl
global_placement
    [-skip_initial_place]\
    [-force_center_initial_place]\
    [-skip_nesterov_place]\
    [-timing_driven]\
    [-power_driven]\
    [-routability_driven]\
    [-incremental]\
    [-skip_io]\
    [-place_ios]\
    [-bin_grid_count grid_count]\
    [-density target_density]\
    [-init_density_penalty init_density_penalty]\
    [-init_wirelength_coef init_wirelength_coef]\
    [-min_phi_coef min_phi_coef]\
    [-max_phi_coef max_phi_coef]\
    [-reference_hpwl reference_hpwl]\
    [-overflow overflow]\
    [-initial_place_max_iter initial_place_max_iter]\
    [-initial_place_max_fanout initial_place_max_fanout]\
    [-routability_use_grt]\
    [-routability_target_rc_metric routability_target_rc_metric]\
    [-routability_max_density routability_max_density]\
    [-routability_inflation_ratio_coef routability_inflation_ratio_coef]\
    [-routability_max_inflation_ratio routability_max_inflation_ratio]\
    [-routability_min_congestion_for_inflation routability_min_congestion_for_inflation]\
    [-routability_max_inflation_total routability_max_inflation_total]\
    [-routability_inflation_overflow routability_inflation_overflow]\
    [-routability_max_inflation_step routability_max_inflation_step]\
    [-routability_rc_coefficients routability_rc_coefficients]\
    [-keep_resize_below_overflow keep_resize_below_overflow]\
    [-timing_driven_net_reweight_overflow timing_driven_net_reweight_overflow]\
    [-timing_driven_net_weight_max timing_driven_net_weight_max]\
    [-timing_driven_nets_percentage timing_driven_nets_percentage]\
    [-timing_driven_repair_timing]\
    [-timing_driven_repair_tns_end_percent timing_driven_repair_tns_end_percent]\
    [-power_driven_net_weight power_driven_net_weight]\
    [-power_driven_clock_leaf_overflow power_driven_clock_leaf_overflow]\
    [-custom_net_weights custom_net_weights]\
    [-pad_left pad_left]\
    [-pad_right pad_right]\
    [-disable_revert_if_diverge]\
    [-disable_pin_density_adjust]\
    [-enable_routing_congestion]\
    [-virtual_cts]\
    [-virtual_cts_max_skew_fraction virtual_cts_max_skew_fraction]\
    [-random_seed random_seed]\
    [-perturb_dist perturb_dist]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-timing_driven` | Enable timing-driven mode. See [link](#timing-driven-arguments) for timing-specific arguments. |
| `-power_driven` | Enable power-driven mode. See [link](#power-driven-arguments) for power-specific arguments. |
| `-routability_driven` | Enable routability-driven mode. See [link](#routability-driven-arguments) for routability-specific arguments. |
| `-skip_initial_place` | Skip the initial placement (conjugate gradient solving) before Nesterov placement. Initial placement improves HPWL by ~5% on large designs. Equivalent to `-initial_place_max_iter 0`. | 
| `-skip_nesterov_place` | Skip the nesterov placement. | 
| `-force_center_initial_place` | Initiate instances at the center of the core (or region) before initial placement, even if they already have a valid ODB location. By default, the placer will use the existing ODB locations if available. |
| `-incremental` | Enable the incremental global placement. Users would need to tune other parameters (e.g., `init_density_penalty`) with pre-placed solutions. | 
| `-bin_grid_count` | Set bin grid's counts. The internal heuristic defines the default value. Allowed values are integers `[64,128,256,512,...]`. |
| `-density` | Set target density. The default value is `0.7` (i.e., 70%). Allowed values are floats `[0, 1]`. |
| `-init_density_penalty` | Set initial density penalty. The default value is `8e-5`. Allowed values are floats `[1e-6, 1e6]`. |
| `-init_wirelength_coef` | Set initial wirelength coefficient. The default value is `0.25`. Allowed values are floats. |
| `-min_phi_coef` | Set `pcof_min` ($\mu_k$ Lower Bound). The default value is `0.95`. Allowed values are positive floats. Recommended values are in the range `[0.95, 1.05]`. |
| `-max_phi_coef` | Set `pcof_max` ($\mu_k$ Upper Bound). Default value is `1.05`. Allowed values are positive floats. Recommended values are in the range `[1.00-1.20, float]`. |
| `-reference_hpwl` | Set $\Delta HPWL_{ref}$. Default value is `466e6`. Allowed values are positive floats. See Eq. 36 in [ePlace](https://cseweb.ucsd.edu/~jlu/papers/eplace-todaes14/paper.pdf) |
| `-overflow` | Set target overflow for termination condition. The default value is `0.1`. Allowed values are floats `[0, 1]`. |
| `-pad_left` | Set left padding in terms of number of sites. The default value is `0`, and the allowed values are integers `[0, MAX_INT]` |
| `-pad_right` | Set right padding in terms of number of sites. The default value is `0`, and the allowed values are integers `[0, MAX_INT]` |
| `-skip_io` | Flag to ignore the IO ports when computing wirelength during placement. The default value is False, allowed values are boolean. |
| `-place_ios` | Flag to co-optimize movable IO pins with cells in the same placement solve. Pins move along the die perimeter, or in 2D inside their region when `set_io_pin_constraint -region up:` puts them on a `define_pin_shape_pattern` grid. The pin layers and spacing come from `set_placer_config`, which must set both the horizontal and the vertical layers. The pins are legalized with the pin placer at the end, so the separate `place_pins` step can be skipped. Not supported on a rectilinear die. Cannot be combined with `-incremental`, `-skip_io`, or `-skip_nesterov_place`. The default value is False, allowed values are boolean. |
| `-disable_revert_if_diverge` | Flag to make gpl store the placement state along iterations, if a divergence is detected, gpl reverts to the snapshot state. The default value is disabled. |
| `-disable_pin_density_adjust` | Flag to disable instance pin density area adjustment. The pin density area adjustment is enabled by default. |
| `-enable_routing_congestion` | Flag to run global routing after global placement, enabling the Routing Congestion Heatmap.|
| `-virtual_cts` | Flag to build a lightweight virtual clock tree during global placement. Clock tree is used to compute clock network latency per clock sink to model clock skew during timing-driven placement. Virtual CTS runs before each timing-driven iteration. |
| `-virtual_cts_max_skew_fraction` | Set max insertion delay as fraction of clock period. Valid range is [0, 1]; out-of-range values are clamped. Default is 0.10 (10%). |
| `-random_seed` | Set random seed for placement perturbation. Perturbation shifts standard cells by random offsets drawn from a 2D circular Gaussian distribution at the start of global placement to explore layout variations. Default is `1`. |
| `-custom_net_weights` | Multiply the wirelength weight of the given nets during Nesterov placement, as a Tcl list of net name and weight pairs, e.g. `{net1 2.0 net2 0.5}`. The weight stacks with the timing-driven and power-driven weights; nets not listed keep `1`. Allowed weights are positive floats. |
| `-perturb_dist` | Set the perturbation distance (radius) in nanometers. Under a 2D circular Gaussian distribution, 99.5% of the cell perturbations will fall within this radius. If not provided (or <= 0), it defaults to 0.5 microns or one standard cell height (row height), whichever is smaller. |

#### Initial-Placement Arguments

| Switch Name | Description |
| ----- | ----- |
| `-initial_place_max_iter` | Set maximum iterations in the initial place. The default value is `20`. Allowed values are integers `[0, MAX_INT]`. |
| `-initial_place_max_fanout` | Set net escape condition in initial place when $fanout \geq initial\_place\_max\_fanout$. The default value is 200. Allowed values are integers `[1, MAX_INT]`. |

#### Routability-Driven Arguments

| Switch Name | Description |
| ----- | ----- |
| `-routability_use_grt` | Use this tag to execute routability using FastRoute from grt for routing congestion, which is more precise but has a high runtime cost. By default, routability mode uses RUDY, which is faster. |
| `-routability_target_rc_metric` | Set target RC metric for routability mode. The algorithm will try to reach this RC value. The default value is `1.01`, and the allowed values are floats. |
| `-routability_max_density` | Set density threshold for routability mode. The default value is `0.99`, and the allowed values are floats `[0, 1]`. |
| `-routability_inflation_ratio_coef` | Set inflation ratio coefficient for routability mode. The default value is `2`, and the allowed values are floats. |
| `-routability_max_inflation_ratio` | Set inflation ratio threshold for routability mode to prevent overly aggressive adjustments. The default value is `3`, and the allowed values are floats. |
| `-routability_min_congestion_for_inflation` | Tiles with a congestion value below this value will not be inflated. The default value is `0.95`, and the allowed values are floats `[0, 1]`. |
| `-routability_max_inflation_total` | Ceiling on the artificial area routability may add, as a fraction of the initial movable area. The default value is `0.30`, and the allowed values are positive floats. |
| `-routability_inflation_overflow` | Overflow thresholds at which routability inflates cells. Inflation step i runs once the overflow falls to the i-th threshold. It comes in the form of a Tcl list in descending order. The default value is `{0.18 0.15 0.13 0.115 0.105}`, and the allowed values are floats `[0, 1]`. |
| `-routability_max_inflation_step` | Maximum area one routability inflation step may add, as a fraction of the initial movable area. The default value is `0.06`, and the allowed values are positive floats. |
| `-routability_rc_coefficients` | Set routability RC coefficients for calculating the averate routing congestion. They relate to the 0.5%, 1%, 2%, and 5% most congested tiles. It comes in the form of a Tcl List `{k1, k2, k3, k4}`. The default value for each coefficient is `{1.0, 1.0, 0.0, 0.0}` respectively, and the allowed values are floats. |

#### Timing-Driven Arguments

| Switch Name | Description |
| ----- | ----- |
| `-timing_driven_net_reweight_overflow` | Set overflow threshold for timing-driven net reweighting. Allowed value is a Tcl list of integers where each number is `[0, 100]`. Default values are [64, 20] |
| `-timing_driven_net_weight_max` | Set the multiplier for the most timing-critical nets. The default value is `5`, and the allowed values are floats. |
| `-timing_driven_nets_percentage` | Set the reweighted percentage of nets in timing-driven mode. The default value is 10. Allowed values are floats `[0, 100]`. |
| `-keep_resize_below_overflow` | When the overflow is below the value, timing-driven iterations will retain (non-virtual) the resizer changes instead of reverting them (virtual). The default value is `1.0`, making all timing-driven iterations non-virtual. Allowed values are floats `[0, 1]`. |
| `-timing_driven_repair_timing` | **Experimental.** Enable a conservative `repair_setup` pass during last timing-driven iteration. The intent is to apply minimal buffering and gate sizing so that the placement better correlates with global routing timing. Only the worst setup violators are targeted. Disruptive operations (pin swap, gate cloning, VT swap) are suppressed to avoid topology changes during placement. Not ready for production use. |
| `-timing_driven_repair_tns_end_percent` | **Experimental.** When `-timing_driven_repair_timing` is enabled, controls the percentage of violating endpoints targeted by the `repair_setup` call. The default value is `1.0` and the allowed values are floats `[0, 100]`. |

#### Power-Driven Arguments

| Switch Name | Description |
| ----- | ----- |
| `-power_driven_net_weight` | Set the extra net weight in power-driven mode for a net that toggles once per cycle of the fastest clock. A signal net gains this value times its toggles per cycle, capped at one toggle. A clock leaf net gains this value times the toggles per cycle of its clock, uncapped. The default value is `1`, and the allowed values are floats `>= 0`. |
| `-power_driven_clock_leaf_overflow` | Set overflow thresholds for predicting the clock leaf nets in power-driven mode. Allowed value is a Tcl list of integers where each number is `[0, 100]`. Default values are [64, 20]. An empty list disables the clock leaf nets. |

### Placement Configuration

The `set_placer_config` command keeps placement settings in the design's block
properties, so they persist when the design is written and read back. Each call
changes only the options it is given. The options below set the slots where
the IO pins are placed: `place_pins` uses them for any switch it is not given,
and `global_placement -place_ios` reads them to place and legalize the pins.
Regions and groups of pins are not part of these settings; define them with
`exclude_io_pin_region` and `set_io_pin_constraint`.

```tcl
set_placer_config
    [-io_pin_hor_layers h_layers]
    [-io_pin_ver_layers v_layers]
    [-io_pin_corner_avoidance distance]
    [-io_pin_min_distance min_dist]
    [-io_pin_min_distance_in_tracks]
    [-io_pin_layer_min_distance layer_min_dists]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-io_pin_hor_layers` | The layers to create the metal shapes of pins placed in horizontal tracks. It can be a single layer or a list of layer names. |
| `-io_pin_ver_layers` | The layers to create the metal shapes of pins placed in vertical tracks. It can be a single layer or a list of layer names. |
| `-io_pin_corner_avoidance` | The distance (in microns) from each corner within which pin placement should be avoided. The default value is `1` micron or 15 tracks, whichever is smaller. |
| `-io_pin_min_distance` | The minimum distance between pins on the die boundary. This distance can be in microns (default) or in number of tracks between each pin. The default value is the length of two routing tracks between each pin. |
| `-io_pin_min_distance_in_tracks` | Flag that allows setting the min distance in number of tracks instead of microns. It applies to the min distances given in the same call, and requires `-io_pin_min_distance` or `-io_pin_layer_min_distance`. |
| `-io_pin_layer_min_distance` | A list of layer and distance pairs, such as `{M3 2 M5 2}`, that sets the minimum distance between pins on those layers. It replaces the saved list. Layers not in the list use `-io_pin_min_distance`. `place_pins -layer_min_distance` replaces the whole list for its own run. |

### Reset Placement Configuration

The `reset_placer_config` command removes the given settings, or all of them
when no option is given.

```tcl
reset_placer_config
    [-io_pin_hor_layers]
    [-io_pin_ver_layers]
    [-io_pin_corner_avoidance]
    [-io_pin_min_distance]
    [-io_pin_layer_min_distance]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-io_pin_hor_layers` | Remove the horizontal pin layers. |
| `-io_pin_ver_layers` | Remove the vertical pin layers. |
| `-io_pin_corner_avoidance` | Remove the corner avoidance distance. |
| `-io_pin_min_distance` | Remove the minimum distance between pins, and whether it is in tracks. |
| `-io_pin_layer_min_distance` | Remove the per-layer minimum distances between pins, and whether they are in tracks. |

### Report Placement Configuration

The `report_placer_config` command reports the current settings. With a
per-layer minimum distance, it also says what the other layers use, and names
the layers that are not in the saved pin layers of their direction.

```tcl
report_placer_config
```

### Cluster Flops

This command does flop clustering based on parameters.

```tcl
cluster_flops
    [-tray_weight tray_weight]\
    [-timing_weight timing_weight]\
    [-max_split_size max_split_size]\
    [-num_paths num_paths]\
    [-clock_power_weight clock_power_weight]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-tray_weight` | Tray weight, default value is 32.0, type `float`. |
| `-timing_weight` | Timing weight, default value is 0.1, type `float`. |
| `-max_split_size` | Maximum split size, default value is 500 (-1 for no decomposition), type `int`.|
| `-num_paths` | KIV, default value is 0, type `int`. |
| `-clock_power_weight` | Credits clock-tree power saved by banking, promoting higher banking ratios. Models a per-sink clock-tree power equal to this weight times the single-bit flop power; an N-bit tray presents one clock sink instead of N. Default value is 0.0 (legacy cost model, no clock-tree credit), type `float` (must be non-negative). Any non-negative value is accepted, including fractional weights (e.g. 0.5, 1.5); sweep it continuously (typically around 1-3) to reach the desired banking on designs where reduced clock-tree routing is the goal. |


### Placement Clusters

This command defines instances that should be placed as a single cluster.  It is intended for use with small clusters of gates.

```tcl
placement_cluster
    instance_patterns
```

### Debug Mode

The `global_placement_debug` command initiates a debug mode, enabling real-time visualization of the algorithm's progress on the layout. Use the command prior to executing the `global_placement` command, for example on ORFS `flow/scripts/global_place.tcl` script.

```tcl
global_placement_debug
    [-pause pause]
    [-update update]
    [-inst inst]
    [-pin pin]
    [-start_iter start_iter]
    [-start_rudy start_rudy]
    [-rudy_stride rudy_stride]
    [-images_path images_path]
    [-draw_bins]
    [-initial]
    [-generate_images]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-pause` | Number of iterations between pauses during debugging. Allows for visualization of the current state. Allowed values are integers, default is `10`. |
| `-update` | Defines the frequency (in iterations) at which the tool refreshes its layout output to display the latest state during debugging. Allowed values are integers, default is `10`. |
| `-inst` | Targets a specific instance name for debugging focus. The default behavior focuses on no specific instance. |
| `-pin` | Targets a specific IO pin name for debugging focus under `-place_ios`. The default behavior focuses on no specific pin. |
| `-start_iter` | Start debug mode from this iteration. |
| `-start_rudy` | Start RUDY debug from this iteration. |
| `-rudy_stride` | Stride for RUDY debug iterations. Allowed values are integers, default is `1`. |
| `-images_path` | Path for saving generated images. |
| `-draw_bins` | Activates visualization of placement bins, showcasing their density (indicated by the shade of white) and the direction of forces acting on them (depicted in red). The default setting is disabled. |
| `-initial` | Pauses the debug process during the initial placement phase. The default setting is disabled. |
| `-generate_images` | Generates a GIF animation showing the placement progression and saves snapshot images at the end of routability and timing-driven iterations, including heatmaps. |

Example: `global_placement_debug -pause 100 -update 1 -initial -draw_bins -inst _614_`
This command configures the debugger to pause every 100 iterations, with layout updates occurring every iteration. It enables initial placement stage visualization, bin drawing, and specifically highlights instance 614.

Debug mode requires the GUI. With ORFS, one way to arrange for showing the GUI when running the global placement step is by using `make global_place_issue` and then editing the created run-me.sh file to include the `-gui` flag when calling openroad.

### Estimate Target Density

This command estimates the target density needed to reach a given overflow for the current placement, without running global placement or otherwise modifying the design.

The returned density is always between the design's uniform target density (the same value reported by `get_global_placement_uniform_density`) and `1.0`. A tighter (lower) `-overflow` value can only ask for a density closer to `1.0`, never lower than the uniform density.

```tcl
estimate_target_density
    [-bin_grid_count grid_count]\
    [-overflow overflow]\
    [-pad_left pad_left]\
    [-pad_right pad_right]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-bin_grid_count` | Set bin grid's counts. The internal heuristic defines the default value. Allowed values are integers `[64,128,256,512,...]`. |
| `-overflow` | Set target overflow used to estimate the density. The default value is `0.1`. Allowed values are floats `[0, 1]`. |
| `-pad_left` | Set left padding in terms of number of sites. The default value is `0`, and the allowed values are integers `[0, MAX_INT]` |
| `-pad_right` | Set right padding in terms of number of sites. The default value is `0`, and the allowed values are integers `[0, MAX_INT]` |

### Uniform Target Density

This command returns the lowest target density at which the movable instances fill the free area of the core: the movable area, with the cell padding, over the core area minus the fixed instances. The flow uses it as the lower bound of the placement density.

```tcl
get_global_placement_uniform_density
    [-pad_left pad_left]\
    [-pad_right pad_right]\
    [-macro_area_in_denominator]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-pad_left` | Set left padding in terms of number of sites. The default value is `0`, and the allowed values are integers `[0, MAX_INT]` |
| `-pad_right` | Set right padding in terms of number of sites. The default value is `0`, and the allowed values are integers `[0, MAX_INT]` |
| `-macro_area_in_denominator` | Put the macro area in the denominator, with the fixed instances, instead of in the movable area. For a call before macro placement. The default setting is disabled. |

## Regression tests

There are a set of regression tests in `./test`. For more information, refer to this [section](../../README.md#regression-tests).

Simply run the following command:

```shell
bazelisk test //openroad/gpl/...
```

## Limitations

## Using the Python interface to gpl

This API tries to stay close to the API defined in `C++` class `Replace`
that is located [here](include/gpl/Replace.h).

When initializing a design, a sequence of Python commands might look like
the following:

```python
from openroad import Design, Tech
tech = Tech()
tech.readLef(...)
design = Design(tech)
design.readDef(...)
gpl = design.getReplace()
```    

Here is an example of some options / configurations to the global placer.
(See [Replace.h](include/gpl/Replace.h) for a complete list)

```python
gpl.setInitialPlaceMaxIter(iter)
gpl.setSkipIoMode(skip_io)
gpl.setTimingDrivenMode(timing_driven)
gpl.setTimingNetWeightMax(weight)
```

There are some useful Python functions located in the file
[grt_aux.py](../grt/test/grt_aux.py) but these are not considered a part of the *final*
API and they may change.

## References

-   C.-K. Cheng, A. B. Kahng, I. Kang and L. Wang, "RePlAce: Advancing
    Solution Quality and Routability Validation in Global Placement", IEEE
    Transactions on Computer-Aided Design of Integrated Circuits and Systems,
    38(9) (2019), pp. 1717-1730. [(.pdf)](https://vlsicad.ucsd.edu/Publications/Journals/j126.pdf)
-   J. Lu, P. Chen, C.-C. Chang, L. Sha, D. J.-H. Huang, C.-C. Teng and
    C.-K. Cheng, "ePlace: Electrostatics based Placement using Fast Fourier
    Transform and Nesterov's Method", ACM TODAES 20(2) (2015), article 17. [(.pdf)](https://cseweb.ucsd.edu/~jlu/papers/eplace-todaes14/paper.pdf)
-   J. Lu, H. Zhuang, P. Chen, H. Chang, C.-C. Chang, Y.-C. Wong, L. Sha,
    D. J.-H. Huang, Y. Luo, C.-C. Teng and C.-K. Cheng, "ePlace-MS:
    Electrostatics based Placement for Mixed-Size Circuits", IEEE TCAD 34(5)
    (2015), pp. 685-698. [(.pdf)](https://cseweb.ucsd.edu/~jlu/papers/eplace-ms-tcad14/paper.pdf)
-   A. B. Kahng, J. Li and L. Wang,   
    "Improved Flop Tray-Based Design Implementation for Power Reduction",   
    IEEE/ACM ICCAD, 2016, pp. 20:1-20:8.    
-   A. B. Kahng, S. Kundu, S. Thumathy,    
    "Scalable Flip-Flop Clustering Using Divide and Conquer For Capacitated K-Means".   
    ACM GLSVLSI, 2024, pp. 177-184.[(.pdf)](https://vlsicad.ucsd.edu/Publications/Conferences/409/c409.pdf)      
-   The timing-driven mode has been implemented by
    Mingyu Woo (only available in [legacy repo in standalone
    branch](https://github.com/The-OpenROAD-Project/RePlAce/tree/standalone).)
-   The routability-driven mode has been implemented by Mingyu Woo.
-   Timing-driven mode re-implementation is ongoing with the current
    clean-code structure.
-   RUDY: Spindler, Peter, and Frank M. Johannes. "Fast and accurate routing 
    demand estimation for efficient routability-driven placement. In 2007 
    Design, Automation & Test in Europe Conference & Exhibition." (2007): 1-6.
    [(.pdf)](https://past.date-conference.com/proceedings-archive/2007/DATE07/PDFFILES/08.7_1.PDF)

 ## Authors

-   Authors/maintainer since Jan 2020: Mingyu Woo (Ph.D. Advisor:
    Andrew. B. Kahng)
-   Original open-sourcing of RePlAce: August 2018, by Ilgweon Kang
    (Ph.D. Advisor: Chung-Kuan Cheng), Lutong Wang (Ph.D. Advisor: Andrew
    B. Kahng), and Mingyu Woo (Ph.D. Advisor: Andrew B. Kahng).
-   Also thanks to Dr. Jingwei Lu for open-sourcing the previous
    ePlace-MS/ePlace project code.

## License

BSD 3-Clause License. See [LICENSE](../../LICENSE) file.
