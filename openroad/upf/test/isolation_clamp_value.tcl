# An isolation strategy with clamp value 1 whose only cell clamps to 0 is an
# error.
source "helpers.tcl"

read_liberty data/sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib
read_lef data/sky130hd/sky130_fd_sc_hd.tlef
read_lef data/sky130hd/sky130_fd_sc_hd_merged.lef
read_verilog data/isolation/nested.v
link_design nested_top

read_upf -file data/isolation/clamp_value.upf

set_domain_area PD_P -area {100 100 300 300}

catch {
  initialize_floorplan -die_area { 0 0 500 500 } \
    -core_area { 100 100 400 400 } \
    -site unithd
} message
puts $message
