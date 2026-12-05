source "helpers.tcl"

set input [open Nangate45/Nangate45_tech.lef]
set tech [read $input]
close $input

# Both VA and VB are below metal4. Only the wider cut belongs to VB.
foreach {layer property rule} {
  via3 LEF58_CUTCLASS {CUTCLASS VA WIDTH 0.07 ; CUTCLASS VB WIDTH 0.08 ;}
  metal4 LEF58_MINIMUMCUT {MINIMUMCUT CUTCLASS VA 1 CUTCLASS VB 2 WIDTH 0.1 ;}
} {
  set end "END $layer\n"
  set tech [string map [list $end "  PROPERTY $property \"$rule\" ;\n$end"] $tech]
}
set lef [make_result_file minimumcut_cutclass.lef]
set output [open $lef w]
puts -nonewline $output $tech
close $output

read_lef $lef
read_def minimumcut_cutclass.def
set layer [[ord::get_db_tech] findLayer metal4]
lassign [$layer getTechLayerMinCutRules] rule
if { ![$rule isPerCutClass] } {
  error "MINIMUMCUT CUTCLASS was read as a plain minimum-cut rule"
}
set drc [make_result_file minimumcut_cutclass.drc]
drt::check_drc -output_file $drc
if { [diff_files $drc minimumcut_cutclass.drcok] } {
  error "Unexpected minimum-cut violations"
}
puts "pass"
