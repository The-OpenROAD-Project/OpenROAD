# diff_spef compares the extracted parasitics with a SPEF file and writes
# diff_spef.out. Against the SPEF just written it finds no difference, a
# changed value is reported, and the extracted parasitics are left as they were.
source helpers.tcl
source Nangate45/Nangate45.vars

read_lef $tech_lef
read_lef $std_cell_lef
read_liberty $liberty_file
read_verilog net_name_consistency.v
link_design -hier top
read_def -floorplan_initialize net_name_consistency.def

define_process_corner -ext_model_index 0 X
set_extraction_rules_file $rcx_rules_file
extract_parasitics

set spef_file [make_result_file diff_spef.spef]
write_spef $spef_file

proc print_diff_out { } {
  if { ![file exists diff_spef.out] } {
    puts "diff_spef.out not written"
    return
  }
  set f [open diff_spef.out r]
  while { [gets $f line] >= 0 } {
    puts "diff_spef.out: $line"
  }
  close $f
  file delete diff_spef.out diff_spef.log
}

# diff_spef logs the path it reads: diff a copy in the working directory.
file copy -force $spef_file diff_spef_ref.spef

# The SPEF just written: every difference is 0.0.
diff_spef -file diff_spef_ref.spef
print_diff_out

# Diffing does not change the extracted parasitics.
set spef_after [make_result_file diff_spef_after.spef]
write_spef $spef_after
diff_files $spef_file $spef_after "^\\*(DATE|VERSION)"

# Double the ground caps of net b/net2 (*4): its netCap and netGndCap
# differences become -50.0.
set f [open $spef_file r]
set lines [split [read $f] "\n"]
close $f
set out {}
set in_net 0
set in_cap 0
foreach line $lines {
  if { [regexp {^\*D_NET \*4 (\S+)} $line -> total] } {
    set in_net 1
    set line "*D_NET *4 [expr { 2 * $total }]"
  }
  if { $in_net && $line eq "*CAP" } {
    set in_cap 1
  } elseif { $in_net && $line eq "*RES" } {
    set in_cap 0
  } elseif { $in_net && $line eq "*END" } {
    set in_net 0
  }
  if { $in_cap && [llength $line] == 3 } {
    set line "[lindex $line 0] [lindex $line 1] [expr { 2 * [lindex $line 2] }]"
  }
  lappend out $line
}
set changed_file diff_spef_changed.spef
set f [open $changed_file w]
puts -nonewline $f [join $out "\n"]
close $f

diff_spef -file $changed_file
print_diff_out
