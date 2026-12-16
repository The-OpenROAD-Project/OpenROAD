# The pin is above the top routing layer, and the tech has no via to stack
# from met3 up to it.
source "helpers.tcl"

# The sky130hs tech without its met3 to met4 vias
set in [open "sky130hs/sky130hs.tlef"]
set lef_file [make_result_file top_level_term_no_tech_via.tlef]
set out [open $lef_file w]
set in_via 0
while { [gets $in line] >= 0 } {
  if { [regexp {^VIA M3M4} $line] } {
    set in_via 1
  }
  if { !$in_via } {
    puts $out $line
  }
  if { [regexp {^END M3M4} $line] } {
    set in_via 0
  }
}
close $in
close $out

# The path of the generated LEF file differs from run to run
suppress_message ODB 227
read_lef $lef_file
read_lef "sky130hs/sky130hs_std_cell.lef"
read_def "top_level_term.def"
read_guides "top_level_term.guide"

set_routing_layers -signal met1-met3
catch { detailed_route -verbose 0 } err
puts $err
