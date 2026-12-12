source "helpers.tcl"

# Splice a real LEF58_ENCLOSURETABLE property onto via1, same way
# eol_two_sides.tcl splices LEF58_SPACING: through the real LEF parser,
# not a hand-built odb/frTech object, so this exercises the full chain
# from LEF text to a DRT DRC violation.
set tech_file [open Nangate45/Nangate45_tech.lef]
set tech_lef [read $tech_file]
close $tech_file

set end "END via1\n"
# The grammar requires at least one WIDTH row even when, as here, only
# DEFAULT is meant to be exercised (both wires are far narrower than 0.5um).
set rule "ENCLOSURETABLE DEFAULT 0.03 0.03 0.03 0.03"
append rule " WIDTH 0.5 0.03 0.03 0.03 0.03 ;"
set property "  PROPERTY LEF58_ENCLOSURETABLE \"$rule\" ;\n"
set tech_lef [string map [list $end "$property$end"] $tech_lef]

set lef_file [make_result_file lef58_enclosuretable.lef]
set output [open $lef_file w]
puts -nonewline $output $tech_lef
close $output

read_lef $lef_file
read_def lef58_enclosuretable.def

set drc_file [make_result_file lef58_enclosuretable.drc]
drt::check_drc -output_file $drc_file
if { [diff_files $drc_file lef58_enclosuretable.drcok] } {
  error "Unexpected LEF58_ENCLOSURETABLE violations"
}
puts "pass"
