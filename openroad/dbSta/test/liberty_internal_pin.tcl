# Regression test for #12639: a Liberty internal pin without a LEF MTERM must
# keep its timing paths instead of silently dropping them.
source "helpers.tcl"

read_lef liberty_internal_pin.lef
read_liberty liberty_internal_pin.lib
read_verilog liberty_internal_pin.v
link_design top

check "internal pin exists" {llength [get_pins u/I]} 1
check "internal pin direction" \
  {get_property [get_pins u/I] direction} "internal"

set paths [find_timing_paths -from [get_ports in] -to [get_ports out] \
  -unconstrained -path_delay max]
check "path count" {llength $paths} 1
if {[llength $paths] == 1} {
  set path [lindex $paths 0]
  check "startpoint" {get_full_name [get_property $path startpoint]} "in"
  check "endpoint" {get_full_name [get_property $path endpoint]} "out"
}

check "arrival at internal pin" \
  {format "%.2f" [get_property [get_pins u/I] arrival_max]} "0.10"
check "arrival at output pin" \
  {format "%.2f" [get_property [get_pins u/Z] arrival_max]} "0.30"

exit_summary
