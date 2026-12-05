# Swap a master between a liberty cell and a LEF-only cell and back.
# Parasitics on other nets must survive the swaps.
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_lef swap_master_nolib.lef
read_verilog swap_master_nolib.v
link_design top
create_clock -name clk -period 1 [get_ports clk]
set_output_delay 0 -clock clk [get_ports out]
sta::set_pi_model r2/Q 50 1.0 50

proc report_swap { } {
  report_checks -through b1/Z -format end
  report_checks -to out -format end
}

set db [ord::get_db]
set inst [[ord::get_db_block] findInst b1]

report_swap
$inst swapMaster [$db findMaster BUF_X1_NOLIB]
report_swap
$inst swapMaster [$db findMaster BUF_X1]
report_swap
