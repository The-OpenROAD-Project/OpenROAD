# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026, The OpenROAD Authors

# Load the incomplete model first, reversing check_ip_liberty_pins.tcl.
source "helpers.tcl"

read_lef check_ip_liberty_pins.lef
read_liberty check_ip_liberty_pins.partial.lib
read_liberty check_ip_liberty_pins.lib

if { ![catch { check_ip -master lef_lib_clock_arcs }] } {
  error "Expected a missing timing arc on A in partial_timing"
}
