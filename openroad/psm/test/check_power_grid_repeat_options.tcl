# Check that repeating check_power_grid after PSM-0025 or changing
# -dont_require_terminals / -floorplanning flags does not return a stale result
source helpers.tcl

read_lef Nangate45/Nangate45.lef
read_lef short_pads.lef
read_def check_power_grid_short_iterms.def

# 1. Repeated default call after PSM-0025 still reports PSM-0025
catch { check_power_grid -net VDD } err
puts $err
catch { check_power_grid -net VDD } err
puts $err

# 2. Floorplanning check passes by ignoring non-FIXED cells, then requiring
#    terminals still reports PSM-0025
check_power_grid -net VDD -floorplanning -dont_require_terminals
catch { check_power_grid -net VDD -floorplanning } err
puts $err

# 3. Switching from -floorplanning to full check catches the PLACED shorts
#    and populates PSM/VDD markers; raising PSM-0025 clears those stale markers
catch { check_power_grid -net VDD -dont_require_terminals } err
puts $err
catch { check_power_grid -net VDD } err
puts $err
set psm_cat [[ord::get_db_block] findMarkerCategory PSM]
set vdd_cat [expr { $psm_cat eq "NULL" ? "NULL" : [$psm_cat findMarkerCategory VDD] }]
puts "stale_vdd_markers=[expr { $vdd_cat ne "NULL" }]"

# 4. Switching back to -floorplanning passes again, and default check still
#    reports PSM-0025
check_power_grid -net VDD -floorplanning -dont_require_terminals
catch { check_power_grid -net VDD } err
puts $err
