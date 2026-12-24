# A spacing table influence rule on metal2. The rule is checked from the
# layer's pins, so metal2 stays with the existing FlexGC check while the cut
# layers and the other metal layers are checked through the index. The
# report must be the one official OpenROAD gives.
source "helpers.tcl"

set tech_file [open Nangate45/Nangate45_tech.lef]
set tech_lef [read $tech_file]
close $tech_file

set end "END metal2\n"
set rule "  SPACINGTABLE\n    INFLUENCE\n      WIDTH 0.07 WITHIN 0.15 SPACING 0.1 ;\n"
set tech_lef [string map [list $end "$rule$end"] $tech_lef]

set lef_file [make_result_file check_drc_influence.lef]
set output [open $lef_file w]
puts -nonewline $output $tech_lef
close $output

read_lef $lef_file
read_lef Nangate45/Nangate45_stdcell.lef
read_def drc_test.def

set drc_file [make_result_file check_drc_influence.drc]
drt::check_drc -output_file $drc_file
# The added rule must have produced markers.
if { ![diff_files $drc_file drc_test.drcok] } {
  error "The INFLUENCE rule produced no marker"
}
if { [diff_files $drc_file check_drc_influence.drcok] } {
  error "Unexpected check_drc report with INFLUENCE on metal2"
}
puts "pass"
