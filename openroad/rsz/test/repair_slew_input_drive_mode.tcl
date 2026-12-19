# repair_design estimates an input port's drive from the repaired scene's
# mode. Only mode "test" sets a weak driving cell on port a, which makes the
# long wire to load/A violate the slew limit there; command mode "func"
# leaves the port ideal and does not violate.
source "helpers.tcl"
set lib sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib
read_lef sky130hd/sky130hd.tlef
read_lef sky130hd/sky130_fd_sc_hd_merged.lef
read_liberty $lib
set_mode func
set_mode test
define_scene func -mode func -liberty $lib
define_scene test -mode test -liberty $lib
read_def repair_slew_input_drive_mode.def

set_mode test
set_driving_cell -lib_cell sky130_fd_sc_hd__buf_1 [get_ports a]
set_max_transition 0.3 [current_design]
set_mode func
set_max_transition 0.3 [current_design]
set_scene func

set_wire_rc -layer met2
estimate_parasitics -placement

check "the test mode violates before repair" {
  expr { [sta::max_slew_violation_count] > 0 }
} 1
repair_design
check "repair_design fixes the test mode slew violation" {
  sta::max_slew_violation_count
} 0
exit_summary
