# A power domain inside another.  A signal that leaves the inner domain for
# the top gets the isolation cell of each of the two domains, and a signal
# from the top to the inner domain likewise.
source "helpers.tcl"

read_liberty data/sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib
read_lef data/sky130hd/sky130_fd_sc_hd.tlef
read_lef data/sky130hd/sky130_fd_sc_hd_merged.lef
read_verilog data/isolation/nested.v
link_design nested_top

read_upf -file data/isolation/nested.upf

set_domain_area PD_P -area {100 100 300 300}
set_domain_area PD_C -area {150 150 250 250}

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

set v_file [make_result_file isolation_nested.v]
write_verilog -include_pwr_gnd $v_file
diff_files $v_file isolation_nested.vok
