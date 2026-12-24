# repair_antennas on a hierarchical design that already has diodes, as one
# repaired earlier and read back does.  The diode inside a module instance
# (u1/ANTENNA_1) does not take the name ANTENNA_1 in the top module, so the
# next free number there is 1 while ANTENNA_2 is in use.  Each new diode has
# to get a name that is not in use.
source "helpers.tcl"
read_liberty "sky130hs/sky130hs_tt.lib"
read_lef "sky130hs/sky130hs.tlef"
read_lef "sky130hs/sky130hs_std_cell.lef"
read_verilog repair_antennas_hier_names.v
link_design -hier top

initialize_floorplan -site unit -die_area {0 0 800 800} -core_area {10 10 790 790}
source "sky130hs/sky130hs.tracks"

# Each driver and its load are at opposite corners, so that the net between
# them is long enough to violate the antenna rules.
set block [ord::get_db_block]
foreach {name x y} {
  drvr1 20 20 load1 700 700
  drvr2 20 700 load2 700 20
  ANTENNA_2 400 400 u1/ANTENNA_1 410 400 u1/buf1 420 400
} {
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
