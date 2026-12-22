# Verify FlexDR min-area patching and patch cleanup when a layer has only masked
# unconditional LEF58_AREA rules alongside an unmasked EXCEPTRECTANGLE rule.
# Three adjacent vertical nets transition metal2 -> metal3 -> metal4, so blind
# post-route patching without FlexDR min-area awareness shorts the middle net.
source "helpers.tcl"

read_lef Nangate45/Nangate45_tech.lef
read_lef Nangate45/Nangate45_stdcell.lef
read_def lef58_min_area.def

# Nangate45 metal3 has no legacy AREA. Add an unmasked EXCEPTRECTANGLE rule and
# two masked unconditional LEF58_AREA rules so the fallback selects 0.075 um^2.
set layer [[ord::get_db_tech] findLayer metal3]
set rule_exc [odb::dbTechLayerAreaRule_create $layer]
$rule_exc setArea 200000
$rule_exc setExceptRectangle true
set rule_m1 [odb::dbTechLayerAreaRule_create $layer]
$rule_m1 setArea 240000
$rule_m1 setMask 1
set rule_m2 [odb::dbTechLayerAreaRule_create $layer]
$rule_m2 setArea 300000
$rule_m2 setMask 2

make_tracks
global_route
set drc_file [make_result_file lef58_min_area.drc]
detailed_route -verbose 0 -clean_patches -droute_end_iter 0 -output_drc $drc_file

set violations 0
set fh [open $drc_file]
foreach line [split [read $fh] "\n"] {
  if { [string match "violation type:*" $line] } {
    incr violations
  }
}
close $fh

set m3_rects 0
foreach net_name {n1 n2 n3} {
  set decoder [odb::dbWireDecoder]
  $decoder begin [[[ord::get_db_block] findNet $net_name] getWire]
  set cur_layer ""
  while { [set op [$decoder next]] != $::odb::dbWireDecoder_END_DECODE } {
    if {
      $op == $::odb::dbWireDecoder_PATH
      || $op == $::odb::dbWireDecoder_SHORT
      || $op == $::odb::dbWireDecoder_VWIRE
    } {
      set cur_layer [[$decoder getLayer] getName]
    } elseif { $op == $::odb::dbWireDecoder_RECT && $cur_layer == "metal3" } {
      incr m3_rects
    }
  }
}
puts "metal3 patch rects: $m3_rects"
puts "violations: $violations"
