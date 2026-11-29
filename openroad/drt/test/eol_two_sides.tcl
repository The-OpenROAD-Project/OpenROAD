source "helpers.tcl"

set tech_file [open Nangate45/Nangate45_tech.lef]
set tech_lef [read $tech_file]
close $tech_file

# TWOSIDES qualifies the length check. TWOEDGES qualifies the parallel edges.
set spacing "SPACING 0.21 ENDOFLINE 0.08 WITHIN 0.02"
set parallel "PARALLELEDGE 0.2 WITHIN 0.2 TWOEDGES"
foreach {layer length_rule} [list \
  metal1 "MINLENGTH 0.2 TWOSIDES" \
  metal2 "MAXLENGTH 0.2 $parallel" \
  metal3 "MINLENGTH 0.2 $parallel"] {
  set end "END $layer\n"
  set property "  PROPERTY LEF58_SPACING \"$spacing $length_rule ;\" ;\n"
  set tech_lef [string map [list $end "$property$end"] $tech_lef]
}

set lef_file [make_result_file eol_two_sides.lef]
set output [open $lef_file w]
puts -nonewline $output $tech_lef
close $output

read_lef $lef_file
read_def eol_two_sides.def

set drc_file [make_result_file eol_two_sides.drc]
drt::check_drc -output_file $drc_file
if { [diff_files $drc_file eol_two_sides.drcok] } {
  error "Unexpected end-of-line spacing violations"
}
puts "pass"
