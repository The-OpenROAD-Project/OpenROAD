# repair_timing -hold warns (RSZ-3285) when input hold violations track the
# clock latency the constraints leave out, still repairs them, and stays
# silent when the inputs are constrained with set_max_delay or when the
# constraints model the latency.
source helpers.tcl
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def gcd_nangate45_placed.def
create_clock [get_ports clk] -name core_clock -period 2
source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement
clock_tree_synthesis -buf_list BUF_X1 -root_buf BUF_X1 -sink_clustering_enable
set_propagated_clock [all_clocks]
# Slow clock wires give the tree an insertion latency of about 0.16 ns.
set_wire_rc -clock -resistance 0.6 -capacitance 0.002
set inputs [delete_from_list [all_inputs] [get_ports clk]]

proc repair_hold_log { } {
  estimate_parasitics -placement
  utl::redirectStringBegin
  repair_timing -hold
  return [utl::redirectStringEnd]
}

set_max_delay -ignore_clock_latency 0.5 -from $inputs -to [all_registers]
if { [string match "*RSZ-3285*" [repair_hold_log]] } {
  error "RSZ-3285 reported for inputs constrained by set_max_delay"
}

unset_path_exceptions -from $inputs -to [all_registers]
set_input_delay -clock core_clock 0 $inputs
if { ![string match "*RSZ-3285*" [repair_hold_log]] } {
  error "RSZ-3285 not reported for input hold violations that track latency"
}
if { [rsz::hold_buffer_count] == 0 } {
  error "hold repair did not continue after RSZ-3285"
}

# A virtual clock that models more latency than the tree has, with a negative
# minimum input delay: real hold violations, but no latency left out.
unset_input_delay -clock core_clock $inputs
create_clock -name virtual_clock -period 2
set_clock_latency 0.3 [get_clocks virtual_clock]
set_input_delay -clock virtual_clock 0 $inputs
set_input_delay -clock virtual_clock -min -0.35 $inputs
set log [repair_hold_log]
if { ![string match "*RSZ-0046*" $log] } {
  error "the virtual clock constraints made no hold violations to check"
}
if { [string match "*RSZ-3285*" $log] } {
  error "RSZ-3285 reported for latency the constraints model"
}

puts "pass"
