# Parallel-eval hold repair via unified -phases PARALLEL_EVAL (bufferless with
# -skip_buffering, shared-stem buffering, combined setup+hold, and LEGACY) on a
# pre-built shared-driver DEF.
source "helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_hold_shared_driver.def

create_clock -period 2.0 clk
set_min_delay 0.125 -to [get_pins rA/D]
set_min_delay 0.125 -to [get_pins rD/D]
set_min_delay 0.11 -to [get_pins rB/D]
set_max_delay 0.16 -to [get_pins rB/D]
set_max_delay 0.0 -to [get_pins rC/D]

source Nangate45/Nangate45.rc
set_wire_rc -layer metal3

# Upsize u1 to BUF_X4 so bufferless slowdown has a downsize move.
set block [ord::get_db_block]
set db [ord::get_db]
[$block findInst u1] swapMaster [$db findMaster BUF_X4]
estimate_parasitics -placement

catch { repair_timing -hold -phases WNS } err
puts "Caught invalid hold phase: $err"

set init_insts [llength [$block getInsts]]
set init_hold [sta::worst_slack -min]

repair_timing -hold -phases PARALLEL_EVAL -skip_buffering
set post_slow_insts [llength [$block getInsts]]
set post_slow_hold [sta::worst_slack -min]
set u1_master [[[$block findInst u1] getMaster] getName]
puts "SLOWDOWN u1=$u1_master inst_delta=[expr { $post_slow_insts - $init_insts }]"
if { $post_slow_insts != $init_insts } {
  error "Bufferless hold PE inserted buffers: $init_insts -> $post_slow_insts"
}
if { $post_slow_hold <= $init_hold } {
  error "Bufferless hold PE failed to improve hold: $init_hold -> $post_slow_hold"
}

repair_timing -hold -phases PARALLEL_EVAL
set post_buf_insts [llength [$block getInsts]]
set net_ra [[[$block findITerm rA/D] getNet] getName]
set net_rb [[[$block findITerm rB/D] getNet] getName]
set net_rd [[[$block findITerm rD/D] getNet] getName]
set net_u1 [[[$block findITerm u1/Z] getNet] getName]
puts "HOLD_PE inst_delta=[expr { $post_buf_insts - $init_insts }]"
if { $post_buf_insts != $init_insts + 1 } {
  error "Expected 1 shared hold buffer, got [expr { $post_buf_insts - $init_insts }]"
}
if { $net_ra ne $net_rd || $net_ra eq $net_u1 || $net_rb ne $net_u1 } {
  error "Expected rA/D and rD/D buffered together, rB/D unbuffered"
}
if { [get_property [get_pins rA/D] slack_min] < 0.0 } {
  error "rA/D hold violation remained"
}
if { [get_property [get_pins rD/D] slack_min] < 0.0 } {
  error "rD/D hold violation remained"
}
if { [get_property [get_pins rB/D] slack_max] <= 0.0 } {
  error "rB/D setup violated"
}

# Combined repair_timing -phases PARALLEL_EVAL runs setup PE then hold PE.
repair_timing -phases PARALLEL_EVAL
# -hold -phases LEGACY runs legacy hold repair; -effort and -max_passes warn
# on hold PARALLEL_EVAL.
repair_timing -hold -phases LEGACY
repair_timing -hold -phases PARALLEL_EVAL -effort low
repair_timing -hold -phases PARALLEL_EVAL -max_passes 2
puts "PASS hold_parallel_eval"
