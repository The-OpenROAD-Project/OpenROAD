# check_drc on part of the design. The box crosses several check tiles; the
# report must be the one the existing FlexGC check gives for the same box.
source "helpers.tcl"
read_lef Nangate45/Nangate45_tech.lef
read_lef Nangate45/Nangate45_stdcell.lef
read_def drc_test.def

set drc_file [make_result_file check_drc_box.drc]
drt::check_drc -box {110000 50000 150000 110000} -output_file $drc_file
if { [diff_files $drc_file check_drc_box.drcok] } {
  error "Unexpected check_drc report for the box"
}
puts "pass"
