# The first pass takes over ha/S but leaves ha/CO in use, so ha/S ends up
# driving no net. The max delay to it keeps its slack negative, so the second
# pass sees it among the failing outputs.
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog acd_resynth_dangling_head.v
link_design top

create_clock -period 0.05 [get_ports clk]
set_max_delay 0.01 -to [get_pins ha/S]

puts "=== pass 1 ==="
syn::acd_resynth -apply
report_worst_slack
set ha [[ord::get_db_block] findInst ha]
puts "ha/S net: [[$ha findITerm S] getNet], ha/CO net: [[[$ha findITerm CO] getNet] getName]"

puts "=== pass 2 ==="
syn::acd_resynth -apply
report_worst_slack
