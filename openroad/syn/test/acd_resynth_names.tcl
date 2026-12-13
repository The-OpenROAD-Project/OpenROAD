# A netlist resynthesized in an earlier session already holds remap names
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog gcd.v
link_design gcd

create_clock -period 0.52 [get_ports clk]

set block [ord::get_db_block]
[$block findInst _415_] rename remap0
[$block findNet _000_] rename remap_net1

syn::acd_resynth -apply -effort 1e13
report_worst_slack
report_tns
