# Clock Tree Synthesis

The clock tree synthesis module in OpenROAD (`cts`) is based on TritonCTS
2.0. It is available from the `clock_tree_synthesis` command. TritonCTS 2.0
performs on-the-fly characterization. Thus, there is no need to generate
characterization data. The on-the-fly characterization feature can be optionally
controlled by parameters specified by the `configure_cts_characterization`
command. Use `set_wire_rc` command to set the clock routing layer.

## Commands

```{note}
- Parameters in square brackets `[-param param]` are optional.
- Parameters without square brackets `-param2 param2` are required.
```

### Configure CTS Characterization

Configure key CTS characterization parameters, for example maximum slew and capacitance,
as well as the number of steps they will be divided for characterization.

```tcl
configure_cts_characterization 
    [-max_slew max_slew]
    [-max_cap max_cap]
    [-slew_steps slew_steps]
    [-cap_steps cap_steps]
```

#### Options

| Switch Name | Description | 
| ----- | ----- |
| `-max_slew` | Max slew value (in the current time unit) that the characterization will test. If this parameter is omitted, the code would use max slew value for specified buffer in `buf_list` from liberty file. |
| `-max_cap` | Max capacitance value (in the current capacitance unit) that the characterization will test. If this parameter is omitted, the code would use max cap value for specified buffer in `buf_list` from liberty file. |
| `-slew_steps` | Number of steps that `max_slew` will be divided into for characterization. The default value is `12`, and the allowed values are integers `[0, MAX_INT]`. |
| `-cap_steps` | Number of steps that `max_cap` will be divided into for characterization. The default value is `34`, and the allowed values are integers `[0, MAX_INT]`. |

### Clock Tree Synthesis

Perform clock tree synthesis.

```tcl
clock_tree_synthesis 
    [-wire_unit wire_unit]
    [-buf_list <list_of_buffers>]
    [-root_buf root_buf]
    [-clk_nets <list_of_clk_nets>]
    [-tree_buf <buf>]
    [-distance_between_buffers]
    [-branching_point_buffers_distance]
    [-clustering_exponent]
    [-clustering_unbalance_ratio]
    [-sink_clustering_size cluster_size]
    [-sink_clustering_max_diameter max_diameter]
    [-macro_clustering_size cluster_size]
    [-macro_clustering_max_diameter max_diameter]
    [-sink_clustering_enable]
    [-balance_levels]
    [-sink_clustering_levels levels]
    [-num_static_layers]
    [-sink_clustering_buffer]
    [-obstruction_aware]
    [-apply_ndr strategy]
    [-insertion_delay]
    [-dont_use_dummy_load]
    [-sink_buffer_max_cap_derate derate_value]
    [-delay_buffer_derate derate_value]
    [-library liberty_library_name]
    [-repair_clock_nets]
    [-no_insertion_delay]
    [-useful_skew]
    [-delay_balanced]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-buf_list` | Tcl list of master cells (buffers) that will be considered when making the wire segments (e.g. `{BUFXX, BUFYY}`). |
