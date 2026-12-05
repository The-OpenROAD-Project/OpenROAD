# Swap a master between a liberty cell and a LEF-only cell and back.
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_lef swap_master_nolib.lef
read_verilog swap_master_nolib.v
link_design top
create_clock -name clk -period 1 [get_ports clk]

set db [ord::get_db]
set inst [[ord::get_db_block] findInst b1]

report_checks -through b1/Z -format end
$inst swapMaster [$db findMaster BUF_X1_NOLIB]
report_checks -through b1/Z -format end
$inst swapMaster [$db findMaster BUF_X1]
report_checks -through b1/Z -format end
