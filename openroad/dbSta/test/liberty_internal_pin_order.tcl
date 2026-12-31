# Regression test for #12639: Liberty read before LEF must still synthesize
# the internal pin when the LEF master is created later.
source "helpers.tcl"

read_liberty liberty_internal_pin.lib
read_lef liberty_internal_pin.lef
read_verilog liberty_internal_pin.v
link_design top

check "internal pin exists" {llength [get_pins u/I]} 1
check "internal pin direction" \
  {get_property [get_pins u/I] direction} "internal"

set paths [find_timing_paths -from [get_ports in] -to [get_ports out] \
  -unconstrained -path_delay max]
check "path count" {llength $paths} 1
check "internal pin arrival" \
  {format "%.2f" [get_property [get_pins u/I] arrival_max]} "0.10"
check "output pin arrival" \
  {format "%.2f" [get_property [get_pins u/Z] arrival_max]} "0.30"

exit_summary
