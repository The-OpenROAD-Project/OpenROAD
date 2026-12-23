# fully_rebuffer honors a clock -data_path slew limit on the buffers it inserts.
#
# A DFF Q drives 16 INV_X1 loads spread far from the driver, so fully_rebuffer
# builds a buffer tree on the net.  With a 30 ps clock data-path limit (tighter
# than the Nangate45 library default), the inserted buffers and intermediate
# nodes must meet it.  Before the fix Rebuffer checked inserted-buffer load slew
# against only the library limit, so rebuffering left slew violations on the
# tree; now the buffering load-slew checks are clamped by the clock limit, so
# no violation remains.
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef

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
set dnet [odb::dbNet_create $block dnet]
make_inst DFF_X1 ff [list CK $clk Q $dnet] 0 0
# Loads spread far from the driver: a long, high-fanout net that needs a tree.
for { set i 0 } { $i < 16 } { incr i } {
  make_inst INV_X1 l$i [list A $dnet] [expr { 180 + $i * 2 }] [expr { $i * 3 }]
}
ord::design_created

create_clock -period 0.6 -name clk [get_ports clk]
source Nangate45/Nangate45.rc
set_wire_rc -layer metal2
estimate_parasitics -placement

# The clock data-path limit (30 ps) is tighter than the library default.
set_max_transition 0.030 -data_path [get_clocks clk]

set area_before [rsz::design_area]
rsz::fully_rebuffer NULL
estimate_parasitics -placement

check "fully_rebuffer inserted a buffer tree" \
  { expr { [rsz::design_area] > $area_before } } 1
check "rebuffering honors the clock data-path slew limit" \
  { sta::max_slew_violation_count } 0

exit_summary
