# Regression test for #12639: each instance gets its own synthesized internal
# pin and timing path.
source "helpers.tcl"

read_lef liberty_internal_pin.lef
read_liberty liberty_internal_pin.lib
read_verilog liberty_internal_pin_multi.v
link_design top

check "u internal pin exists" {llength [get_pins u/I]} 1
check "v internal pin exists" {llength [get_pins v/I]} 1
check "u output arrival" \
  {format "%.2f" [get_property [get_pins u/Z] arrival_max]} "0.30"
check "v output arrival" \
  {format "%.2f" [get_property [get_pins v/Z] arrival_max]} "0.30"

set paths_u [find_timing_paths -from [get_ports in] -to [get_ports out0] \
  -unconstrained -path_delay max]
check "u path count" {llength $paths_u} 1
set paths_v [find_timing_paths -from [get_ports in] -to [get_ports out1] \
  -unconstrained -path_delay max]
check "v path count" {llength $paths_v} 1

exit_summary
