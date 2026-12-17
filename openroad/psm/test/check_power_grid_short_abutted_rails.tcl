# Check that check_power_grid accepts abutted standard cells that draw the
# li1 half of the same supply rail in different ways: as part of the supply
# pin, or as an obstruction under it.  An obstruction has no net to compare,
# so it has to be matched to the rail through the pins around it.
#
# The cells on the left (lo, pin, and hi) must never be reported.  The ones
# to the right of them are controls that must be, see the DEF.
source helpers.tcl

read_lef sky130hd/sky130hd.tlef
read_lef short_rails.lef
read_def check_power_grid_short_abutted_rails.def

foreach net {VDD VSS} {
  catch { check_power_grid -net $net -dont_require_terminals } err
  puts $err
}
