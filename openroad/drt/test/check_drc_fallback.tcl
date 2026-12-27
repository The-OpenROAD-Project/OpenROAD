# A rule outside the set the geometry index supports leaves the whole
# design to the existing FlexGC check (check_drc_influence covers one layer
# left to it). The report must be the one official OpenROAD gives.
source "helpers.tcl"

set tech_file [open Nangate45/Nangate45_tech.lef]
set tech_lef [read $tech_file]
close $tech_file

# SPACING RANGE is only checked by the existing FlexGC metal spacing check.
set end "END metal2\n"
set rule "  SPACING 0.09 RANGE 0.07 0.07 ;\n"
set tech_lef [string map [list $end "$rule$end"] $tech_lef]

set lef_file [make_result_file check_drc_fallback.lef]
set output [open $lef_file w]
puts -nonewline $output $tech_lef
close $output

read_lef $lef_file
read_lef Nangate45/Nangate45_stdcell.lef
read_def drc_test.def

set drc_file [make_result_file check_drc_fallback.drc]
drt::check_drc -output_file $drc_file
# The added rule must have produced markers.
if { ![diff_files $drc_file drc_test.drcok] } {
  error "The SPACING RANGE rule produced no marker"
}
if { [diff_files $drc_file check_drc_fallback.drcok] } {
  error "Unexpected check_drc report with SPACING RANGE on metal2"
}
puts "pass"
