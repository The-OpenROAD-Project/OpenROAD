# PARALLEL_EVAL leaves a capture register alone when one of its outputs is a
# clock in another mode: the swap applies in every mode, so it would move
# that mode's generated clock.  cap's only failing path ends at its D pin in
# mode func; in mode div, cap/QN sources a generated clock.  Once that
# generated clock is gone, cap is swapped.
source "helpers.tcl"

read_liberty asap7/asap7sc7p5t_INVBUF_RVT_FF_nldm_220122.lib.gz
read_liberty asap7/asap7sc7p5t_INVBUF_LVT_FF_nldm_220122.lib.gz
read_liberty asap7/asap7sc7p5t_INVBUF_SLVT_FF_nldm_220122.lib.gz
read_liberty asap7/asap7sc7p5t_SEQ_RVT_FF_nldm_220123.lib
read_liberty asap7/asap7sc7p5t_SEQ_LVT_FF_nldm_220123.lib
read_liberty asap7/asap7sc7p5t_SEQ_SLVT_FF_nldm_220123.lib
read_lef asap7/asap7_tech_1x_201209.lef
read_lef asap7/asap7sc7p5t_28_R_1x_220121a.lef
read_lef asap7/asap7sc7p5t_28_L_1x_220121a.lef
read_lef asap7/asap7sc7p5t_28_SL_1x_220121a.lef
read_def repair_setup_crit_vt_capture.def

set libs {}
foreach lib [get_libs *] {
  lappend libs [get_full_name $lib]
}
set_mode func
create_clock -name clk -period 100 [get_ports clk]
set_input_delay 95 -clock clk [get_ports d_in]
set_input_transition 20 [get_ports d_in]
define_scene scene_func -mode func -liberty $libs
set_mode div
create_clock -name clk -period 100 [get_ports clk]
create_generated_clock -name div_clk -source [get_ports clk] -divide_by 2 \
  [get_pins cap/QN]
define_scene scene_div -mode div -liberty $libs
set_mode func

source asap7/setRC.tcl
estimate_parasitics -placement

proc master { inst_name } {
  return [[[[ord::get_db_block] findInst $inst_name] getMaster] getName]
}

puts "cap before PARALLEL_EVAL: [master cap]"
puts "cap/D setup slack: [format %.3f [get_property [get_pins cap/D] slack_max]]"
repair_timing -setup -phases PARALLEL_EVAL
puts "cap after PARALLEL_EVAL: [master cap]"

set_mode div
delete_generated_clock [get_clocks div_clk]
# Deleting a clock leaves the clock pins of the mode cached; changing the
# propagation of its clocks finds them again.
set_propagated_clock [all_clocks]
unset_propagated_clock [all_clocks]
set_mode func
repair_timing -setup -phases PARALLEL_EVAL
puts "cap without div_clk: [master cap]"
