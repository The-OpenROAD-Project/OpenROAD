# repair_antennas on a design that keeps its module hierarchy.  A diode for a
# gate inside a module instance goes in that module, on the flat net and on
# the hierarchical net of the gate, so check_axioms passes afterwards.
source "helpers.tcl"
read_liberty "sky130hs/sky130hs_tt.lib"
read_lef "sky130hs/sky130hs.tlef"
read_lef "sky130hs/sky130hs_std_cell.lef"
read_verilog repair_antennas_hier.v
link_design -hier top

initialize_floorplan -site unit -die_area {0 0 800 800} -core_area {10 10 790 790}
source "sky130hs/sky130hs.tracks"

# The driver and the loads are at opposite corners, so that the net between
# them is long enough to violate the antenna rules.
set block [ord::get_db_block]
foreach {name x y} {drvr 20 20 u1/load1 700 700 u1/load2 710 700} {
  set inst [$block findInst $name]
  $inst setLocation [ord::microns_to_dbu $x] [ord::microns_to_dbu $y]
  $inst setPlacementStatus PLACED
}
detailed_placement
place_pins -hor_layers met3 -ver_layers met2

set_routing_layers -signal met1-met5
global_route

check_antennas
repair_antennas -diode_only
check_antennas

puts "--- diodes and their modules"
foreach inst [$block getInsts] {
  if { [[$inst getMaster] getName] == "sky130_fd_sc_hs__diode_2" } {
    puts "[$inst getName] in module [[$inst getModule] getName]"
  }
}
check_axioms
