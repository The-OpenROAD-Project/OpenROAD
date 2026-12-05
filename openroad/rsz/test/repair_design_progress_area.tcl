# repair_design's progress table reports the area growth of the design.
# The final row must agree with the area of the design after the repair,
# here with both inserted buffers and a resized driver in it.
source "helpers.tcl"
source "hi_fanout.tcl"

set def_filename [make_result_file "repair_design_progress_area.def"]
write_hi_fanout_def1 $def_filename 35 \
  "drvr" "BUF_X1" "" "Z" \
  "load" "DFF_X1" "CK" "D" 5000 \
  "metal1" 1000

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def $def_filename
create_clock -period 10 clk1
set_max_fanout 10 [current_design]

source Nangate45/Nangate45.rc
set_wire_rc -layer metal1
estimate_parasitics -placement
set_load 100 net0

set area_before [rsz::design_area]
tee -quiet -variable log { repair_design }
puts $log
# rsz::design_area sums the area of every instance
set area_after [rsz::design_area]

set final_row [lsearch -inline -regexp [split $log "\n"] {^\s*final \|}]
set reported [string trim [lindex [split $final_row "|"] 1]]
set expected [format "%+.1f%%" \
  [expr { ($area_after - $area_before) / $area_before * 1e2 }]]

check "repair_design grows the design" \
  { expr { $area_after > $area_before } } 1
check "repair_design resizes and inserts buffers" \
  { regexp {final \|[^|]*\|\s*[1-9]\d* \|\s*[1-9]\d* \|} $final_row } 1
check "the final row reports the area growth" { set reported } $expected

exit_summary
