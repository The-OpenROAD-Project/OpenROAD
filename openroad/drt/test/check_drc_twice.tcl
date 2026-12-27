# Two check_drc runs in one process must give the same report.
source "helpers.tcl"
read_lef Nangate45/Nangate45_tech.lef
read_lef Nangate45/Nangate45_stdcell.lef
read_def drc_test.def

foreach run {1 2} {
  set drc_file [make_result_file check_drc_twice_$run.drc]
  drt::check_drc -output_file $drc_file
  if { [diff_files $drc_file drc_test.drcok] } {
    error "check_drc run $run differs from drc_test.drcok"
  }
}
puts "pass"
