# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

source "helpers.tcl"
read_lef check_ip_liberty_pins.lef
read_liberty check_ip_liberty_pins.good.lib
check_ip -master lef_lib_supply_mismatch
read_liberty check_ip_liberty_pins.lib
if { ![catch { check_ip -master lef_lib_supply_mismatch }] } {
  error "Expected supply mismatches in the second library"
}
if { ![catch { check_ip -master lef_lib_direction_missing }] } {
  error "Expected a missing direction in the second library"
}
