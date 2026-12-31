# MINIMUMCUT WITHIN counts cuts strictly closer than cutDistance.
source "helpers.tcl"

set input [open Nangate45/Nangate45_tech.lef]
set tech [read $input]
close $input

# The two cuts of array and pair are 0.17 um apart, so WITHIN 0.4 counts them
# together.  single has only one cut on a wide wire and must still violate.
set mincut "  PROPERTY LEF58_MINIMUMCUT \"MINIMUMCUT 2 WIDTH 0.1 WITHIN 0.4 ;\" ;\n"
set tech [string map [list \
  "VERSION 5.6" "VERSION 5.8" \
  "END metal4\n" "${mincut}END metal4\n"] $tech]

set lef [make_result_file minimumcut_within.lef]
set output [open $lef w]
puts -nonewline $output $tech
close $output

read_lef $lef
read_def minimumcut_within.def

set drc_file [make_result_file minimumcut_within.drc]
drt::check_drc -output_file $drc_file

set fh [open $drc_file]
set counts [dict create array 0 pair 0 single 0]
set total 0
foreach line [split [read $fh] "\n"] {
  if { [string match "violation type: Minimum Cut" $line] } {
    incr total
  }
  if { ![string match "*srcs:*" $line] } {
    continue
  }
  foreach net {array pair single} {
    if { [string match "*net:$net*" $line] } {
      dict incr counts $net
    }
  }
}
close $fh

if { $total != 1 } {
  error "expected 1 Minimum Cut marker, got $total"
}
foreach net {array pair single} {
  set expected [expr { $net eq "single" ? 1 : 0 }]
  if { [dict get $counts $net] != $expected } {
    error "expected $expected markers on net $net, got [dict get $counts $net]"
  }
}
puts "pass"
