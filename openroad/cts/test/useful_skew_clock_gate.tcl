# Verify clock_tree_synthesis -useful_skew realizes the resizer's per-register
# skew targets on a clock tree without macros, where a clock gate is a sink of
# the root register tree.
#
# useful_skew_clock_gate.def holds 8 register pipelines
# r1_* -> (16 buffers u_*) -> r2_* -> r3_*, where the r1->r2 stage is
# setup-critical and the r2->r3 stage is loose. There is no macro, and r2_*
# are clocked through the clock gate icg (net gclk), whose enable comes from
# register ren. With -sink_clustering_enable, the gate fits in one sink
# cluster and becomes a sink of the root register tree, so CTS builds a single
# root tree with no child trees. The useful-skew pass must still insert delay
# buffers on it.
#
# The test prints the delay buffer count and WNS/TNS with the ideal clock and
# with the useful-skew clock tree. The clock gate delay alone already shifts
# r2's clock a little, so the slack values, not just their sign of change,
# show whether the useful-skew targets were realized.
source "helpers.tcl"
source Nangate45/Nangate45.vars

read_liberty $liberty_file
read_lef Nangate45/Nangate45.lef
read_def useful_skew_clock_gate.def

source Nangate45/Nangate45.rc
create_clock -name clk -period 0.30 clk
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk
estimate_parasitics -placement

# Baseline timing with the ideal clock (before the useful-skew tree).
set wns_base [sta::worst_slack -max]
set tns_base [sta::total_negative_slack -max]

set_cts_config -root_buf CLKBUF_X3 \
  -buf_list CLKBUF_X3 \
  -sink_clustering_size 8 \
  -sink_clustering_max_diameter 60

clock_tree_synthesis -sink_clustering_enable -useful_skew

# Timing with the realized useful-skew clock tree.
set_propagated_clock [all_clocks]
estimate_parasitics -placement
set wns_skew [sta::worst_slack -max]
set tns_skew [sta::total_negative_slack -max]

# Delay buffers inserted by latency balancing (the delaybuf prefix).
set num_delay_buffers [llength [get_cells -quiet delaybuf_*]]
puts "Delay buffers: $num_delay_buffers"

# Setup slack before and after realizing the useful-skew targets.
puts [format "Ideal clock: WNS %.3f TNS %.3f" $wns_base $tns_base]
puts [format "Useful skew clock: WNS %.3f TNS %.3f" $wns_skew $tns_skew]

# The delay for the gated registers is inserted in front of the clock gate,
# which also delays the gate's clock pin and tightens the hold check on its
# enable. Record the worst hold endpoint so the golden shows this side effect.
report_checks -path_delay min -format end -digits 3
