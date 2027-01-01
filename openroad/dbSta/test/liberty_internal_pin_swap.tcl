# Regression test for #12639: swapping a cell with synthesized internal pins
# must remove/rebuild the internal pin vertices and timing edges cleanly.
source "helpers.tcl"

read_lef liberty_internal_pin.lef
read_liberty liberty_internal_pin.lib
read_verilog liberty_internal_pin.v
link_design top

set db [ord::get_db]
set block [ord::get_db_block]
set inst [$block findInst u]

proc check_blk_path { } {
  check "internal pin exists" {llength [get_pins u/I]} 1
  set paths [find_timing_paths -from [get_ports in] -to [get_ports out] \
    -unconstrained -path_delay max]
  check "path count" {llength $paths} 1
  check "arrival at output pin" \
    {format "%.2f" [get_property [get_pins u/Z] arrival_max]} "0.30"
}

check_blk_path
$inst swapMaster [$db findMaster PLAIN]
check "internal pin removed after swap" {llength [get_pins u/I]} 0
set paths [find_timing_paths -from [get_ports in] -to [get_ports out] \
  -unconstrained -path_delay max]
check "plain path count" {llength $paths} 1
check "plain arrival at output pin" \
  {format "%.2f" [get_property [get_pins u/Z] arrival_max]} "0.40"

$inst swapMaster [$db findMaster BLK]
check_blk_path

exit_summary
