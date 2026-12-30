# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

# LEF/Liberty consistency checks in check_ip: missing Liberty cells and pins,
# pin direction and cell area mismatches, missing timing arcs, and supply pins.
source "helpers.tcl"

read_lef check_ip_liberty_pins.lef

# Run check_ip on one master and print whether it passed. A failing check
# logs its CHK warnings and the CHK-0003 summary above the result line.
proc report_check_ip { master_name } {
  set failed [catch { check_ip -master $master_name }]
  puts "check_ip $master_name: [expr { $failed ? "FAIL" : "PASS" }]"
}

# Without any Liberty loaded, the Liberty checks are skipped.
report_check_ip lef_lib_cell_missing

read_liberty check_ip_liberty_pins.no_pg.lib
report_check_ip lef_lib_supply_mismatch

read_liberty check_ip_liberty_pins.lib

report_check_ip lef_lib_pins_match
report_check_ip lef_lib_clock_arcs
report_check_ip lef_lib_pin_missing
report_check_ip lef_lib_cell_missing
report_check_ip lef_lib_direction_mismatch
report_check_ip lef_lib_area_mismatch
report_check_ip lef_lib_no_timing
report_check_ip lef_lib_voltage_only
read_liberty check_ip_liberty_pins.good.lib
report_check_ip lef_lib_supply_mismatch

# The second model keeps the CK-to-Z arc but lacks the setup check on A.
read_liberty check_ip_liberty_pins.partial.lib
report_check_ip lef_lib_clock_arcs
