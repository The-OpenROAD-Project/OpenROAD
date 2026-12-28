# The PORTs of a LEF PIN are only weakly connected: a route may end on any
# port, but it must not enter one port and leave from another. Pin A of u1
# has a port at each end of a wide cell that sits between the net's two block
# pins, so going through the cell from port to port would make the shortest
# tree. The routed net must land on one port only.
source "helpers.tcl"

read_lef Nangate45/Nangate45_tech.lef
read_lef weak_port_feedthrough.lef
read_def weak_port_feedthrough.def

make_tracks
global_route
detailed_route -verbose 0

# Number of n1's metal1 vias that land on each port of u1/A.
set block [ord::get_db_block]
set inst [$block findInst u1]
# u1 is placed with orientation N, so a port moves by the inst origin only.
lassign [$inst getLocation] inst_x inst_y
set ports {}
foreach mpin [[[$inst getMaster] findMTerm A] getMPins] {
  set mbox [lindex [$mpin getGeometry] 0]
  lappend ports [list \
    [expr { [$mbox xMin] + $inst_x }] [expr { [$mbox yMin] + $inst_y }] \
    [expr { [$mbox xMax] + $inst_x }] [expr { [$mbox yMax] + $inst_y }]]
}

set port_vias [lrepeat [llength $ports] 0]
set decoder [odb::dbWireDecoder]
$decoder begin [[$block findNet n1] getWire]
set point {}
while { [set op [$decoder next]] != $::odb::dbWireDecoder_END_DECODE } {
  if { $op == $::odb::dbWireDecoder_POINT || $op == $::odb::dbWireDecoder_POINT_EXT } {
    set point [$decoder getPoint]
  } elseif { $op == $::odb::dbWireDecoder_TECH_VIA || $op == $::odb::dbWireDecoder_VIA } {
    if { $op == $::odb::dbWireDecoder_TECH_VIA } {
      set via [$decoder getTechVia]
    } else {
      set via [$decoder getVia]
    }
    if { [[$via getBottomLayer] getName] != "metal1" } {
      continue
    }
    set x [lindex $point 0]
    set y [lindex $point 1]
    for { set i 0 } { $i < [llength $ports] } { incr i } {
      lassign [lindex $ports $i] xlo ylo xhi yhi
      if { $x >= $xlo && $x <= $xhi && $y >= $ylo && $y <= $yhi } {
        lset port_vias $i [expr { [lindex $port_vias $i] + 1 }]
      }
    }
  }
}

set ports_used 0
foreach count $port_vias {
  if { $count > 0 } {
    incr ports_used
  }
}
puts "vias per port: $port_vias"
puts "ports used: $ports_used"
