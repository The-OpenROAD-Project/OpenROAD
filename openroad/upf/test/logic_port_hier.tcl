# A UPF logic port in a design with hierarchy.  The new design port and its
# net are in the top module, and the hierarchy rules of check_axioms hold.
source "helpers.tcl"

read_liberty data/sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib
read_lef data/sky130hd/sky130_fd_sc_hd.tlef
read_lef data/sky130hd/sky130_fd_sc_hd_merged.lef
read_verilog data/isolation/mpd_top.v
link_design mpd_top -hier

create_power_domain PD_TOP -elements {.}
create_logic_port nPWRUP

initialize_floorplan -die_area { 0 0 500 500 } \
  -core_area { 100 100 400 400 } \
  -site unithd
check_axioms

set port [[ord::get_db_block] findBTerm nPWRUP]
puts "port [$port getName]: net [[$port getNet] getName],\
  hierarchical net [[$port getModNet] getHierarchicalName]"