| `-root_buffer` | The master cell of the buffer that serves as root for the clock tree. If this parameter is omitted, the first master cell from `-buf_list` is taken. |
| `-wire_unit` | Minimum unit distance between buffers for a specific wire. If this parameter is omitted, the code gets the value from ten times the height of `-root_buffer`. |
| `-distance_between_buffers` | Distance (in microns) between buffers that `cts` should use when creating the tree. When using this parameter, the clock tree algorithm is simplified and only uses a fraction of the segments from the LUT. |
| `-branching_point_buffers_distance` | Distance (in microns) that a branch has to have in order for a buffer to be inserted on a branch end-point. This requires the `-distance_between_buffers` value to be set. |
| `-clustering_exponent` | Value that determines the power used on the difference between sink and means on the CKMeans clustering algorithm. The default value is `4`, and the allowed values are integers `[0, MAX_INT]`. |
| `-clustering_unbalance_ratio` | Value determines each cluster's maximum capacity during CKMeans. A value of `0.5` (i.e., 50%) means that each cluster will have exactly half of all sinks for a specific region (half for each branch). The default value is `0.6`, and the allowed values are floats `[0, 1.0]`. |
| `-sink_clustering_enable` | Enables pre-clustering of sinks to create one level of sub-tree before building H-tree. Each cluster is driven by buffer which becomes end point of H-tree structure. |
| `-sink_clustering_size` | Specifies the maximum number of sinks per cluster for the register tree. The allowed values are integers `[0, MAX_INT]`. If this is not specified, the size is not used as a hard limit; instead clusters are grown subject to a capacitance limit (the sink buffer input capacitance times an internal factor of 10), and the resulting maximum cluster size is selected automatically. The auto-selected value can be any positive integer and is data dependent (it is not restricted to a fixed set of values such as 10/20/30); it is bounded above by an internal cap (default 30, or the sink buffer max fanout when that is smaller). |
| `-sink_clustering_max_diameter` | Specifies maximum diameter (in microns) of sink cluster for the register tree. The allowed values are integers `[0, MAX_INT]`. If this is not specified, the diameter is not used as a hard limit; clusters are grown subject to the same capacitance limit and the resulting maximum cluster diameter is selected automatically. The auto-selected value is data dependent and is not restricted to a fixed set of values such as 50/100/200. |
| `-macro_clustering_size` | Specifies the maximum number of sinks per cluster for the macro tree. The default value is `4`, and the allowed values are integers `[0, MAX_INT]`. |
| `-macro_clustering_max_diameter` | Specifies maximum diameter (in microns) of sink cluster for the macro tree. The default value is `50`, and the allowed values are integers `[0, MAX_INT]`. |
| `-balance_levels` | Attempt to keep a similar number of levels in the clock tree across non-register cells (e.g., clock-gate or inverter). The default value is `False`, and the allowed values are bool. |
| `-clk_nets` | String containing the names of the clock roots. If this parameter is omitted, `cts` looks for the clock roots automatically. |
| `-num_static_layers` | Set the number of static layers. The default value is `0`, and the allowed values are integers `[0, MAX_INT]`. |
| `-sink_clustering_buffer` | Set the sink clustering buffer(s) to be used. |
| `-obstruction_aware` | Enables obstruction-aware buffering such that clock buffers are not placed on top of blockages or hard macros. This option may reduce legalizer displacement, leading to better latency, skew or timing QoR.  The default value is `False`, and the allowed values are bool. |
| `-apply_ndr` | Applies 2X spacing non-default rule to clock nets except leaf-level nets following some strategy. There are four strategy options: `none, root_only, half, full`. `root_only` takes the root trunk of the clock tree, `half` the first half of the tree levels (rounded up) and `full` every level. Levels are counted from the root of the whole clock tree toward its leaves and cross clock gaters, so the sub tree driven by a gater keeps the level of the tree that feeds it instead of counting as a root. If this is not specified, the default value is `half`. |
| `-dont_use_dummy_load` | Don't apply dummy buffer or inverter cells at clock tree leaves to balance loads. The default values is `False`. |
| `-sink_buffer_max_cap_derate` | Use this option to control automatic buffer selection. To favor strong(weak) drive strength buffers use a small(large) value.  The default value is `0.01`, meaning that buffers are selected by derating max cap limit by 0.01. The value of 1.0 means no derating of max cap limit.  |
| `-delay_buffer_derate` | This option balances latencies between macro cells and registers by inserting delay buffers.  The default value is `1.0`, meaning all needed delay buffers are inserted.  A value of 0.5 means only half of necessary delay buffers are inserted.  A value of 0.0 means no insertion of delay buffers. |
| `-library` | This option specifies the name of Liberty library from which clock buffers will be selected, such as the LVT or uLVT library.  It is assumed that the library has already been loaded using the read_liberty command.  If this option is not specified, clock buffers will be chosen from the currently loaded libraries, which may not include LVT or uLVT cells. |
| `-repair_clock_nets` | This option includes fixing long wires inside CTS prior to latency adjustment with delay buffers. This can lead to a more balanced clock tree.  The default is not to perform clock net repair. |
| `-no_insertion_delay` | Ignore sink insertion delay in clock tree construction and balancing. |
| `-useful_skew` | Adds a second latency-balancing pass that inserts delay buffers to realize the per-register useful skew targets computed by the resizer, instead of only equalizing clock latencies. The default is `False` (disabled). |
| `-delay_balanced` | Build each clock tree bottom up by modeled delay instead of as an H-tree, so that it stays balanced where the sinks are unevenly spread. See [Delay-balanced trees](#delay-balanced-trees). |

#### Delay-balanced trees

With `-delay_balanced`, every buffer and wire of a tree is timed with the timer's delay calculator on the wires that `estimate_parasitics -placement` estimates, and the clock arrival at the registers is balanced on those delays. The mode runs that estimate when it starts, so parasitics from another source are replaced. The trees are balanced best under the default delay calculator, `dmp_ceff_elmore`. A tree is built as follows:

- Sinks are grouped by nearness under buffers, level by level. Each buffer takes the cell from `-buf_list` and `-root_buf` that makes the registers below it as late as those below the other buffers of its level. A group whose sinks stay apart whatever cells they take is split, and the buffers of its parts stand together.
- A clock gate, or any other cell between the clock's root and its registers, is a sink with the delay behind it. The net behind it gets a tree of its own, unless its loads fit one group of sinks and the cell drives them within the slew limit as they are; that net is left untouched. Clock gates are not cloned, moved, or resized.
- The buffers that remain are joined two at a time. A joint stands where both sides are equally late, with repeaters where a wire is long or one side is early, on a line that keeps clear of macros and placement blockages.
- Buffers lead from the net's driver to the tree. In a flat design, where a cell drives the net, buffers also lead from the clock's port to that cell where the two are far apart or the port's slew allows only a short wire, and from the cell to output ports of the clock net, which the tree does not carry, where the cell cannot drive their wire as well.
- A tree is first built with groups above the sinks that widen level by level. Where that leaves groups narrower than a buffer reaches, it is built again with groups that wide, and the tree whose registers get the clock earlier is kept. Where both are about as early, or both within the latency asked for, the one whose registers are nearer one another is kept.

Each buffer stands at the free row site nearest the place the tree asks for, on whichever row that site lies: inside the core, a site clear of macros and placement blockages, and clear of the fixed cells at the ends of rows. Overlaps with other cells are left to detailed placement.

The mode takes its targets from the constraints:

| Constraint | Use |
| ----- | ----- |
| `set_clock_latency` on a clock | The arrival its registers aim at, from the clock's port. Delaying buffers are added between the root and the tree to reach it. Without it, or where the tree is later than it, the registers get the clock as early as the tree allows. |
| `set_clock_latency` on a register's clock pin, below its clock's | The register gets the clock earlier than the clock's other registers by the difference of the two latencies. A pin latency on a clock that has none is ignored with a warning. |
| `set_max_transition -clock_path` on the clocks, `set_max_transition` on the design, and the slew limits of the buffers' Liberty cells | The largest slew of a clock pin: the least of them, held in the scene where the buffers are slowest. |
| The current scene | The scene the delays are balanced in. |

`-sink_clustering_size` and `-sink_clustering_max_diameter` bound a group of sinks, and `-no_insertion_delay` leaves the insertion delay of macros out. Non-default rules are not applied: `-apply_ndr` is ignored with a warning, and so is `-useful_skew`. Sinks are always grouped and buffers always keep clear of blockages, whatever `-sink_clustering_enable` and `-obstruction_aware` say. Dummy loads, `-balance_levels`, `-sink_clustering_levels`, and `-delay_buffer_derate` do not apply. `-repair_clock_nets` works as in the default flow.

The tree is reported per net with its buffer count, the modeled latency of its registers, and the number of nets over the slew limit. `set_debug_level CTS "delay balance" 1` adds the levels and the joints.

[Delay-Balanced Clock Trees](./doc/delay_balanced.md) describes how a tree is built, with figures.

#### Instance Name Prefixes

`clock_tree_synthesis` uses the following prefixes for the instances that it inserts:

| Instance Prefix | Purpose |
| ----- | ----- |
| clkbuf_regs | Splitting registers from macros |
| clkload | Dummy loads to help balance the clock tree |
| delaybuf | Delay buffers to help balance the tree |
| clkbuf_leaf, clkbuf_N, clkbuf_joint, clkbuf_rep, clkbuf_feed, clkbuf_port, clkbuf_source | Delay-balanced trees: buffers over sinks, buffers of level N above them, joints of two branches, repeaters, buffers from the driver to the tree, to output ports of the clock net, and from the clock's port to the driver |

### Report CTS

This command is used to extract the following metrics after a successful `clock_tree_synthesis` run. 
- Number of Clock Roots
- Number of Buffers Inserted
- Number of Clock Subnets
- Number of Sinks.  

```tcl
report_cts 
    [-out_file file]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-out_file` | The file to save `cts` reports. If this parameter is omitted, the report is streamed to `stdout` and not saved. |

### Set CTS configuration

This command is used to set the configuration of CTS.

```tcl
set_cts_config
    [-apply_ndr strategy]
    [-buf_list <list_of_buffers>]
    [-branching_point_buffers_distance distance]
    [-clock_buffer_footprint string]
    [-clock_buffer_string string]
    [-clustering_exponent power]
    [-clustering_unbalance_ratio capacity]
    [-delay_buffer_derate derate_value]
    [-distance_between_buffers distance]
    [-library liberty_library_name]
    [-macro_clustering_max_diameter max_diameter]
    [-macro_clustering_size cluster_size]
    [-num_static_layers num_layers]
    [-root_buf root_buf]
    [-sink_buffer_max_cap_derate derate_value]
    [-sink_clustering_levels levels]
    [-sink_clustering_max_diameter max_diameter]
    [-sink_clustering_size cluster_size]
    [-skip_nets <list_of_clk_nets_to_skip>]
    [-tree_buf <buf>]
    [-wire_unit wire_unit]
```

#### Options

| Switch Name | Description |
| ----- | ----- |
| `-apply_ndr` | Applies 2X spacing non-default rule to clock nets except leaf-level nets following some strategy. There are four strategy options: `none, root_only, half, full`. `root_only` takes the root trunk of the clock tree, `half` the first half of the tree levels (rounded up) and `full` every level. Levels are counted from the root of the whole clock tree toward its leaves and cross clock gaters, so the sub tree driven by a gater keeps the level of the tree that feeds it instead of counting as a root. If this is not specified, the default value is `half`. |
| `-buf_list` | Tcl list of master cells (buffers) that will be considered when making the wire segments (e.g. `{BUFXX, BUFYY}`). |
| `-branching_point_buffers_distance` | Distance (in microns) that a branch has to have in order for a buffer to be inserted on a branch end-point. This requires the `-distance_between_buffers` value to be set. |
| `-clock_buffer_footprint` | sub-string that identifies clock buffers by liberty cell_footprint attribute. This option is mutually exclusive with -clock_buffer_string. |
| `-clock_buffer_string` | sub-string that identifies clock buffers by name.  The default is CLKBUF.  This option is mutally exclusive with -clock_buffer_footprint. |
| `-clustering_exponent` | Value that determines the power used on the difference between sink and means on the CKMeans clustering algorithm. The default value is `4`, and the allowed values are integers `[0, MAX_INT]`. |
| `-clustering_unbalance_ratio` | Value determines each cluster's maximum capacity during CKMeans. A value of `0.5` (i.e., 50%) means that each cluster will have exactly half of all sinks for a specific region (half for each branch). The default value is `0.6`, and the allowed values are floats `[0, 1.0]`. |
| `-delay_buffer_derate` | This option balances latencies between macro cells and registers by inserting delay buffers.  The default value is `1.0`, meaning all needed delay buffers are inserted.  A value of 0.5 means only half of necessary delay buffers are inserted.  A value of 0.0 means no insertion of delay buffers. |
| `-distance_between_buffers` | Distance (in microns) between buffers that `cts` should use when creating the tree. When using this parameter, the clock tree algorithm is simplified and only uses a fraction of the segments from the LUT. |
| `-library` | This option specifies the name of Liberty library from which clock buffers will be selected, such as the LVT or uLVT library.  It is assumed that the library has already been loaded using the read_liberty command.  If this option is not specified, clock buffers will be chosen from the currently loaded libraries, which may not include LVT or uLVT cells. |
| `-macro_clustering_max_diameter` | Specifies maximum diameter (in microns) of sink cluster for the macro tree. The default value is `50`, and the allowed values are integers `[0, MAX_INT]`. |
| `-macro_clustering_size` | Specifies the maximum number of sinks per cluster for the macro tree. The default value is `4`, and the allowed values are integers `[0, MAX_INT]`. |
| `-num_static_layers` | Set the number of static layers. The default value is `0`, and the allowed values are integers `[0, MAX_INT]`. |
| `-root_buffer` | The master cell of the buffer that serves as root for the clock tree. If this parameter is omitted, the first master cell from `-buf_list` is taken. |
| `-sink_buffer_max_cap_derate` | Use this option to control automatic buffer selection. To favor strong(weak) drive strength buffers use a small(large) value.  The default value is `0.01`, meaning that buffers are selected by derating max cap limit by 0.01. The value of 1.0 means no derating of max cap limit.  |
| `-sink_clustering_levels` | ... |
| `-sink_clustering_max_diameter` | Specifies maximum diameter (in microns) of sink cluster for the register tree. The allowed values are integers `[0, MAX_INT]`. If this is not specified, the diameter is not used as a hard limit; clusters are grown subject to the same capacitance limit and the resulting maximum cluster diameter is selected automatically. The auto-selected value is data dependent and is not restricted to a fixed set of values such as 50/100/200. |
| `-sink_clustering_size` | Specifies the maximum number of sinks per cluster for the register tree. The allowed values are integers `[0, MAX_INT]`. If this is not specified, the size is not used as a hard limit; instead clusters are grown subject to a capacitance limit (the sink buffer input capacitance times an internal factor of 10), and the resulting maximum cluster size is selected automatically. The auto-selected value can be any positive integer and is data dependent (it is not restricted to a fixed set of values such as 10/20/30); it is bounded above by an internal cap (default 30, or the sink buffer max fanout when that is smaller). |
| `-sink_clustering_levels` | ... |
| `-skip_nets` | Tcl list containing the clock nets to be skipped (e.g. `{net1, net2}`). If the net is a root clock net, the whole clock is skipped, otherwise only the subnet specified is skipped. |
| `-wire_unit` | Minimum unit distance between buffers for a specific wire. If this parameter is omitted, the code gets the value from ten times the height of `-root_buffer`. |

### Report CTS configuration

This command is used to extract the configuration of CTS.

```tcl
report_cts_config
```

### Reset CTS configuration

This command is used to reset the configuration of CTS. The flags determine which configurations will be reset to their default values. Using it without a flag means resetting all configurations.

```tcl
reset_cts_config
    [-apply_ndr]
    [-buf_list]
    [-branching_point_buffers_distance]
    [-clock_buffer_footprint]
    [-clock_buffer_string]
    [-clustering_exponent]
    [-clustering_unbalance_ratio]
    [-delay_buffer_derate]
    [-distance_between_buffers]
    [-library]
    [-macro_clustering_max_diameter]
    [-macro_clustering_size]
    [-num_static_layers]
    [-root_buf]
    [-sink_buffer_max_cap_derate]
    [-sink_clustering_levels]
    [-sink_clustering_max_diameter]
    [-sink_clustering_size]
    [-skip_nets]
    [-tree_buf]
    [-wire_unit]
```

## Useful Developer Commands

If you are a developer, you might find these useful. More details can be found in the [source file](./src/TritonCTS.cpp) or the [swig file](./src/TritonCTS.i).

| Command Name | Description |
| ----- | ----- | 
| `clock_tree_synthesis_debug` | Option to plot the CTS to GUI. |

## Example scripts

```
clock_tree_synthesis -root_buf "BUF_X4" \
                     -buf_list "BUF_X4" \
                     -wire_unit 20
report_cts "file.txt"
```

## Regression tests

There are a set of regression tests in `./test`. For more information, refer to this [section](../../README.md#regression-tests).

Simply run the following command:

```shell
bazelisk test //openroad/cts/...
```

## Limitations

## References

1.   [LEMON](https://lemon.cs.elte.hu/trac/lemon) - **L**ibrary for
    **E**fficient **M**odeling and **O**ptimization in **N**etworks
1.  Kahng, A. B., Li, J., & Wang, L. (2016, November). Improved flop tray-based design implementation for power reduction. In 2016 IEEE/ACM International Conference on Computer-Aided Design (ICCAD) (pp. 1-8). IEEE. [(.pdf)](https://vlsicad.ucsd.edu/Publications/Conferences/344/c344.pdf)

## Authors

TritonCTS 2.0 is written by Mateus Fogaça, PhD student in the Graduate
Program on Microelectronics from the Federal University of Rio Grande do Sul
(UFRGS), Brazil. Mr. Fogaça's advisor is Prof. Ricardo Reis.

Many guidance provided by (alphabetic order):
-  Andrew B. Kahng
-  Jiajia Li
-  Kwangsoo Han
-  Tom Spyrou

## License

BSD 3-Clause License. See [LICENSE](../../LICENSE) file.

