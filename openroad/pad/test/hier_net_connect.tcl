# Bond pads and bumps join the hierarchical net of the net they connect to
source "helpers.tcl"

read_lef Nangate45/Nangate45.lef
read_lef Nangate45_io/dummy_pads.lef
read_liberty Nangate45/Nangate45_typ.lib
read_liberty Nangate45_io/dummy_pads.lib
read_verilog hier_net_connect.v
link_design top -hier
set block [ord::get_db_block]

proc report_nets { name term } {
  set mod_net [$term getModNet]
  set mod_name [expr { $mod_net eq "NULL" ? "none" : [$mod_net getName] }]
  puts "$name: flat [[$term getNet] getName] hier $mod_name"
}

initialize_floorplan -die_area "0 0 1000 1000" -core_area "200 200 800 800" \
  -site FreePDK45_38x28_10R_NP_162NW_34O
make_io_sites -horizontal_site IOSITE -vertical_site IOSITE \
  -corner_site IOSITE -offset 15

place_pad -row IO_SOUTH -location 300 u_in
place_pad -row IO_SOUTH -location 400 u_out
place_pad -row IO_SOUTH -location 500 u_np

# The net of u_np has no port, so one is made
place_bondpad -bond PAD u_*
foreach pad {u_in u_out u_np} {
  report_nets IO_BOND_$pad/PAD [$block findITerm IO_BOND_$pad/PAD]
}
set bterm [$block findBTerm no_port]
report_nets no_port $bterm

# A bump leaves the hierarchical net it was on
make_io_bump_array -bump DUMMY_BUMP -origin "300 400" -rows 1 -columns 1 \
  -pitch "100 100"
assign_io_bump -net p_in BUMP_0_0
report_nets BUMP_0_0/PAD [$block findITerm BUMP_0_0/PAD]
assign_io_bump -net p_out BUMP_0_0
report_nets BUMP_0_0/PAD [$block findITerm BUMP_0_0/PAD]

# Timing needs one wire edge for each driver and load pair
create_clock -name clk -period 1
set_input_delay 0 -clock clk [get_ports p_in]
set_output_delay 0 -clock clk [get_ports p_out]
report_worst_slack -max
