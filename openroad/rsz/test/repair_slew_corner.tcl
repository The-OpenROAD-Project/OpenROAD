# Slew pre-checks use the load's corner, independent of corner definition order.
# Columns: corners, tt limit, ss limit, corner whose limit must be rejected,
# corner whose violation must be repaired. When both corners violate, the
# repair targets the worse one and estimates with that corner's liberty
# models, whichever corner is linked first. An unachievable limit is
# rejected even when the other corner violates more.
source "helpers.tcl"
set test_name repair_slew_corner
set stream [open ${test_name}.lib r]
set macro_template [read $stream]
close $stream
set std_libs {tt sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib
              ss sky130hd/sky130_fd_sc_hd__ss_n40C_1v40.lib}

set cases {
  {tt}    0.04  1.5   {}  {}
  {ss}    0.04  1.5   {}  {}
  {tt ss} 0.04  1.5   {}  {}
  {ss tt} 0.04  1.5   {}  {}
  {tt}    0.03  1.5   {}  {}
  {tt ss} 0.03  1.5   {}  {}
  {ss tt} 0.03  1.5   {}  {}
  {tt ss} 0.001 1.5   tt  {}
  {tt ss} 0.04  0.001 ss  {}
  {ss tt} 0.24  0.26  {}  ss
  {tt ss} 0.2   0.5   {}  ss
  {ss tt} 0.2   0.5   {}  ss
  {tt ss} 0.2   0.3   {}  ss
  {ss tt} 0.2   0.3   {}  ss
  {tt ss} 0.001 0.5   tt  {}
  {ss tt} 0.001 0.5   tt  {}
}

if { ![info exists ::env(RSZ_SLEW_CORNER_CASE)] } {
  for { set index 0 } { $index < [llength $cases] / 5 } { incr index } {
    set ::env(RSZ_SLEW_CORNER_CASE) $index
    set failed [catch {
      exec [info nameofexecutable] -no_splash -no_init -exit \
        -threads [thread_count] [info script] 2>@1
    } output]
    puts $output
    check "corner case $index completes" { set failed } 0
  }
  unset ::env(RSZ_SLEW_CORNER_CASE)
  exit_summary
}

set offset [expr { 5 * $::env(RSZ_SLEW_CORNER_CASE) }]
lassign [lrange $cases $offset [expr { $offset + 4 }]] \
  corners tt_limit ss_limit error_corner repaired_corner

read_lef sky130hd/sky130hd.tlef
read_lef sky130hd/sky130_fd_sc_hd_merged.lef
read_lef ${test_name}.lef
foreach corner $corners {
  set std_lib [dict get $std_libs $corner]
  read_liberty $std_lib
  set limit [expr { $corner eq "tt" ? $tt_limit : $ss_limit }]
  set macro_file [make_result_file ${test_name}_${corner}.lib]
  set stream [open $macro_file w]
  puts $stream [string map [list macro_tt macro_$corner \
    {max_transition : 0.04} "max_transition : $limit"] $macro_template]
  close $stream
  read_liberty $macro_file
  define_scene $corner -liberty [list $std_lib $macro_file]
}
set_scene [lindex $corners 0]
read_def ${test_name}.def
set_wire_rc -layer met2
estimate_parasitics -placement

set slew_before [get_property [get_pins u_macro/A] slew_max]
set failed [catch { tee -quiet -variable log { repair_design } } message]
if { $error_corner eq "" } {
  if { $failed } { puts $log }
  check "$corners accepts the achievable limits" { set failed } 0
  if { "tt" in $corners } {
    check "$corners inserted a repair buffer" {
      expr { [llength [[ord::get_db_block] getInsts]] > 2 }
    } 1
  }
  if { $repaired_corner ne "" } {
    # The load slew annotation is per mode and shared by both corners, so
    # it must not exceed the limit of either corner.
    check "$corners repairs the $repaired_corner violation" {
      sta::max_slew_violation_count
    } 0
  }
} else {
  check "$corners rejects the impossible $error_corner limit" { set failed } 1
  check "failure is RSZ-0090" { set message } RSZ-0090
  check "error names the load and corner" {
    string match "*pin u_macro/A at corner $error_corner *" $log
  } 1
  check "error does not assume the limit came from SDC" {
    string match {*from SDC*} $log
  } 0
  # The forward pass annotated the load slew before the error; it must not
  # outlive repair_design.
  check "error leaves no load slew annotation" {
    get_property [get_pins u_macro/A] slew_max
  } $slew_before
}
exit_summary
