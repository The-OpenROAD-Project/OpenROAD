# Check that check_power_grid -floorplanning, which only looks at fixed
# instances, does not use the pin of one that is not fixed to accept a wire
# over an obstruction.  fixed must be reported here, and it is the only cell
# that is looked at.
source helpers.tcl

read_lef sky130hd/sky130hd.tlef
read_lef short_rails.lef
read_def short_rails.def

catch { check_power_grid -net VDD -dont_require_terminals -floorplanning } err
puts $err
