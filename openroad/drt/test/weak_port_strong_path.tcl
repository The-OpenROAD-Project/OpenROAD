# The shapes of one LEF PORT are strongly connected, so a route may pass
# through them. Port 1 of u1/A is an L of metal3 and metal4. The guides reach
# it from block pin a at the metal3 end and from block pin b at the metal4
# end, with no guide between them, so the net connects only through port 1.
# Port 2 has access points but no guide.
source "helpers.tcl"

read_lef Nangate45/Nangate45_tech.lef
read_lef weak_port_strong_path.lef
read_def weak_port_strong_path.def
make_tracks
read_guides weak_port_strong_path.guide
set drc_file [make_result_file weak_port_strong_path.drc]
detailed_route -verbose 0 -output_drc $drc_file

set violations 0
set fh [open $drc_file]
foreach line [split [read $fh] "\n"] {
  if { [string match "violation type:*" $line] } {
    incr violations
  }
}
close $fh
puts "violations: $violations"
