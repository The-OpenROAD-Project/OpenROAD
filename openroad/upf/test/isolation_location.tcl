# Where the isolation cells of a domain go, by the location of its strategy:
# PD_D1 parent, PD_D2 self, and PD_D3 and PD_D4 fanout.  An output cell of
# PD_D3 that goes into PD_D4 does not take the place of the input cell of
# PD_D4.
source "helpers.tcl"

read_liberty data/sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib
read_lef data/sky130hd/sky130_fd_sc_hd.tlef
read_lef data/sky130hd/sky130_fd_sc_hd_merged.lef
read_verilog data/isolation/mpd_top.v
link_design mpd_top

read_upf -file data/isolation/mpd_top_location.upf

set_domain_area PD_D1 -area {27 27 60 60}
set_domain_area PD_D2 -area {100 100 180 180}
set_domain_area PD_D3 -area {200 200 300 300}
set_domain_area PD_D4 -area {300 300 400 400}

initialize_floorplan -die_area { 0 0 500 500 } \
  -core_area { 100 100 400 400 } \
  -site unithd

check_axioms

set lines {}
foreach inst [[ord::get_db_block] getInsts] {
  set name [$inst getName]
  if { [string match "*_isolation" $name] } {
    set group [$inst getGroup]
    set group_name [expr { $group == "NULL" ? "none" : [$group getName] }]
    lappend lines "$name in group $group_name"
  }
}
puts [join [lsort $lines] "\n"]

set v_file [make_result_file isolation_location.v]
write_verilog -include_pwr_gnd $v_file
diff_files $v_file isolation_location.vok
