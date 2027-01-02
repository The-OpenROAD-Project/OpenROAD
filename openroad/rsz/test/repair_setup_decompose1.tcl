# Coverage for rsz SetupDecomposePolicy (-phases DECOMPOSE) on a critical
# complex-gate cone (AOI222_X4 -> NAND4_X4 -> OAI222_X4) in Nangate45.
source "helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog cpp/TestDecompose_0.v
link_design top

initialize_floorplan -die_area "0 0 100 100" -core_area "0 0 100 100" \
  -site FreePDK45_38x28_10R_NP_162NW_34O

set block [ord::get_db_block]
set x 1000
foreach inst [$block getInsts] {
  $inst setLocation $x 1000
  $inst setPlacementStatus PLACED
  incr x 1500
}

create_clock -name clk -period 2.00 [get_ports clk]
set_input_delay -clock clk 0.02 [get_ports {in_crit in1 in2 in3 in4 in5 in6 in7 in8 in9 in10}]

source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

# Clean design must remain untouched.
repair_timing -setup -phases DECOMPOSE
puts "clean_insts [llength [$block getInsts]]"

create_clock -name clk -period 0.20 [get_ports clk]
estimate_parasitics -placement

report_worst_slack -max -digits 3

# A victim that carries an OpenDB property is decomposed; an enclosing ECO
# undo restores it without the property, as for other instance-deleting moves.
set aoi_inst [$block findInst u_aoi]
odb::dbStringProperty_create $aoi_inst eco_tag keep_me
odb::dbDatabase_beginEco $block
repair_timing -setup -phases DECOMPOSE
puts "prop_u_aoi [$block findInst u_aoi]"
odb::dbDatabase_undoEco $block
set aoi_tag [odb::dbStringProperty_find [$block findInst u_aoi] eco_tag]
puts "prop_u_aoi_tag_after_undo [expr { $aoi_tag ne "NULL" }]"
estimate_parasitics -placement

# Enclosing caller OpenDB ECO rollback restores the decomposed victim.
odb::dbDatabase_beginEco $block
repair_timing -setup -phases DECOMPOSE
puts "in_eco_u_aoi [$block findInst u_aoi]"
odb::dbDatabase_undoEco $block
estimate_parasitics -placement
puts "undo_eco_u_aoi [[$block findInst u_aoi] getName]"
report_worst_slack -max -digits 3

# Decomposition skips parasitics read from SPEF, even when the SPEF annotates
# only an unrelated net: the DECOMPOSE phase and the LEGACY decompose move each
# warn once and keep u_aoi.
set spef_disjoint [make_result_file repair_setup_decompose1_disjoint.spef]
set fd [open $spef_disjoint w]
puts $fd {*SPEF "IEEE 1481-1998"
*DESIGN "top"
*DATE "2026"
*VENDOR "OpenROAD"
*PROGRAM "Test"
*VERSION "1.0"
*DESIGN_FLOW "NETLIST_TYPE_VERILOG"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER [ ]
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 KOHM
*L_UNIT 1 HENRY
*D_NET c0 1.5
*CONN
*I b_c0:Z O
*I b_c1:A I
*CAP
1 b_c0:Z 0.8
2 b_c1:A 0.7
*RES
1 b_c0:Z b_c1:A 0.01
*END}
close $fd

read_spef -name disjoint_extra $spef_disjoint
puts "spef_source [est::parasitics_source]"
repair_timing -setup -phases DECOMPOSE
repair_timing -setup -phases LEGACY -sequence decompose
puts "spef_u_aoi [[$block findInst u_aoi] getName]"
sta::delete_parasitics
estimate_parasitics -placement

repair_timing -setup -phases DECOMPOSE
estimate_parasitics -placement
report_worst_slack -max -digits 3

set_propagated_clock [get_clocks clk]
repair_timing -setup -phases DECOMPOSE
estimate_parasitics -placement
report_worst_slack -max -digits 3

set dup_fanin 0
set dg_entries {}
foreach inst [$block getInsts] {
  set name [$inst getName]
  if { [string match "*_dg*" $name] } {
    lappend dg_entries "$name [[$inst getMaster] getName]"
    set seen_nets {}
    foreach iterm [$inst getITerms] {
      if { [$iterm getIoType] eq "INPUT" } {
        set net [$iterm getNet]
        if { $net ne "NULL" } {
          set nname [$net getName]
          if { [lsearch -exact $seen_nets $nname] >= 0 } {
            incr dup_fanin
          }
          lappend seen_nets $nname
        }
      }
    }
  }
}
puts "dup_fanin $dup_fanin"
foreach entry [lsort $dg_entries] {
  puts $entry
}
