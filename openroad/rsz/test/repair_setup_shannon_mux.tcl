# Binding smoke test for -sequence shannon_mux / shannon and -skip_shannon_mux.
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_setup1.def
create_clock -period 0.3 clk
source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

proc run_cmd { cmd { expect_in_seq -1 } } {
  set failed [catch { tee -quiet -variable log $cmd } msg]
  if { $failed } {
    puts $log
    puts $msg
  }
  check "$cmd succeeds" { set failed } 0
  set has_unsupported [expr { [string first "RSZ-2028" $log] >= 0 }]
  check "$cmd has no RSZ-2028" { set has_unsupported } 0
  if { $expect_in_seq >= 0 } {
    set has_move [expr { [string first "ShannonMuxMove" $log] >= 0 }]
    check "$cmd ShannonMuxMove=$expect_in_seq" { set has_move } $expect_in_seq
  }
}

run_cmd {repair_timing -setup -phases LEGACY \
  -sequence shannon_mux -skip_shannon_mux -max_iterations 2} 0
run_cmd {repair_timing -setup -phases LEGACY -sequence shannon -max_iterations 2} 1
run_cmd {repair_timing -setup -phases PARALLEL_EVAL \
  -sequence shannon_mux -skip_shannon_mux -max_iterations 2}
run_cmd {repair_timing -setup -phases PARALLEL_EVAL \
  -sequence shannon_mux -max_iterations 2}

exit_summary
