# Swap a master between a liberty cell and a LEF-only cell and back.
# Parasitics on other nets must survive the swaps, and levels must stay
# consistent.
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_lef swap_master_nolib.lef
read_verilog swap_master_nolib.v
link_design top
create_clock -name clk -period 1 [get_ports clk]
set_output_delay 0 -clock clk [get_ports out]
sta::set_pi_model r2/Q 50 1.0 50

proc pin_level { pin_name } {
  return [[lindex [[get_pins $pin_name] vertices] 0] level]
}

proc report_swap { buf load } {
  report_checks -through $buf/Z -format end
  report_checks -to out -format end
  set a [pin_level $buf/A]
  set z [pin_level $buf/Z]
  set d [pin_level $load]
  puts "levels ordered: [expr { $a < $z && $z < $d }]"
}

set db [ord::get_db]
set block [ord::get_db_block]
set inst [$block findInst b1]

report_swap b1 r2/D
$inst swapMaster [$db findMaster BUF_X1_NOLIB]
report_checks -through b1/Z -format end
report_checks -to out -format end
$inst swapMaster [$db findMaster BUF_X1]
report_swap b1 r2/D

# A LEF-only instance made after the graph is built has no vertices.
set b2 [odb::dbInst_create $block [$db findMaster BUF_X1_NOLIB] b2]
set n3 [odb::dbNet_create $block n3]
[[$block findInst r2] findITerm D] connect $n3
[$b2 findITerm A] connect [$block findNet n2]
[$b2 findITerm Z] connect $n3
report_checks -through b1/Z -format end
$b2 swapMaster [$db findMaster BUF_X1]
report_swap b2 r2/D

# b3 is LEF-only when the graph is first levelized.
report_checks -through b3/Z -format end
[$block findInst b3] swapMaster [$db findMaster BUF_X1]
report_swap b3 r4/D
