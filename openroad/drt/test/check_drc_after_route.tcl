# check_drc on a routed design. check_drc_after_route.def is ispd18_sample
# after one detailed routing iteration, written with write_def; that
# routing leaves no violation, so the report is empty.
source "helpers.tcl"

read_lef testcase/ispd18_sample/ispd18_sample.input.lef
read_def check_drc_after_route.def
read_guides testcase/ispd18_sample/ispd18_sample.input.guide
set_routing_layers -signal Metal1-Metal9

set drc_file [make_result_file check_drc_after_route.drc]
drt::check_drc -output_file $drc_file
if { [diff_files $drc_file check_drc_after_route.drcok] } {
  error "Unexpected check_drc report for the routed design"
}
puts "pass"
