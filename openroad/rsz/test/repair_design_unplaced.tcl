# repair_design on an unplaced netlist buffers its high-fanout nets by gain
# and leaves the buffers unplaced.
source "helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog cpp/TestResizer_UnplacedFanout.v
link_design top -hier
create_clock -name clk -period 0.5 [get_ports clk]
set_max_fanout 10 [current_design]

tee -quiet -variable log { repair_design }
puts $log

set buffers [get_cells -hierarchical -filter "ref_name =~ BUF*"]
set unplaced 0
foreach buffer $buffers {
  if { ![[sta::sta_to_db_inst $buffer] isPlaced] } {
    incr unplaced
  }
}

check "repair_design says the netlist is unplaced" \
  { regexp {RSZ-0171} $log } 1
check "repair_design inserts buffers" { expr { [llength $buffers] > 0 } } 1
check "every buffer is unplaced" { expr { $unplaced == [llength $buffers] } } 1

exit_summary
