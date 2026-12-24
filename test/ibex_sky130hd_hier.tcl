# ibex sky130hd, keeping the module hierarchy of the netlist
source "helpers.tcl"
source "flow_helpers.tcl"
source "sky130hd/sky130hd.vars"

set design "ibex_hier"
set top_module "ibex_core"
set synth_verilog "ibex_sky130hd_hier.v"
set sdc_file "ibex_sky130hd.sdc"
set die_area {0 0 800 800}
set core_area {10 10 790 790}

set slew_margin 30
set cap_margin 25

set global_place_density 0.5

set hierarchical 1
# The most rule warnings allowed after each stage that violates the rules.
# clock_tree_synthesis gives one net a name that none of its hierarchical
# nets has.  Each limit is the number seen plus 20%, as for the other counts
# in the metrics limits.
set hier_check_expected_fail {
  cts 7
  repair_timing 7
  detailed_place 7
  global_route 7
  repair_antennas 7
  detailed_route 7
  fill 7
}

include -echo "flow.tcl"
