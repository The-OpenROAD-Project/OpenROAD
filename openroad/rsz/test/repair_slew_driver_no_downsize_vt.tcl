# repairDriverSlew never downsizes the driver, not even to a faster-VT
# equivalent of a smaller cell.
#
# drvr (BUFx4 RVT) violates a 17 ps clock -data_path limit driving eight INVx1
# loads.  With keep_sizing_vt and a 1.0 sizing area limit the only candidates
# are VT swaps of the footprint and of smaller footprints.  A smaller SLVT cell
# (BUFx3_SL) also meets the limit, and before the fix repairDriverSlew tie-broke
# to the smallest area and downsized the driver to BUFx3_SL -- which, on a
# multi-output driver, would leave its unchecked outputs under-driven.  The
# fuzzyLess area guard blocks every smaller-area candidate, so the repair keeps
# the x4 footprint (swapping only its VT to BUFx4_L).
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

set db [ord::get_db]
set tech [$db getTech]
set chip [odb::dbChip_create $db $tech]
set block [odb::dbBlock_create $chip top]
$block setDefUnits [$tech getDbUnitsPerMicron]

proc make_inst { master name conns x y } {
  global block db
  set inst [odb::dbInst_create $block [$db findMaster $master] $name]
  foreach { term net } $conns {
    [$inst findITerm $term] connect $net
  }
  $inst setLocation [ord::microns_to_dbu $x] [ord::microns_to_dbu $y]
  $inst setPlacementStatus PLACED
  return $inst
}

set clk [odb::dbNet_create $block clk]
set ckport [odb::dbBTerm_create $clk clk]
$ckport setIoType INPUT
set qn [odb::dbNet_create $block qn]
set dn [odb::dbNet_create $block dn]
make_inst DFFHQNx1_ASAP7_75t_R ff [list CLK $clk QN $qn] 0 0
make_inst BUFx4_ASAP7_75t_R drvr [list A $qn Y $dn] 2 0
for { set i 0 } { $i < 8 } { incr i } {
  make_inst INVx1_ASAP7_75t_R l$i [list A $dn] [expr { 5 + $i }] $i
}
ord::design_created

create_clock -period 500 -name clk [get_ports clk]
set_max_transition 17 -data_path [get_clocks clk]
source asap7/setRC.tcl
estimate_parasitics -placement

proc master { inst_name } {
  return [[[[ord::get_db_block] findInst $inst_name] getMaster] getName]
}

check "drvr starts as BUFx4 RVT" { master drvr } BUFx4_ASAP7_75t_R
check "drvr/Y violates the clock data-path limit before repair" \
  { expr { [get_property [get_pins drvr/Y] slew_max] > 17 } } 1

set_opt_config -keep_sizing_vt true -sizing_area_limit 1.0
repair_design

check "repairDriverSlew keeps the x4 footprint (no downsize)" \
  { string match BUFx4_* [master drvr] } 1
check "drvr/Y meets the clock data-path limit after the VT swap" \
  { expr { [get_property [get_pins drvr/Y] slew_max] <= 17 } } 1

exit_summary
