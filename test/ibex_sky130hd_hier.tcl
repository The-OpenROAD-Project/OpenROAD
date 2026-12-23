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
# repair_design inserts a buffer on a net that feeds through a module, and
# repair_tie_fanout splits a tie net, without updating the hierarchical nets.
# The few more warnings after repair_antennas are diodes on nets that those
# two commands left inconsistent.  Each limit is the number seen plus 20%,
# as for the other counts in the metrics limits.
set hier_check_expected_fail {
  repair_design 154
  cts 153
  repair_timing 153
  detailed_place 153
  global_route 153
  repair_antennas 156
  detailed_route 159
  fill 159
}

include -echo "flow.tcl"
